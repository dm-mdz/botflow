import 'dart:typed_data';

import 'package:flutter/services.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/plat/h264_decoder_channel.dart';
import 'package:botflow_portable/plat/lifecycle_privacy_channel.dart';
import 'package:botflow_portable/shared/media/remote_media_controller.dart';
import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';

class _FakeMediaSocket implements MediaSocketTransport {
  final List<Uint8List> sentFrames = <Uint8List>[];
  bool killCalled = false;
  bool _closed = false;

  @override
  bool get isClosed => _closed;

  @override
  Future<void> sendFrame(Uint8List frameBytes) async {
    sentFrames.add(frameBytes);
  }

  @override
  Future<void> sendKillAndCloseBounded({
    Duration timeout = const Duration(milliseconds: 50),
  }) async {
    killCalled = true;
    sentFrames.add(encodeMediaFrame(MediaFrameOpcode.mediaKill, Uint8List(0)));
    _closed = true;
  }
}

class _RecordingRpcClient implements PortableRpcClient {
  final List<Map<String, Object?>> calls = <Map<String, Object?>>[];

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    calls.add(<String, Object?>{
      'method': method,
      'params': params,
      'linkId': linkId,
    });
    return <String, Object?>{'ok': true};
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) async {
    return <String, Object?>{'ok': true};
  }
}

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  test(
    'emergencyKillAndHandBack completes < 100ms, locks input, sends 0x04 KILL, and calls sec.todo.answer',
    () async {
      final _FakeMediaSocket socket = _FakeMediaSocket();
      final _RecordingRpcClient rpc = _RecordingRpcClient();
      final RemoteMediaController ctrl = RemoteMediaController(
        mediaSocket: socket,
        rpcClient: rpc,
      );

      final EmergencyKillReport report =
          await ctrl.emergencyKillAndHandBack(todoId: 'todo-takeover-9');

      expect(report.killFrameSent, isTrue);
      expect(report.handBackDispatched, isTrue);
      expect(report.elapsed.inMilliseconds, lessThan(100));
      expect(ctrl.inputLocked, isTrue);
      expect(socket.killCalled, isTrue);
      expect(socket.isClosed, isTrue);

      final MediaFrame? decodedKill = decodeMediaFrame(socket.sentFrames.last);
      expect(decodedKill?.opcode, equals(MediaFrameOpcode.mediaKill));

      // Input frames must be dropped after lock.
      final bool sentAfterKill = await ctrl.sendInputEvent(
        <String, Object?>{'type': 'click', 'x': 10, 'y': 20},
      );
      expect(sentAfterKill, isFalse);

      // Yield microtask for unawaited sec.todo.answer call.
      await Future<void>.delayed(Duration.zero);
      expect(rpc.calls.length, equals(1));
      expect(rpc.calls.first['method'], equals('sec.todo.answer'));
      expect(rpc.calls.first['linkId'], equals(BfRpcIds.secTodoAnswer));
      expect(
        (rpc.calls.first['params'] as Map<String, Object?>)['action'],
        equals('hand_back'),
      );
    },
  );

  test('binary frame codec, trackpad 1.4x throttling, zoom clamp, and IME sentinel',
      () async {
    final _FakeMediaSocket socket = _FakeMediaSocket();
    final _RecordingRpcClient rpc = _RecordingRpcClient();
    final RemoteMediaController ctrl = RemoteMediaController(
      mediaSocket: socket,
      rpcClient: rpc,
    );

    // Frame ACK encoding check.
    await ctrl.sendFrameAck(frameSeq: 42, rttMs: 17);
    final MediaFrame? ack = decodeMediaFrame(socket.sentFrames.single);
    expect(ack?.opcode, equals(MediaFrameOpcode.frameAck));
    final ByteData bd = ByteData.sublistView(ack!.payload);
    expect(bd.getUint32(0, Endian.big), equals(42));
    expect(bd.getUint32(4, Endian.big), equals(17));

    // Zoom scale clamped to [1.0, 4.0].
    expect(ctrl.updateZoomScale(0.2), equals(1.0));
    expect(ctrl.updateZoomScale(2.5), equals(2.5));
    expect(ctrl.updateZoomScale(9.0), equals(4.0));

    // Trackpad 1.4x coalescing within 16ms window.
    final bool firstEmit =
        await ctrl.sendTrackpadDelta(dx: 10, dy: 5, nowMs: 1000);
    expect(firstEmit, isTrue);
    final bool throttledEmit =
        await ctrl.sendTrackpadDelta(dx: 10, dy: 0, nowMs: 1005);
    expect(throttledEmit, isFalse);
    final bool nextEmit =
        await ctrl.sendTrackpadDelta(dx: 10, dy: 0, nowMs: 1020);
    expect(nextEmit, isTrue);

    // CJK IME sentinel parsing.
    final ImeSentinelDelta bs =
        RemoteMediaController.parseImeSentinelInput('');
    expect(bs.sendBackspace, isTrue);
    expect(bs.resetText, equals(RemoteMediaController.imeSentinel));

    final ImeSentinelDelta committed =
        RemoteMediaController.parseImeSentinelInput(
      '${RemoteMediaController.imeSentinel}中文测试',
    );
    expect(committed.committedText, equals('中文测试'));
    expect(committed.sendEnter, isFalse);
  });

  test('H264DecoderChannel auto-falls back to JPEG after 3 consecutive decode failures',
      () async {
    const MethodChannel mockChannel =
        MethodChannel('test.botflow/h264_fallback');
    TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
        .setMockMethodCallHandler(mockChannel, (MethodCall call) async {
      if (call.method == 'decodeFrame') {
        return false;
      }
      return null;
    });
    addTearDown(() {
      TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
          .setMockMethodCallHandler(mockChannel, null);
    });

    final H264DecoderChannel decoder = H264DecoderChannel(channel: mockChannel);
    final RemoteMediaController ctrl = RemoteMediaController(
      mediaSocket: _FakeMediaSocket(),
      rpcClient: _RecordingRpcClient(),
      h264Decoder: decoder,
    );

    expect(ctrl.activeCodec, equals(RemoteVideoCodec.h264Hardware));
    expect(ctrl.maxInFlightFrames, equals(8));

    await ctrl.handleH264Frame(nalu: Uint8List(4), ptsUs: 1, seq: 1);
    await ctrl.handleH264Frame(nalu: Uint8List(4), ptsUs: 2, seq: 2);
    expect(decoder.needsJpegFallback, isFalse);

    await ctrl.handleH264Frame(nalu: Uint8List(4), ptsUs: 3, seq: 3);
    expect(decoder.needsJpegFallback, isTrue);
    expect(ctrl.activeCodec, equals(RemoteVideoCodec.jpegFallback));
    expect(ctrl.maxInFlightFrames, equals(2));
  });

  test('LifecyclePrivacyChannel preserves no-kill inactive, kills on paused, fires resumed without privacy blur',
      () async {
    final List<String> calls = <String>[];
    const MethodChannel mockLc = MethodChannel('test.botflow/lc_no_blur');
    TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
        .setMockMethodCallHandler(mockLc, (MethodCall call) async {
      calls.add(call.method);
      if (call.method == 'requestBgGrace') return 7;
      return null;
    });
    addTearDown(() {
      TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
          .setMockMethodCallHandler(mockLc, null);
    });

    final LifecyclePrivacyChannel lc = LifecyclePrivacyChannel(methodChannel: mockLc);
    int killCount = 0;
    int resumedCount = 0;

    await lc.handleLifecycleEvent(
      PortableLifecycleEvent.inactive,
      onPausedEmergencyKill: () async => killCount += 1,
      onResumed: () => resumedCount += 1,
    );
    expect(killCount, equals(0));
    expect(resumedCount, equals(0));

    await lc.handleLifecycleEvent(
      PortableLifecycleEvent.paused,
      onPausedEmergencyKill: () async => killCount += 1,
      onResumed: () => resumedCount += 1,
    );
    expect(killCount, equals(1));
    expect(calls, containsAll(<String>['requestBgGrace', 'endBgGrace']));
    expect(calls, isNot(contains('setPrivacyBlur')));

    await lc.handleLifecycleEvent(
      PortableLifecycleEvent.resumed,
      onPausedEmergencyKill: () async => killCount += 1,
      onResumed: () => resumedCount += 1,
    );
    expect(resumedCount, equals(1));
    expect(calls, isNot(contains('setPrivacyBlur')));
  });
}

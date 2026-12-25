import 'dart:async';
import 'dart:convert';
import 'dart:typed_data';

import '../../plat/h264_decoder_channel.dart';
import '../proto/gen/rpc.gen.dart';
import '../proto/primary_connector.dart';

/// Binary media frame opcodes over dedicated high-throughput port (`:41689`).
abstract final class MediaFrameOpcode {
  static const int auth = 0x00;
  static const int jpegFrame = 0x01;
  static const int frameAck = 0x02;
  static const int inputEvent = 0x03;
  static const int mediaKill = 0x04;
  static const int h264Frame = 0x05;
  static const int keyframeReq = 0x06;
}

/// Touch/pointer control mode for remote desktop canvas.
enum RemoteGestureMode {
  directTouch,
  trackpad,
}

/// Active video transport codec after hardware-decode negotiation.
enum RemoteVideoCodec {
  h264Hardware,
  jpegFallback,
}

/// Decoded binary media frame (`[u8 opcode][be32 length][payload...]`).
class MediaFrame {
  const MediaFrame({
    required this.opcode,
    required this.payload,
  });

  final int opcode;
  final Uint8List payload;
}

/// Encodes one binary media frame: 1-byte opcode + 4-byte big-endian payload length + payload.
Uint8List encodeMediaFrame(int opcode, Uint8List payload) {
  final Uint8List out = Uint8List(5 + payload.length);
  final ByteData header = ByteData.sublistView(out, 0, 5);
  header.setUint8(0, opcode & 0xFF);
  header.setUint32(1, payload.length, Endian.big);
  out.setRange(5, out.length, payload);
  return out;
}

/// Decodes one binary media frame from [bytes], returning `null` if truncated or malformed.
MediaFrame? decodeMediaFrame(Uint8List bytes) {
  if (bytes.length < 5) {
    return null;
  }
  final ByteData header = ByteData.sublistView(bytes, 0, 5);
  final int opcode = header.getUint8(0);
  final int payloadLen = header.getUint32(1, Endian.big);
  if (bytes.length < 5 + payloadLen) {
    return null;
  }
  return MediaFrame(
    opcode: opcode,
    payload: Uint8List.sublistView(bytes, 5, 5 + payloadLen),
  );
}

/// Encodes `0x02 FRAME_ACK` payload (`be32(frameSeq) + be32(rttMs)`).
Uint8List encodeFrameAckPayload({required int frameSeq, required int rttMs}) {
  final Uint8List buf = Uint8List(8);
  final ByteData bd = ByteData.sublistView(buf);
  bd.setUint32(0, frameSeq, Endian.big);
  bd.setUint32(4, rttMs < 0 ? 0 : rttMs, Endian.big);
  return buf;
}

/// Abstract media socket transport on `:41689`.
abstract class MediaSocketTransport {
  bool get isClosed;
  Future<void> sendFrame(Uint8List frameBytes);
  Future<void> sendKillAndCloseBounded({
    Duration timeout = const Duration(milliseconds: 50),
  });
}

/// Result of parsing delta from the 1x1 hidden IME sentinel field (`\u200B`).
class ImeSentinelDelta {
  const ImeSentinelDelta({
    required this.sendBackspace,
    required this.sendEnter,
    required this.committedText,
    required this.resetText,
  });

  final bool sendBackspace;
  final bool sendEnter;
  final String committedText;
  final String resetText;
}

/// Result metrics returned by [RemoteMediaController.emergencyKillAndHandBack].
class EmergencyKillReport {
  const EmergencyKillReport({
    required this.elapsed,
    required this.killFrameSent,
    required this.handBackDispatched,
  });

  final Duration elapsed;
  final bool killFrameSent;
  final bool handBackDispatched;
}

/// Controls portable remote desktop media stream, gestures, IME sentinel,
/// H.264 -> JPEG fallback, and AUD-15 `< 100ms` emergency kill (`0x04`).
class RemoteMediaController {
  RemoteMediaController({
    required MediaSocketTransport mediaSocket,
    required PortableRpcClient rpcClient,
    H264DecoderChannel? h264Decoder,
  })  : _mediaSocket = mediaSocket,
        _rpc = rpcClient,
        _h264Decoder = h264Decoder ?? H264DecoderChannel();

  static const String imeSentinel = '\u200B';
  static const double trackpadGain = 1.4;
  static const int trackpadThrottleMs = 16;
  static const double minZoomScale = 1.0;
  static const double maxZoomScale = 4.0;
  static const Duration longPressRightClickDuration =
      Duration(milliseconds: 450);
  static const Duration doubleTapDragWindow = Duration(milliseconds: 280);
  static const int h264MaxInFlight = 8;
  static const int jpegMaxInFlight = 2;

  final MediaSocketTransport _mediaSocket;
  final PortableRpcClient _rpc;
  final H264DecoderChannel _h264Decoder;

  bool _inputLocked = false;
  RemoteGestureMode _gestureMode = RemoteGestureMode.directTouch;
  RemoteVideoCodec _activeCodec = RemoteVideoCodec.h264Hardware;
  double _zoomScale = 1.0;
  int _lastTrackpadEmitMs = 0;
  double _pendingTrackpadDx = 0.0;
  double _pendingTrackpadDy = 0.0;

  bool get inputLocked => _inputLocked;
  RemoteGestureMode get gestureMode => _gestureMode;
  RemoteVideoCodec get activeCodec => _activeCodec;
  double get zoomScale => _zoomScale;
  int get maxInFlightFrames =>
      _activeCodec == RemoteVideoCodec.h264Hardware
          ? h264MaxInFlight
          : jpegMaxInFlight;

  void setGestureMode(RemoteGestureMode mode) {
    _gestureMode = mode;
  }

  /// Clamps pinch-to-zoom scale strictly within `1.0x ~ 4.0x`.
  double updateZoomScale(double nextScale) {
    _zoomScale = nextScale.clamp(minZoomScale, maxZoomScale);
    return _zoomScale;
  }

  /// Sends `0x00 AUTH` handshake frame.
  Future<void> sendAuth({
    required String token,
    required String targetDeviceId,
  }) async {
    final Uint8List payload = Uint8List.fromList(
      utf8.encode(
        jsonEncode(<String, Object?>{
          'token': token,
          'target_device_id': targetDeviceId,
          'codec': _activeCodec == RemoteVideoCodec.h264Hardware
              ? 'h264'
              : 'jpeg',
        }),
      ),
    );
    await _mediaSocket.sendFrame(
      encodeMediaFrame(MediaFrameOpcode.auth, payload),
    );
  }

  /// Sends `0x02 FRAME_ACK` (`be32(frameSeq) + be32(rttMs)`).
  Future<void> sendFrameAck({required int frameSeq, required int rttMs}) async {
    if (_mediaSocket.isClosed) {
      return;
    }
    await _mediaSocket.sendFrame(
      encodeMediaFrame(
        MediaFrameOpcode.frameAck,
        encodeFrameAckPayload(frameSeq: frameSeq, rttMs: rttMs),
      ),
    );
  }

  /// Requests an IDR keyframe (`0x06 KEYFRAME_REQ`) on decoder drop or orientation switch.
  Future<void> requestKeyframe() async {
    if (_mediaSocket.isClosed) {
      return;
    }
    await _mediaSocket.sendFrame(
      encodeMediaFrame(MediaFrameOpcode.keyframeReq, Uint8List(0)),
    );
  }

  /// Feeds incoming H.264 NALU into hardware decoder; after 3 consecutive failures,
  /// automatically downgrades [activeCodec] to [RemoteVideoCodec.jpegFallback].
  Future<bool> handleH264Frame({
    required Uint8List nalu,
    required int ptsUs,
    required int seq,
  }) async {
    final bool decoded = await _h264Decoder.decodeFrame(
      nalu: nalu,
      ptsUs: ptsUs,
      seq: seq,
    );
    if (!decoded && _h264Decoder.needsJpegFallback) {
      _activeCodec = RemoteVideoCodec.jpegFallback;
    }
    return decoded;
  }

  /// Sends unified `0x03 INPUT` event if input is not locked.
  Future<bool> sendInputEvent(Map<String, Object?> event) async {
    if (_inputLocked || _mediaSocket.isClosed) {
      return false;
    }
    final Uint8List payload = Uint8List.fromList(utf8.encode(jsonEncode(event)));
    await _mediaSocket.sendFrame(
      encodeMediaFrame(MediaFrameOpcode.inputEvent, payload),
    );
    return true;
  }

  /// Trackpad relative pointer motion with `1.4x` gain and 16ms throttling/coalescing.
  Future<bool> sendTrackpadDelta({
    required double dx,
    required double dy,
    required int nowMs,
  }) async {
    if (_inputLocked || _mediaSocket.isClosed) {
      return false;
    }
    _pendingTrackpadDx += dx * trackpadGain;
    _pendingTrackpadDy += dy * trackpadGain;
    if (nowMs - _lastTrackpadEmitMs < trackpadThrottleMs) {
      return false;
    }
    final double emitDx = _pendingTrackpadDx;
    final double emitDy = _pendingTrackpadDy;
    _pendingTrackpadDx = 0.0;
    _pendingTrackpadDy = 0.0;
    _lastTrackpadEmitMs = nowMs;
    return sendInputEvent(<String, Object?>{
      'type': 'pointer_rel',
      'dx': emitDx,
      'dy': emitDy,
    });
  }

  /// Parses delta from the zero-width sentinel (`\u200B`) hidden TextField for CJK/Pinyin IME.
  static ImeSentinelDelta parseImeSentinelInput(String rawValue) {
    if (rawValue.isEmpty) {
      return const ImeSentinelDelta(
        sendBackspace: true,
        sendEnter: false,
        committedText: '',
        resetText: imeSentinel,
      );
    }
    final String stripped = rawValue.replaceAll(imeSentinel, '');
    if (stripped == '\n') {
      return const ImeSentinelDelta(
        sendBackspace: false,
        sendEnter: true,
        committedText: '',
        resetText: imeSentinel,
      );
    }
    return ImeSentinelDelta(
      sendBackspace: false,
      sendEnter: stripped.contains('\n'),
      committedText: stripped.replaceAll('\n', ''),
      resetText: imeSentinel,
    );
  }

  /// AUD-15 compliant `< 100ms` emergency stop & hand-back path:
  /// 1. Locks local input immediately so no more `0x03 INPUT` frames can leave.
  /// 2. Sends `0x04 MEDIA_KILL` with a 50ms bounded flush and closes the media socket.
  /// 3. Asynchronously answers `sec.todo.answer(action: 'hand_back')` when [todoId] is set.
  Future<EmergencyKillReport> emergencyKillAndHandBack({
    required String? todoId,
  }) async {
    final Stopwatch sw = Stopwatch()..start();
    _inputLocked = true;

    await _mediaSocket.sendKillAndCloseBounded(
      timeout: const Duration(milliseconds: 50),
    );

    bool handBackDispatched = false;
    if (todoId != null && todoId.isNotEmpty) {
      handBackDispatched = true;
      unawaited(
        _rpc
            .call(
              'sec.todo.answer',
              <String, Object?>{'todo_id': todoId, 'action': 'hand_back'},
              linkId: BfRpcIds.secTodoAnswer,
            )
            .catchError((Object _) => <String, Object?>{}),
      );
    }

    sw.stop();
    return EmergencyKillReport(
      elapsed: sw.elapsed,
      killFrameSent: true,
      handBackDispatched: handBackDispatched,
    );
  }
}

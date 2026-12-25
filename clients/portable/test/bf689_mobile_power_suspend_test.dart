import 'dart:async';
import 'dart:typed_data';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/main.dart';
import 'package:botflow_portable/plat/audio_record_channel.dart';
import 'package:botflow_portable/shared/diag/client_diag_ring.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'support/test_fixtures.dart';

class _FakeTransport implements PrimaryTransport {
  _FakeTransport({
    required this.connectionId,
    required this.endpoint,
    required this.peerSpkiFingerprint,
    required this.rpcLog,
  });

  @override
  final int connectionId;
  @override
  final PrimaryEndpoint endpoint;
  @override
  final String peerSpkiFingerprint;
  final List<String> rpcLog;

  bool _closed = false;

  @override
  bool get isClosed => _closed;

  @override
  Future<void> sendRegister(Map<String, Object?> payload) async {}

  @override
  Future<Map<String, Object?>> sendRpc({
    required int linkId,
    required String method,
    required Map<String, Object?> params,
    required int frameFlags,
  }) async {
    rpcLog.add(method);
    return <String, Object?>{'ok': true};
  }

  @override
  Future<void> closeGracefully() async {
    _closed = true;
  }
}

class _FakeAudioBridge implements AudioRecordBridge {
  final StreamController<AudioPcmChunk> _ctrl =
      StreamController<AudioPcmChunk>.broadcast();
  int startCount = 0;
  int stopCount = 0;

  @override
  Future<bool> hasPermission() async => true;

  @override
  Future<bool> requestPermission() async => true;

  @override
  Future<void> start({int sampleRate = AudioRecordChannel.defaultSampleRate}) async {
    startCount += 1;
  }

  @override
  Future<void> stop() async {
    stopCount += 1;
  }

  @override
  Stream<AudioPcmChunk> get pcmStream => _ctrl.stream;

  Future<void> dispose() => _ctrl.close();
}

PrimaryConnector _makeConnector(PrimaryTransportFactory factory) {
  return PrimaryConnector(
    transportFactory: factory,
    ed25519Verifier: ({
      required Uint8List publicKey,
      required Uint8List message,
      required String signatureHex,
    }) =>
        true,
    trustedGroupPublicKey: Uint8List.fromList(List<int>.filled(32, 7)),
  );
}

const PrimaryEndpoint _kEp = PrimaryEndpoint(
  deviceId: 'dev-mac-1',
  host: '192.0.2.10',
  spkiFingerprint: 'aa:bb:cc:dd',
);

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  group('BF-689 MOB-PWR-01..03: Portable 1A background suspend & power guard', () {
    test('MOB-PWR-01: setAppBackgrounded(true) silently closes WS, logs WS_BG_SUSPEND, suppresses banner/timers, and resumes once with chat.snapshot', () async {
      clientDiagRing.reset();
      final List<_FakeTransport> created = <_FakeTransport>[];
      final List<String> rpcLog = <String>[];
      final PrimaryConnector conn = _makeConnector((PrimaryEndpoint ep, int id) async {
        final _FakeTransport t = _FakeTransport(
          connectionId: id, endpoint: ep, peerSpkiFingerprint: ep.spkiFingerprint, rpcLog: rpcLog,
        );
        created.add(t);
        return t;
      });
      addTearDown(conn.dispose);

      expect(await conn.connect(_kEp, isTablet: false, epoch: 1), isTrue);
      expect(created.length, equals(1));
      expect(conn.isConnected, isTrue);

      conn.setAppBackgrounded(true);
      await Future<void>.delayed(Duration.zero);

      expect(conn.isSuspendedForBackground, isTrue);
      expect(created.first.isClosed, isTrue);
      expect(conn.isConnected, isFalse);
      expect(conn.hasScheduledReconnect, isFalse);
      expect(conn.hasActiveUnreachableTicker, isFalse);
      expect(conn.state.showUnreachableBanner, isFalse);
      expect(conn.state.status, equals(PrimaryConnStatus.connected));
      expect(
        clientDiagRing.entriesSnapshot().any(
          (ClientDiagEntry e) =>
              e.ev == 'WS_BG_SUSPEND' &&
              e.fields['reason'] == 'bg_suspend' &&
              e.fields['mode'] == 'phone',
        ),
        isTrue,
      );

      // Late disconnect callback from closed transport must be ignored while suspended.
      conn.markDisconnected();
      expect(conn.state.status, equals(PrimaryConnStatus.connected));
      expect(conn.hasScheduledReconnect, isFalse);

      conn.setAppBackgrounded(false);
      expect(await conn.waitForForegroundResume(), isTrue);
      expect(created.length, equals(2));
      expect(conn.isConnected, isTrue);
      expect(conn.isSuspendedForBackground, isFalse);
      expect(rpcLog.where((String m) => m == 'chat.snapshot').length, equals(1));
    });

    test('MOB-PWR-01 P0-1/P2-impl: failed foreground resume (throw or false) calls markDisconnected() to arm backoff', () async {
      bool shouldThrow = false;
      bool wrongSpki = false;
      final List<String> rpcLog = <String>[];
      final PrimaryConnector conn = _makeConnector((PrimaryEndpoint ep, int id) async {
        if (shouldThrow) throw StateError('wifi_waking_up');
        return _FakeTransport(
          connectionId: id,
          endpoint: ep,
          peerSpkiFingerprint: wrongSpki ? 'ff:ff:ff:ff' : ep.spkiFingerprint,
          rpcLog: rpcLog,
        );
      });
      addTearDown(conn.dispose);

      // Case 1: connect throws on foreground resume.
      expect(await conn.connect(_kEp, isTablet: false, epoch: 1), isTrue);
      conn.setAppBackgrounded(true);
      shouldThrow = true;
      conn.setAppBackgrounded(false);
      expect(await conn.waitForForegroundResume(), isFalse);
      expect(conn.state.status, equals(PrimaryConnStatus.reconnecting));
      expect(conn.hasScheduledReconnect, isTrue);
      expect(conn.hasActiveUnreachableTicker, isTrue);

      // Recover, then Case 2: connect returns false (SPKI mismatch) on foreground resume.
      shouldThrow = false;
      expect(await conn.connect(_kEp, isTablet: false, epoch: 1), isTrue);
      conn.setAppBackgrounded(true);
      wrongSpki = true;
      conn.setAppBackgrounded(false);
      expect(await conn.waitForForegroundResume(), isFalse);
      expect(conn.state.status, equals(PrimaryConnStatus.reconnecting));
      expect(conn.hasScheduledReconnect, isTrue);
    });

    test('MOB-PWR-01 P0-1: waitForForegroundResume() prevents 0ms StateError race for delayed & failed connects', () async {
      Completer<_FakeTransport>? gate;
      final List<String> rpcLog = <String>[];
      final PrimaryConnector conn = _makeConnector((PrimaryEndpoint ep, int id) async {
        final Completer<_FakeTransport>? pending = gate;
        if (pending != null) return pending.future;
        return _FakeTransport(
          connectionId: id, endpoint: ep, peerSpkiFingerprint: ep.spkiFingerprint, rpcLog: rpcLog,
        );
      });
      addTearDown(conn.dispose);

      expect(await conn.connect(_kEp, isTablet: true, epoch: 1), isTrue);
      conn.setAppBackgrounded(true);
      gate = Completer<_FakeTransport>();
      conn.setAppBackgrounded(false);

      expect(conn.isForegroundResumeInFlight, isTrue);
      final Future<bool> waiter = conn.waitForForegroundResume();
      gate.complete(_FakeTransport(
        connectionId: 2, endpoint: _kEp, peerSpkiFingerprint: _kEp.spkiFingerprint, rpcLog: rpcLog,
      ));
      expect(await waiter, isTrue);
      expect(conn.isConnected, isTrue);
      final Map<String, Object?> res = await conn.call('chat.proj.list', <String, Object?>{});
      expect(res['ok'], isTrue);

      // Delayed failure completes with false and !isConnected without throwing StateError.
      conn.setAppBackgrounded(true);
      gate = Completer<_FakeTransport>();
      conn.setAppBackgrounded(false);
      final Future<bool> failWaiter = conn.waitForForegroundResume();
      gate.completeError(Exception('offline'));
      expect(await failWaiter, isFalse);
      expect(conn.isConnected, isFalse);
      expect(conn.state.status, equals(PrimaryConnStatus.reconnecting));
    });

    test('MOB-PWR-02: AudioSegmentRecorder.stopAllActive() halts all active recorders and stops native bridges', () async {
      final _FakeAudioBridge b1 = _FakeAudioBridge();
      final _FakeAudioBridge b2 = _FakeAudioBridge();
      addTearDown(b1.dispose);
      addTearDown(b2.dispose);
      final List<RecordedAudioSegment> emitted = <RecordedAudioSegment>[];
      final AudioSegmentRecorder r1 = AudioSegmentRecorder(bridge: b1, onSegmentReady: emitted.add);
      final AudioSegmentRecorder r2 = AudioSegmentRecorder(bridge: b2, onSegmentReady: emitted.add);

      expect(await r1.start(), isTrue);
      expect(await r2.start(), isTrue);
      expect(r1.isRecording, isTrue);
      expect(r2.isRecording, isTrue);

      await AudioSegmentRecorder.stopAllActive();
      expect(r1.isRecording, isFalse);
      expect(r2.isRecording, isFalse);
      expect(b1.stopCount, equals(1));
      expect(b2.stopCount, equals(1));
      expect(emitted, isEmpty);
    });

    testWidgets('MOB-PWR-03: root BotFlowPortableApp TickerMode.enabled tracks !appBackgroundedProvider', (WidgetTester tester) async {
      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(),
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: const BotFlowPortableApp(),
        ),
      );
      await tester.pump();

      final Finder rootTicker = find.byType(TickerMode).first;
      expect(tester.widget<TickerMode>(rootTicker).enabled, isTrue);

      container.read(appBackgroundedProvider.notifier).state = true;
      await tester.pump();
      expect(tester.widget<TickerMode>(rootTicker).enabled, isFalse);

      container.read(appBackgroundedProvider.notifier).state = false;
      await tester.pump();
      expect(tester.widget<TickerMode>(rootTicker).enabled, isTrue);
    });
  });
}

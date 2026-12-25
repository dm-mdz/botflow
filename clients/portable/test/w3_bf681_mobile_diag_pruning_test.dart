import 'dart:async';
import 'dart:typed_data';

import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/plat/audio_record_channel.dart';
import 'package:botflow_portable/shared/diag/client_diag_ring.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';

class _PruneDiagTransport implements PrimaryTransport {
  _PruneDiagTransport(this.connectionId, this.endpoint, {this.failSnapshot = false});

  @override
  final int connectionId;
  @override
  final PrimaryEndpoint endpoint;
  final bool failSnapshot;
  bool _closed = false;

  @override
  bool get isClosed => _closed;

  @override
  String get peerSpkiFingerprint => endpoint.spkiFingerprint;

  @override
  Future<void> closeGracefully() async => _closed = true;

  @override
  Future<void> sendRegister(Map<String, Object?> payload) async {}

  @override
  Future<Map<String, Object?>> sendRpc({
    required int linkId,
    required String method,
    required Map<String, Object?> params,
    required int frameFlags,
  }) async {
    if (failSnapshot && method == 'chat.snapshot') {
      throw StateError('snapshot_err');
    }
    return const <String, Object?>{'ok': true};
  }
}

class _StubAudioBridge implements AudioRecordBridge {
  _StubAudioBridge({this.permissionAllowed = true});

  final bool permissionAllowed;
  final StreamController<AudioPcmChunk> ctrl =
      StreamController<AudioPcmChunk>.broadcast();

  @override
  Stream<AudioPcmChunk> get pcmStream => ctrl.stream;

  @override
  Future<bool> hasPermission() async => permissionAllowed;

  @override
  Future<bool> requestPermission() async => permissionAllowed;

  @override
  Future<void> start({int sampleRate = 16000}) async {}

  @override
  Future<void> stop() async {}
}

void main() {
  setUp(() {
    clientDiagRing.reset();
  });

  group('[BF-681] W3-MOB-B Portable clientDiagRing 3-Tier Pruning', () {
    test('Tier-3 WS_DISCONNECT coalesces within 60s window with totalSuppressed > 0 and suppressed=N flush', () async {
      final PrimaryConnector connector = PrimaryConnector(
        transportFactory: (PrimaryEndpoint ep, int id) async =>
            _PruneDiagTransport(id, ep),
        ed25519Verifier: ({required publicKey, required message, required signatureHex}) => true,
        trustedGroupPublicKey: Uint8List(32),
      );
      addTearDown(connector.dispose);

      const PrimaryEndpoint ep = PrimaryEndpoint(
        deviceId: 'dev-desktop-win-01',
        host: '127.0.0.1',
        port: 41689,
        spkiFingerprint: 'sha256:testfp',
      );
      expect(await connector.connect(ep, isTablet: false), isTrue);

      // Trigger 5 rapid disconnects inside the 60s coalescing window.
      for (int i = 0; i < 5; i += 1) {
        connector.markDisconnected();
      }
      expect(clientDiagRing.totalSuppressed, equals(4));

      // First WS_DISCONNECT is emitted immediately; report flushes suppressed=4 summary.
      final String report =
          clientDiagRing.formatTextReport(const ClientDiagMeta(client: 'ios'));
      expect(report, contains('%%01CLI_WS/4/WS_DISCONNECT(l):'));
      expect(report, contains('suppressed=4'));
    });

    test('All 6 pruned Tier-2 routine INFO events stay absent on routine happy paths', () async {
      final PrimaryConnector connector = PrimaryConnector(
        transportFactory: (PrimaryEndpoint ep, int id) async =>
            _PruneDiagTransport(id, ep),
        ed25519Verifier: ({required publicKey, required message, required signatureHex}) => true,
        trustedGroupPublicKey: Uint8List(32),
      );
      addTearDown(connector.dispose);

      const PrimaryEndpoint ep = PrimaryEndpoint(
        deviceId: 'dev-desktop-win-01',
        host: '127.0.0.1',
        port: 41689,
        spkiFingerprint: 'sha256:testfp',
      );
      // 1) Cold-start WS_OPEN (is_reconnect=0) pruned.
      expect(await connector.connect(ep, isTablet: false), isTrue);
      // 2) SNAPSHOT_RECOVER hit=1 pruned.
      expect(await connector.recoverFromSnapshot(reason: 'reconnect'), isNotNull);

      // 3 & 4) RESUME_HIT & RESUME_MISS pruned.
      diagRecordStreamResume(convId: 10, count: 2, ms: 18);
      diagRecordStreamResume(convId: 10, count: 0, ms: 12);

      // 5) TRANSCRIBE_OK pruned.
      diagRecordAsrTranscribe(ok: true, ms: 90, execDev: 'dev-desktop-win-01');

      // 6) SEG_CUT pruned on routine voiced audio segment emission.
      final _StubAudioBridge bridge = _StubAudioBridge();
      final List<RecordedAudioSegment> emitted = <RecordedAudioSegment>[];
      final AudioSegmentRecorder recorder = AudioSegmentRecorder(
        bridge: bridge,
        onSegmentReady: emitted.add,
        minVoicedDurationMs: 100,
        finalMinVoicedDurationMs: 100,
      );
      addTearDown(() async {
        await recorder.dispose();
        await bridge.ctrl.close();
      });
      expect(await recorder.start(), isTrue);
      final Uint8List voicedPcm = Uint8List(6400);
      for (int i = 0; i < voicedPcm.length; i += 2) {
        voicedPcm[i] = 0x00;
        voicedPcm[i + 1] = 0x30;
      }
      bridge.ctrl.add(AudioPcmChunk(bytes: voicedPcm, rms: 0.4, durationMs: 200));
      await Future<void>.delayed(Duration.zero);
      await recorder.stop(emitFinal: true);
      expect(emitted.length, greaterThanOrEqualTo(1));

      final List<ClientDiagEntry> entries = clientDiagRing.entriesSnapshot();
      final Set<String> events = entries.map((ClientDiagEntry e) => e.ev).toSet();
      expect(events, isNot(contains('WS_OPEN')));
      expect(events, isNot(contains('SNAPSHOT_RECOVER')));
      expect(events, isNot(contains('RESUME_HIT')));
      expect(events, isNot(contains('RESUME_MISS')));
      expect(events, isNot(contains('TRANSCRIBE_OK')));
      expect(events, isNot(contains('SEG_CUT')));
      expect(entries, isEmpty);
    });

    test('All Tier-1 failures & transitions stay 100% preserved', () async {
      bool failSnap = false;
      final PrimaryConnector connector = PrimaryConnector(
        transportFactory: (PrimaryEndpoint ep, int id) async =>
            _PruneDiagTransport(id, ep, failSnapshot: failSnap),
        ed25519Verifier: ({required publicKey, required message, required signatureHex}) => true,
        trustedGroupPublicKey: Uint8List(32),
      );
      addTearDown(connector.dispose);

      const PrimaryEndpoint ep = PrimaryEndpoint(
        deviceId: 'dev-desktop-win-01',
        host: '127.0.0.1',
        port: 41689,
        spkiFingerprint: 'sha256:testfp',
      );
      expect(await connector.connect(ep, isTablet: false), isTrue);
      failSnap = true;
      // Reconnect WS_OPEN (is_reconnect=1) + failed SNAPSHOT_RECOVER (hit=0).
      expect(await connector.connect(ep, isTablet: false), isTrue);

      // Tier-1 helpers: RESUME_FAIL, TRANSCRIBE_FAIL, PROXY_FAILOVER.
      diagRecordStreamResume(convId: 11, count: 0, ms: 42, rc: -1001, errName: 'NET_ERR');
      diagRecordAsrTranscribe(ok: false, ms: 120, rc: 502, errName: 'ASR_502');
      diagRecordAsrTranscribe(
        ok: true,
        ms: 210,
        execDev: 'dev-mac',
        failover: true,
        fromDev: 'dev-desktop-win-01',
        toDev: 'dev-mac',
      );

      // Tier-1 audio: MIC_FAIL + SEG_DROP.
      final _StubAudioBridge denied = _StubAudioBridge(permissionAllowed: false);
      final AudioSegmentRecorder deniedRec = AudioSegmentRecorder(
        bridge: denied,
        onSegmentReady: (_) {},
      );
      addTearDown(() async {
        await deniedRec.dispose();
        await denied.ctrl.close();
      });
      expect(await deniedRec.start(), isFalse);

      final _StubAudioBridge silent = _StubAudioBridge();
      final AudioSegmentRecorder silentRec = AudioSegmentRecorder(
        bridge: silent,
        onSegmentReady: (_) {},
      );
      addTearDown(() async {
        await silentRec.dispose();
        await silent.ctrl.close();
      });
      expect(await silentRec.start(), isTrue);
      await silentRec.stop(emitFinal: true);

      final String report =
          clientDiagRing.formatTextReport(const ClientDiagMeta(client: 'android'));
      expect(report, contains('%%01CLI_WS/6/WS_OPEN(l):'));
      expect(report, contains('is_reconnect=1'));
      expect(report, contains('%%01CLI_PUSH/3/SNAPSHOT_RECOVER(l):'));
      expect(report, contains('hit=0'));
      expect(report, contains('%%01CLI_STRM/3/RESUME_FAIL(l):'));
      expect(report, contains('%%01CLI_ASR/3/TRANSCRIBE_FAIL(l):'));
      expect(report, contains('%%01CLI_ASR/4/PROXY_FAILOVER(l):'));
      expect(report, contains('%%01CLI_ASR/3/MIC_FAIL(l):'));
      expect(report, contains('%%01CLI_ASR/4/SEG_DROP(l):'));
      expect(report, isNot(contains('TRANSCRIBE_OK')));
    });
  });
}

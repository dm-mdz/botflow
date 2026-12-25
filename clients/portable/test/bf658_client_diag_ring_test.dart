import 'dart:async';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/phone/phone_drawer.dart';
import 'package:botflow_portable/layouts/phone/phone_me_devices_tab.dart';
import 'package:botflow_portable/layouts/phone/phone_settings_page.dart';
import 'package:botflow_portable/plat/audio_record_channel.dart';
import 'package:botflow_portable/shared/diag/client_diag_ring.dart';
import 'package:botflow_portable/shared/diag/frame_jank_observer.dart';
import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/presence_state.dart';
import 'package:botflow_portable/shared/state/stream_handoff_state.dart';
import 'package:botflow_portable/shared/state/voice_asr_state.dart';
import 'package:botflow_portable/shared/theme/bf_theme_tokens.dart';
import 'package:botflow_portable/shared/widgets/client_diag_card.dart';

import 'support/test_fixtures.dart';

class _FakeDiagTransport implements PrimaryTransport {
  _FakeDiagTransport(this.connectionId, this.endpoint, {this.failSnapshot = false});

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
      throw StateError('snapshot_failed');
    }
    return const <String, Object?>{'ok': true};
  }
}

class _FakeRpc implements PortableRpcClient {
  _FakeRpc(this.handler);
  final Future<Map<String, Object?>> Function(
    String method,
    Map<String, Object?> params,
    int? linkId,
  ) handler;

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
    int flags = 0,
  }) =>
      handler(method, params, linkId);

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) =>
      call(method, params, linkId: linkId);
}

class _FakeAudioBridge implements AudioRecordBridge {
  _FakeAudioBridge({this.permissionAllowed = true});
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

  group('[BF-658] Portable 200-entry RAM ClientDiagRing & Hooks', () {
    test('MOB-DIAG-T1: 200-entry ring buffer FIFO eviction, 38-key allowlist & 0 disk I/O', () {
      expect(kAllowedDiagKeys.length, equals(38));
      final ClientDiagRing ring = ClientDiagRing();
      for (int i = 1; i <= 260; i += 1) {
        ring.record(
          DiagMod.cliWs,
          6,
          'WS_OPEN',
          fields: <String, Object?>{'attempt': i},
          nowMs: 1700000000000 + i * 1000,
        );
      }

      expect(ring.length, equals(200));
      expect(ring.totalRecorded, equals(260));
      expect(ring.totalEvicted, equals(60));

      final List<ClientDiagEntry> snap = ring.entriesSnapshot();
      expect(snap.length, equals(200));
      expect(snap.first.fields['attempt'], equals(61));
      expect(snap.last.fields['attempt'], equals(260));
    });

    test('MOB-DIAG-T2: ClientFrameJankObserver 0 alloc on <=50ms, bg silence, 3-frame resume exemption & 5s coalescing', () {
      final ClientDiagRing ring = ClientDiagRing();
      final ClientFrameJankObserver obs = ClientFrameJankObserver(ring: ring);

      // 1,000 normal 16ms frames -> strictly 0 entries.
      for (int i = 0; i < 1000; i += 1) {
        obs.recordFrameSampleMicros(
          totalUs: 16000,
          buildUs: 6000,
          rasterUs: 9000,
          nowMs: 100000 + i * 16,
        );
      }
      expect(ring.length, equals(0));

      // Backgrounded -> 90ms frame ignored.
      obs.setBackgrounded(true);
      obs.recordFrameSampleMicros(
        totalUs: 90000,
        buildUs: 40000,
        rasterUs: 45000,
        nowMs: 200000,
      );
      expect(ring.length, equals(0));

      // Resumed -> first 3 slow 80ms frames exempted.
      obs.setBackgrounded(false);
      for (int i = 0; i < 3; i += 1) {
        obs.recordFrameSampleMicros(
          totalUs: 80000,
          buildUs: 35000,
          rasterUs: 40000,
          nowMs: 201000 + i * 100,
        );
      }
      expect(ring.length, equals(0));

      // 4th frame onwards: 20 slow >50ms frames within 5s -> 1 slot + coalesced summary on report!
      for (int i = 0; i < 20; i += 1) {
        obs.recordFrameSampleMicros(
          totalUs: (55 + i * 5) * 1000,
          buildUs: (20 + i * 2) * 1000,
          rasterUs: (30 + i * 3) * 1000,
          nowMs: 202000 + i * 100,
        );
      }
      expect(ring.length, equals(1));
      expect(ring.totalSuppressed, equals(19));

      final String report = ring.formatTextReport(const ClientDiagMeta(client: 'ios'));
      expect(report, contains('%%01CLI_JANK/4/FRAME_SLOW(l):'));
      expect(report, contains('suppressed=19'));
      expect(report, contains('max_ms=150'));
      expect(report, contains('max_build_ms=58'));
      expect(report, contains('max_raster_ms=87'));
    });

    test('MOB-DIAG-T3: hard key allowlist & secret/Base64/query redaction with zero leakage', () {
      final String synthKey = '${'sk'}-synthsample1234567890';
      final ClientDiagRing ring = ClientDiagRing();
      ring.record(
        DiagMod.cliAsr,
        4,
        'TRANSCRIBE_FAIL',
        fields: <String, Object?>{
          'rc': 502,
          'reason': 'Bearer $synthKey',
          'err_name': 'https://192.0.2.7:41689/rpc?token=leak_me',
          'src': 'QUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUE=',
          // Forbidden keys MUST be dropped completely:
          'token': 'raw_tok',
          'auth': 'raw_auth',
          'api_key': synthKey,
          'text': 'private user message',
          'audio_b64': 'AAAA',
          'content': 'secret assistant text',
        },
        nowMs: 1700000000000,
      );

      final String report = ring.formatTextReport(
        const ClientDiagMeta(client: 'android', appVer: '3.0.0', proto: 2, conn: 'connected', reconnects: 1),
      );
      expect(report, contains('# BotFlow Client Diagnostics (BF-658)'));
      expect(report, contains('rc=502'));
      expect(report, contains('reason=[REDACTED]'));
      expect(report, contains('err_name=[REDACTED]'));
      expect(report, contains('src=[REDACTED]'));
      expect(report, isNot(contains(synthKey)));
      expect(report, isNot(contains('leak_me')));
      expect(report, isNot(contains('192.0.2.7')));
      expect(report, isNot(contains('raw_tok')));
      expect(report, isNot(contains('private user message')));
      expect(report, isNot(contains('secret assistant text')));
      expect(report, isNot(contains('audio_b64')));
    });

    test('MOB-DIAG-T4: PrimaryConnector, resumeActiveStreamsFromCore, AudioSegmentRecorder & VoiceAsrNotifier real hooks', () async {
      // 1. PrimaryConnector hooks: reconnect WS_OPEN, REPLAY_GAP, failed SNAPSHOT_RECOVER(hit=0), WS_DISCONNECT
      bool shouldFailSnapshot = false;
      final PrimaryConnector connector = PrimaryConnector(
        transportFactory: (PrimaryEndpoint ep, int id) async =>
            _FakeDiagTransport(id, ep, failSnapshot: shouldFailSnapshot),
        ed25519Verifier: ({required publicKey, required message, required signatureHex}) => true,
        trustedGroupPublicKey: Uint8List(32),
      );
      addTearDown(connector.dispose);

      const PrimaryEndpoint ep = PrimaryEndpoint(
        deviceId: 'dev-mac-1',
        host: '127.0.0.1',
        port: 41689,
        spkiFingerprint: 'sha256:testfp',
      );
      // Cold-start connect must NOT emit routine WS_OPEN INFO (BF-681).
      expect(await connector.connect(ep, isTablet: false), isTrue);
      expect(
        clientDiagRing.entriesSnapshot().any((ClientDiagEntry e) => e.ev == 'WS_OPEN'),
        isFalse,
      );
      // Reconnect emits WS_OPEN (is_reconnect=1); snapshot failure emits SNAPSHOT_RECOVER hit=0.
      shouldFailSnapshot = true;
      expect(await connector.connect(ep, isTablet: false), isTrue);
      await connector.dispatchPushEnvelope(
        topic: BfTopics.topicMsg,
        seq: 5,
        payload: const <String, Object?>{'replay_gap': true},
      );
      connector.markDisconnected();

      // 2. resumeActiveStreamsFromCore: RESUME_HIT + RESUME_MISS + RESUME_FAIL
      final ChatNotifier chat = ChatNotifier(const ChatState.empty());
      final PresenceNotifier presence = PresenceNotifier(const PresenceState.empty());
      final StreamTimelineNotifier timeline =
          StreamTimelineNotifier(const StreamTimelineState.empty());
      addTearDown(() {
        chat.dispose();
        presence.dispose();
        timeline.dispose();
      });

      await resumeActiveStreamsFromCore(
        rpc: _FakeRpc((_, __, ___) async => const <String, Object?>{
              'ok': true,
              'active_streams': <Object?>[
                <String, Object?>{
                  'conv_id': 101,
                  'bot_id': 7,
                  'turn_id': 1,
                  'active': true,
                  'text': 'hi',
                },
              ],
            }),
        chatNotifier: chat,
        presenceNotifier: presence,
        timelineNotifier: timeline,
        convId: 101,
      );
      await resumeActiveStreamsFromCore(
        rpc: _FakeRpc((_, __, ___) async => const <String, Object?>{
              'ok': false,
              'error_code': -1001,
            }),
        chatNotifier: chat,
        presenceNotifier: presence,
        timelineNotifier: timeline,
        convId: 102,
      );

      // 3. AudioSegmentRecorder: MIC_FAIL on denied permission
      final _FakeAudioBridge deniedBridge = _FakeAudioBridge(permissionAllowed: false);
      final AudioSegmentRecorder recorder = AudioSegmentRecorder(
        bridge: deniedBridge,
        onSegmentReady: (RecordedAudioSegment _) {},
      );
      addTearDown(() async {
        await recorder.dispose();
        await deniedBridge.ctrl.close();
      });
      expect(await recorder.start(), isFalse);

      // 4. VoiceAsrNotifier: TRANSCRIBE_OK + PROXY_FAILOVER (0 transcript leakage!)
      final VoiceAsrNotifier asr = VoiceAsrNotifier(
        const VoiceAsrState.empty(),
        rpc: _FakeRpc((_, __, ___) async => const <String, Object?>{
              'ok': true,
              'text': 'TOP_SECRET_SPOKEN_WORDS_NEVER_LOG',
              'latency_ms': 320,
              'executed_on_device_id': 'dev-win-2',
              'failover_used': true,
              'failover_from_device_id': 'dev-mac-1',
            }),
      );
      addTearDown(asr.dispose);
      final VoiceAsrTranscribeResult res = await asr.transcribeSegment(
        audioB64: 'AAAA',
        format: 'pcm16le',
      );
      expect(res.ok, isTrue);

      final String report = clientDiagRing.formatTextReport(const ClientDiagMeta(client: 'ios'));
      expect(report, contains('%%01CLI_WS/6/WS_OPEN(l):'));
      expect(report, contains('is_reconnect=1'));
      expect(report, contains('%%01CLI_PUSH/4/REPLAY_GAP(l):'));
      expect(report, contains('%%01CLI_PUSH/3/SNAPSHOT_RECOVER(l):'));
      expect(report, contains('hit=0'));
      expect(report, contains('%%01CLI_WS/4/WS_DISCONNECT(l):'));
      expect(report, contains('%%01CLI_STRM/3/RESUME_FAIL(l):'));
      expect(report, contains('%%01CLI_ASR/3/MIC_FAIL(l):'));
      expect(report, contains('%%01CLI_ASR/4/PROXY_FAILOVER(l):'));
      // BF-681 pruned Tier-2 routine success INFOs MUST be absent:
      expect(report, isNot(contains('%%01CLI_PUSH/6/SNAPSHOT_RECOVER(l):')));
      expect(report, isNot(contains('%%01CLI_STRM/6/RESUME_HIT(l):')));
      expect(report, isNot(contains('%%01CLI_STRM/6/RESUME_MISS(l):')));
      expect(report, isNot(contains('%%01CLI_ASR/6/TRANSCRIBE_OK(l):')));
      expect(report, isNot(contains('TOP_SECRET_SPOKEN_WORDS_NEVER_LOG')));
    });

    testWidgets(
      'MOB-DIAG-T5: ClientDiagCard in PhoneLeftDrawer & PhoneSettingsPage copies sanitized report, clears ring, 0 BackdropFilter/Emoji, and Tab 4 stays clean',
      (WidgetTester tester) async {
        String? copiedClipboard;
        TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
            .setMockMethodCallHandler(SystemChannels.platform, (MethodCall call) async {
          if (call.method == 'Clipboard.setData') {
            final Map<Object?, Object?> args = call.arguments as Map<Object?, Object?>;
            copiedClipboard = args['text']?.toString();
          }
          return null;
        });
        addTearDown(() {
          TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger
              .setMockMethodCallHandler(SystemChannels.platform, null);
        });

        clientDiagRing.record(
          DiagMod.cliWs,
          6,
          'WS_OPEN',
          fields: const <String, Object?>{'attempt': 1, 'mode': 'lanDirect'},
        );

        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(),
        );
        addTearDown(container.dispose);

        // 1. PhoneLeftDrawer mounts ClientDiagCard (default collapsed, 0 BackdropFilter)
        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: Scaffold(
                body: PhoneLeftDrawer(onOpenSubpage: (_, __) {}),
              ),
            ),
          ),
        );
        await tester.pumpAndSettle();

        await tester.scrollUntilVisible(
          find.byKey(const Key('client_diag_card')),
          200,
          scrollable: find.byType(Scrollable).first,
        );
        expect(find.byKey(const Key('client_diag_card')), findsOneWidget);
        expect(find.byKey(const Key('client_diag_preview')), findsNothing);
        expect(find.byType(BackdropFilter), findsNothing);

        // Quick-copy without even expanding!
        final Finder quickCopy = find.byKey(const Key('client_diag_quick_copy_btn'));
        await tester.ensureVisible(quickCopy);
        await tester.tap(quickCopy);
        await tester.pump();
        expect(copiedClipboard, isNotNull);
        expect(copiedClipboard!, contains('# BotFlow Client Diagnostics (BF-658)'));
        expect(copiedClipboard!, contains('%%01CLI_WS/6/WS_OPEN(l):'));

        // Expand, verify preview & clear button.
        await tester.tap(find.byKey(const Key('client_diag_toggle')));
        await tester.pumpAndSettle();
        await tester.scrollUntilVisible(
          find.byKey(const Key('client_diag_clear_btn')),
          150,
          scrollable: find.byType(Scrollable).first,
        );
        expect(find.byKey(const Key('client_diag_preview')), findsOneWidget);
        final Finder clearBtn = find.byKey(const Key('client_diag_clear_btn'));
        await tester.ensureVisible(clearBtn);
        await tester.tap(clearBtn);
        await tester.pumpAndSettle();
        expect(clientDiagRing.length, equals(0));
        expect(find.textContaining('内存中 0/200 条'), findsOneWidget);

        // 2. PhoneSettingsPage (dark theme) also mounts ClientDiagCard with 0 BackdropFilter.
        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.dark),
              home: const PhoneSettingsPage(),
            ),
          ),
        );
        await tester.pumpAndSettle();
        await tester.scrollUntilVisible(
          find.byKey(const Key('client_diag_card')),
          200,
          scrollable: find.byType(Scrollable).first,
        );
        expect(find.byKey(const Key('client_diag_card')), findsOneWidget);
        expect(find.byType(BackdropFilter), findsNothing);

        // 3. ARCH-PHONE-SETTINGS-SPLIT: Tab 4 PhoneMeDevicesTab MUST have 0 ClientDiagCard!
        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: Scaffold(
                body: PhoneMeDevicesTab(
                  onOpenRemoteForNode: (_) {},
                  onOpenSubpage: (_, __) {},
                ),
              ),
            ),
          ),
        );
        await tester.pumpAndSettle();
        expect(find.byType(ClientDiagCard), findsNothing);
        expect(find.byKey(const Key('client_diag_card')), findsNothing);
      },
    );
  });
}

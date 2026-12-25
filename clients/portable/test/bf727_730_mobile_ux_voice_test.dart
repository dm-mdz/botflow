import 'dart:async';
import 'dart:convert';
import 'dart:math' as math;
import 'dart:typed_data';

import 'package:flutter/foundation.dart'
    show TargetPlatform, debugDefaultTargetPlatformOverride;
// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/phone/phone_fullscreen_chat_view.dart';
import 'package:botflow_portable/layouts/phone/phone_shell.dart';
import 'package:botflow_portable/plat/audio_record_channel.dart';
import 'package:botflow_portable/plat/secure_storage_channel.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/widgets/asr_settings_card.dart';
import 'package:botflow_portable/shared/widgets/chat_composer_bar.dart';
import 'package:botflow_portable/shared/widgets/chat_stream_and_process.dart';
import 'package:botflow_portable/shared/widgets/live_phase_status_line.dart';
import 'package:botflow_portable/shared/widgets/voice_record_button.dart';

import 'support/test_fixtures.dart';

Uint8List _sinePcm16(int durationMs, {required double rms, double freqHz = 440.0}) {
  final int sampleCount = (16000 * durationMs) ~/ 1000;
  final Uint8List out = Uint8List(sampleCount * 2);
  final ByteData bd = ByteData.sublistView(out);
  final double amp = (rms * math.sqrt2 * 32768.0).clamp(0.0, 32767.0);
  for (int i = 0; i < sampleCount; i += 1) {
    final int s = (math.sin(2.0 * math.pi * freqHz * i / 16000.0) * amp)
        .round()
        .clamp(-32768, 32767);
    bd.setInt16(i * 2, s, Endian.little);
  }
  return out;
}

class _SharedSpyAudioBridge implements AudioRecordBridge, AudioRecordOsNsConfigurable {
  final StreamController<AudioPcmChunk> _ctrl =
      StreamController<AudioPcmChunk>.broadcast();
  int startCount = 0;
  int stopCount = 0;
  bool nativeCapturing = false;
  Completer<void>? nextStartCompleter;
  final List<bool> osNsValues = <bool>[];
  final List<String> ops = <String>[];

  @override
  void setOsNoiseSuppression(bool enabled) {
    osNsValues.add(enabled);
  }

  @override
  Future<bool> hasPermission() async => true;

  @override
  Future<bool> requestPermission() async => true;

  @override
  Future<void> start({int sampleRate = AudioRecordChannel.defaultSampleRate}) async {
    startCount += 1;
    ops.add('start#$startCount');
    final Completer<void>? gate = nextStartCompleter;
    nextStartCompleter = null;
    if (gate != null) {
      await gate.future;
    }
    nativeCapturing = true;
  }

  @override
  Future<void> stop() async {
    stopCount += 1;
    ops.add('stop#$stopCount');
    nativeCapturing = false;
  }

  void pushPcm(int durationMs, {required double rms, double freqHz = 440.0}) {
    _ctrl.add(
      AudioPcmChunk(
        bytes: _sinePcm16(durationMs, rms: rms, freqHz: freqHz),
        rms: rms,
        durationMs: durationMs,
      ),
    );
  }

  @override
  Stream<AudioPcmChunk> get pcmStream => _ctrl.stream;

  Future<void> dispose() => _ctrl.close();
}

class _InMemorySecureStorage extends SecureStorageChannel {
  _InMemorySecureStorage() : super(channel: const MethodChannel('bf.test/bf727_730_sec'));

  final Map<String, Uint8List> store = <String, Uint8List>{};
  Completer<Uint8List?>? pendingGet;

  @override
  Future<void> put(String key, Uint8List value) async {
    store[key] = Uint8List.fromList(value);
  }

  @override
  Future<Uint8List?> get(String key) async {
    final Completer<Uint8List?>? p = pendingGet;
    pendingGet = null;
    if (p != null) {
      return p.future;
    }
    final Uint8List? raw = store[key];
    return raw == null ? null : Uint8List.fromList(raw);
  }
}

class _VoiceTestRpc implements PortableRpcClient {
  Completer<Map<String, Object?>>? pendingTranscribe;
  final List<Completer<Map<String, Object?>>> pendingTranscribeQueue =
      <Completer<Map<String, Object?>>>[];
  int transcribeCalls = 0;
  int sendCalls = 0;
  String nextTranscript = '实时转写文本';

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    if (method == 'voice.asr.config.get') {
      return const <String, Object?>{
        'ok': true,
        'enabled': true,
        'mode': 'local',
        'endpoint_url': 'http://127.0.0.1:8765/v1/audio/transcriptions',
        'model': 'sensevoice-v2',
        'language': 'auto',
      };
    }
    if (method == 'voice.asr.transcribe') {
      transcribeCalls += 1;
      if (pendingTranscribeQueue.isNotEmpty) {
        return pendingTranscribeQueue.removeAt(0).future;
      }
      final Completer<Map<String, Object?>>? gate = pendingTranscribe;
      pendingTranscribe = null;
      if (gate != null) {
        return gate.future;
      }
      return <String, Object?>{'ok': true, 'text': nextTranscript};
    }
    if (method == 'chat.msg.send') {
      sendCalls += 1;
      return <String, Object?>{
        'ok': true,
        'msg_id': 9000 + sendCalls,
        'client_msg_id': params['client_msg_id'] ?? 'cm_$sendCalls',
      };
    }
    if (method == 'chat.slash.exec') {
      return const <String, Object?>{'ok': true, 'message': '已执行'};
    }
    return const <String, Object?>{'ok': true};
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) async =>
      const <String, Object?>{'ok': true};
}

const BotItem _testBot = BotItem(
  id: 101,
  projId: 1,
  groupId: 1,
  name: '测试研发 Bot',
  roleTitle: '研发',
  vendorId: 'claude',
  modelId: 'claude-sonnet-4-5',
  execDeviceId: 'mac-mini',
  bindEpoch: 1,
  permMode: 'ask',
  accentColorValue: 0xFF5B8AF5,
);

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  group('[BF-727] TC-BF727-01..03 Send Auto-Stop, Shared-Bridge Lease Fence & Old 120s Deadline', () {
    testWidgets('TC-BF727-01a: manual mic-tap stop (discardPending:false) keeps drain eligible and inserts EXACTLY 1 final transcript',
        (WidgetTester tester) async {
      final _SharedSpyAudioBridge bridge = _SharedSpyAudioBridge();
      addTearDown(bridge.dispose);
      final _VoiceTestRpc rpc = _VoiceTestRpc()..nextTranscript = '手动停止尾段';
      final _InMemorySecureStorage storage = _InMemorySecureStorage();
      final List<String> inserted = <String>[];

      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          rpcClient: rpc,
          extra: <Override>[
            audioRecordChannelProvider.overrideWithValue(bridge),
            secureStorageChannelProvider.overrideWithValue(storage),
            voiceOsNsProvider.overrideWith(
              (Ref ref) => VoiceOsNsNotifier(storage: storage, preloadedEnabled: true, autoLoad: false),
            ),
            voiceAsrProvider.overrideWith(
              (Ref ref) => VoiceAsrNotifier(
                const VoiceAsrState(loaded: true, config: VoiceAsrConfig(enabled: true)),
                rpc: rpc,
              ),
            ),
          ],
        ),
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            home: Scaffold(
              body: VoiceRecordButton(onInsertTranscript: inserted.add),
            ),
          ),
        ),
      );

      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pump();
      expect(bridge.nativeCapturing, isTrue);

      // Speak 400ms (buffered, no pause commit yet) -> tap manual mic stop -> must drain & emit 1 final transcript.
      bridge.pushPcm(400, rms: 0.08);
      await tester.pump();
      expect(inserted, isEmpty);

      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pump();
      await tester.pump();

      expect(bridge.nativeCapturing, isFalse);
      expect(rpc.transcribeCalls, equals(1));
      expect(inserted, equals(<String>['手动停止尾段']));
    });

    testWidgets('TC-BF727-01b: Phone & Tablet ChatComposerBar auto-stop + discardPending on Send, convId switch & dispose (0 backfilled transcripts)',
        (WidgetTester tester) async {
      for (final bool isPhone in <bool>[true, false]) {
        final _SharedSpyAudioBridge bridge = _SharedSpyAudioBridge();
        addTearDown(bridge.dispose);
        final _VoiceTestRpc rpc = _VoiceTestRpc();
        final _InMemorySecureStorage storage = _InMemorySecureStorage();

        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(
            rpcClient: rpc,
            extra: <Override>[
              audioRecordChannelProvider.overrideWithValue(bridge),
              secureStorageChannelProvider.overrideWithValue(storage),
              voiceOsNsProvider.overrideWith(
                (Ref ref) => VoiceOsNsNotifier(storage: storage, preloadedEnabled: true, autoLoad: false),
              ),
              voiceAsrProvider.overrideWith(
                (Ref ref) => VoiceAsrNotifier(
                  const VoiceAsrState(loaded: true, config: VoiceAsrConfig(enabled: true)),
                  rpc: rpc,
                ),
              ),
            ],
          ),
        );
        addTearDown(container.dispose);

        final ValueNotifier<int> convIdNotifier = ValueNotifier<int>(501);
        addTearDown(convIdNotifier.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            key: ValueKey<bool>(isPhone),
            container: container,
            child: MaterialApp(
              home: Scaffold(
                body: ValueListenableBuilder<int>(
                  valueListenable: convIdNotifier,
                  builder: (BuildContext _, int convId, Widget? __) => ChatComposerBar(
                    bot: _testBot,
                    convId: convId,
                    v21MobileStyle: isPhone,
                  ),
                ),
              ),
            ),
          ),
        );
        await tester.pump();

        // 1) Start recording, queue an in-flight ASR request, draft text, then tap Send!
        await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
        await tester.pump();
        expect(bridge.nativeCapturing, isTrue);

        final Completer<Map<String, Object?>> staleAsr = Completer<Map<String, Object?>>();
        rpc.pendingTranscribe = staleAsr;
        // Trigger mid-session VAD commit so ASR is in-flight right before Send.
        bridge.pushPcm(400, rms: 0.08);
        bridge.pushPcm(920, rms: 0.001);
        await tester.pump();
        expect(rpc.transcribeCalls, equals(1));

        container.read(chatProvider.notifier).setDraft(501, '立刻发送消息');
        await tester.pump();
        await tester.tap(find.byKey(const Key('composer_send_btn')));
        await tester.pump();

        expect(bridge.nativeCapturing, isFalse);
        expect(container.read(chatProvider).draftFor(501), isEmpty);

        // Late in-flight ASR resolves AFTER Send -> MUST be discarded (0 draft backfill!).
        staleAsr.complete(const <String, Object?>{'ok': true, 'text': '过期脏转写'});
        await tester.pump();
        expect(container.read(chatProvider).draftFor(501), isEmpty);

        // 2) Start recording in Conv 501, switch convId -> 502 -> must stop & discard!
        await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
        await tester.pump();
        expect(bridge.nativeCapturing, isTrue);

        final Completer<Map<String, Object?>> staleConvAsr = Completer<Map<String, Object?>>();
        rpc.pendingTranscribe = staleConvAsr;
        bridge.pushPcm(400, rms: 0.08);
        bridge.pushPcm(920, rms: 0.001);
        await tester.pump();

        convIdNotifier.value = 502;
        await tester.pump();
        expect(bridge.nativeCapturing, isFalse);

        staleConvAsr.complete(const <String, Object?>{'ok': true, 'text': '串会话脏文本'});
        await tester.pump();
        expect(container.read(chatProvider).draftFor(502), isEmpty);
        expect(container.read(chatProvider).draftFor(501), isEmpty);

        // 3) Dispose while actively recording -> stops cleanly with 0 errors.
        await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
        await tester.pump();
        expect(bridge.nativeCapturing, isTrue);
        await tester.pumpWidget(const SizedBox.shrink());
        await tester.pump();
        expect(bridge.nativeCapturing, isFalse);
      }
    });

    testWidgets('TC-BF727-02: stale Start A (ensureLoaded OR mid-bridge.start) NEVER calls bridge.stop() on active Session B sharing ONE AudioRecordBridge',
        (WidgetTester tester) async {
      debugDefaultTargetPlatformOverride = TargetPlatform.iOS;
      addTearDown(() => debugDefaultTargetPlatformOverride = null);

      final _SharedSpyAudioBridge sharedBridge = _SharedSpyAudioBridge();
      addTearDown(sharedBridge.dispose);
      final _VoiceTestRpc rpc = _VoiceTestRpc()..nextTranscript = '会话B正常转写';
      final _InMemorySecureStorage storage = _InMemorySecureStorage();
      final Completer<Uint8List?> pendingPref = Completer<Uint8List?>();
      storage.pendingGet = pendingPref;

      final VoiceRecordController controller = VoiceRecordController();
      final List<String> transcripts = <String>[];

      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          rpcClient: rpc,
          extra: <Override>[
            audioRecordChannelProvider.overrideWithValue(sharedBridge),
            secureStorageChannelProvider.overrideWithValue(storage),
            voiceAsrProvider.overrideWith(
              (Ref ref) => VoiceAsrNotifier(
                const VoiceAsrState(loaded: true, config: VoiceAsrConfig(enabled: true)),
                rpc: rpc,
              ),
            ),
          ],
        ),
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            home: Scaffold(
              body: VoiceRecordButton(
                controller: controller,
                onInsertTranscript: transcripts.add,
              ),
            ),
          ),
        ),
      );

      // Case 1: Start A pending inside ensureLoaded() -> discard -> Start B -> pendingPref resolves!
      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pump();
      expect(sharedBridge.startCount, equals(0));

      await controller.stopRecording(discardPending: true);
      await tester.pump();

      // Complete storage so Session B can start cleanly, while Start A's continuation runs stale.
      pendingPref.complete(Uint8List.fromList(utf8.encode('1')));
      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pump();
      await tester.pump();

      expect(sharedBridge.startCount, equals(1));
      expect(sharedBridge.stopCount, equals(0));
      expect(sharedBridge.nativeCapturing, isTrue);

      // Push PCM on shared bridge -> Session B MUST receive chunks & transcribe uninterrupted!
      sharedBridge.pushPcm(400, rms: 0.08);
      sharedBridge.pushPcm(920, rms: 0.001);
      await tester.pump();
      await tester.pump();
      expect(transcripts, equals(<String>['会话B正常转写']));

      await controller.stopRecording(discardPending: true);
      await tester.pump();

      // Case 2: Start A pending MID-bridge.start() -> discard -> Start B queued -> Start A resolves!
      final Completer<void> startAGate = Completer<void>();
      sharedBridge.nextStartCompleter = startAGate;
      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pump();
      // Discard Start A while bridge.start() is still in flight.
      await controller.stopRecording(discardPending: true);
      await tester.pump();

      // Start Session B on the SAME shared bridge.
      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pump();

      // Release Start A's delayed bridge.start(): per-bridge serialized queue must
      // clean up A first, then start B cleanly, leaving B capturing uninterrupted!
      startAGate.complete();
      await tester.pump();
      await tester.pump();

      expect(sharedBridge.nativeCapturing, isTrue);
      expect(sharedBridge.ops.last, startsWith('start#'));

      transcripts.clear();
      rpc.nextTranscript = '会话B串口锁保活';
      sharedBridge.pushPcm(400, rms: 0.08);
      sharedBridge.pushPcm(920, rms: 0.001);
      await tester.pump();
      await tester.pump();
      expect(transcripts, equals(<String>['会话B串口锁保活']));

      await controller.stopRecording(discardPending: true);
      await tester.pump();
    });

    testWidgets('TC-BF727-03: crossing discarded Session A 120s deadline triggers 0 stale onAutoStopped/onNotice, while active Session B reaching 120s auto-stops normally',
        (WidgetTester tester) async {
      final _SharedSpyAudioBridge bridge = _SharedSpyAudioBridge();
      addTearDown(bridge.dispose);
      final _VoiceTestRpc rpc = _VoiceTestRpc();
      final _InMemorySecureStorage storage = _InMemorySecureStorage();
      final VoiceRecordController controller = VoiceRecordController();
      final List<String> notices = <String>[];

      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          rpcClient: rpc,
          extra: <Override>[
            audioRecordChannelProvider.overrideWithValue(bridge),
            secureStorageChannelProvider.overrideWithValue(storage),
            voiceOsNsProvider.overrideWith(
              (Ref ref) => VoiceOsNsNotifier(storage: storage, preloadedEnabled: true, autoLoad: false),
            ),
            voiceAsrProvider.overrideWith(
              (Ref ref) => VoiceAsrNotifier(
                const VoiceAsrState(loaded: true, config: VoiceAsrConfig(enabled: true)),
                rpc: rpc,
              ),
            ),
          ],
        ),
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            home: Scaffold(
              body: VoiceRecordButton(
                controller: controller,
                onInsertTranscript: (_) {},
                onNotice: notices.add,
              ),
            ),
          ),
        ),
      );

      // Start Session A, discard at t=10s, advance past old t=120s deadline -> 0 stale auto-stop!
      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pump(const Duration(seconds: 10));
      await controller.stopRecording(discardPending: true);
      await tester.pump(const Duration(seconds: 115));
      expect(notices, isEmpty);
      expect(bridge.nativeCapturing, isFalse);

      // Start Session B and genuinely let it reach 120s -> valid session-limit auto-stop fires!
      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pump();
      expect(bridge.nativeCapturing, isTrue);

      await tester.pump(const Duration(seconds: 121));
      expect(bridge.nativeCapturing, isFalse);
      expect(notices.length, equals(1));
      expect(notices.single, contains('120 秒'));
    });

    testWidgets('TC-BF727-04 (QA P1-1): manual-stop Session A (slow ASR) + immediate Session B (fast ASR) preserves chronological [A, B] order with 0 leaked ticker; explicit discard drops both',
        (WidgetTester tester) async {
      final _SharedSpyAudioBridge bridge = _SharedSpyAudioBridge();
      addTearDown(bridge.dispose);
      final _VoiceTestRpc rpc = _VoiceTestRpc();
      final _InMemorySecureStorage storage = _InMemorySecureStorage();
      final VoiceRecordController controller = VoiceRecordController();
      final List<String> transcripts = <String>[];

      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          rpcClient: rpc,
          extra: <Override>[
            audioRecordChannelProvider.overrideWithValue(bridge),
            secureStorageChannelProvider.overrideWithValue(storage),
            voiceOsNsProvider.overrideWith(
              (Ref ref) => VoiceOsNsNotifier(storage: storage, preloadedEnabled: true, autoLoad: false),
            ),
            voiceAsrProvider.overrideWith(
              (Ref ref) => VoiceAsrNotifier(
                const VoiceAsrState(loaded: true, config: VoiceAsrConfig(enabled: true)),
                rpc: rpc,
              ),
            ),
          ],
        ),
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            home: Scaffold(
              body: VoiceRecordButton(
                controller: controller,
                onInsertTranscript: transcripts.add,
              ),
            ),
          ),
        ),
      );

      // Session A: record -> manual stop (emitFinal: true) while ASR A is delayed.
      final Completer<Map<String, Object?>> asrA = Completer<Map<String, Object?>>();
      final Completer<Map<String, Object?>> asrB = Completer<Map<String, Object?>>();
      rpc.pendingTranscribeQueue.addAll(<Completer<Map<String, Object?>>>[asrA, asrB]);

      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pump();
      bridge.pushPcm(400, rms: 0.08);
      await tester.pump();
      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pump();
      expect(rpc.transcribeCalls, equals(1));
      expect(find.byKey(const Key('composer_voice_transcribing')), findsOneWidget);

      // Immediately start Session B while Session A's manual-stop ASR is STILL in flight!
      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pump();
      expect(bridge.nativeCapturing, isTrue);
      bridge.pushPcm(400, rms: 0.08);
      await tester.pump();
      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pump();
      expect(rpc.transcribeCalls, equals(2));

      // Resolve Session B FASTER than Session A -> must NOT insert B before A!
      asrB.complete(const <String, Object?>{'ok': true, 'text': 'B新段'});
      await tester.pump();
      expect(transcripts, isEmpty);

      // Now resolve Session A -> BOTH insert in strict chronological order [A, B]!
      asrA.complete(const <String, Object?>{'ok': true, 'text': 'A尾段'});
      await tester.pump();
      await tester.pump();
      expect(transcripts, equals(<String>['A尾段', 'B新段']));
      expect(controller.isActive, isFalse);
      expect(find.byKey(const Key('composer_voice_transcribing')), findsNothing);
      // Zero leaked idle ticker: pumpAndSettle MUST complete immediately!
      await tester.pumpAndSettle(
        const Duration(milliseconds: 50),
        EnginePhase.sendSemanticsUpdate,
        const Duration(seconds: 2),
      );

      // Part 2: Explicit discardPending:true while both A2 and B2 are pending drops BOTH with 0 transcripts & 0 leaked ticker!
      transcripts.clear();
      final Completer<Map<String, Object?>> asrA2 = Completer<Map<String, Object?>>();
      final Completer<Map<String, Object?>> asrB2 = Completer<Map<String, Object?>>();
      rpc.pendingTranscribeQueue.addAll(<Completer<Map<String, Object?>>>[asrA2, asrB2]);

      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pump();
      bridge.pushPcm(400, rms: 0.08);
      await tester.pump();
      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pump();

      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pump();
      bridge.pushPcm(400, rms: 0.08);
      await tester.pump();
      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pump();

      await controller.stopRecording(discardPending: true);
      await tester.pump();
      expect(controller.isActive, isFalse);

      asrA2.complete(const <String, Object?>{'ok': true, 'text': '应丢弃A2'});
      asrB2.complete(const <String, Object?>{'ok': true, 'text': '应丢弃B2'});
      await tester.pump();
      await tester.pump();
      expect(transcripts, isEmpty);
      expect(controller.isActive, isFalse);
      await tester.pumpAndSettle(
        const Duration(milliseconds: 50),
        EnginePhase.sendSemanticsUpdate,
        const Duration(seconds: 2),
      );
    });
  });

  group('[BF-728] TC-BF728-01..03 iOS VPIO OS-NS Default & Calibrated Provisional VAD + Spike Debounce', () {
    test('TC-BF728-01: defaultEnabled=true (VPIO OS-NS ON) while saved 0 preserves raw RemoteIO', () async {
      expect(VoiceOsNsNotifier.defaultEnabled, isTrue);
      final _InMemorySecureStorage storage = _InMemorySecureStorage();
      final VoiceOsNsNotifier fresh = VoiceOsNsNotifier(storage: storage);
      expect(await fresh.ensureLoaded(), isTrue);
      fresh.dispose();

      storage.store[VoiceOsNsNotifier.storageKey] = Uint8List.fromList(utf8.encode('0'));
      final VoiceOsNsNotifier savedOff = VoiceOsNsNotifier(storage: storage);
      expect(await savedOff.ensureLoaded(), isFalse);
      savedOff.dispose();
    });

    test('TC-BF728-02a: calibrated calcYiweiAudioLevel math & cold 15x20ms (300ms) level=15 short word -> 0ms onset delay emits EXACTLY 1 PCM segment', () {
      expect(VoiceVadDetector.calcYiweiAudioLevel(0.00327), equals(8));
      expect(VoiceVadDetector.calcYiweiAudioLevel(0.00355), equals(15));
      expect(VoiceVadDetector.calcYiweiAudioLevel(0.00562), equals(37));
      expect(VoiceVadDetector.calcYiweiAudioLevel(0.01778), equals(68));
      expect(VoiceVadDetector.calcYiweiAudioLevel(0.03162), equals(80));

      final List<RecordedAudioSegment> segs = <RecordedAudioSegment>[];
      final VoiceVadDetector vad = VoiceVadDetector(onSegmentReady: segs.add);

      // Feed 15 cold 20ms frames (300ms) at -49 dBFS (rms=0.00355 -> level 15), NO prior silence!
      for (int i = 0; i < 15; i += 1) {
        vad.ingestPcmFrame(
          pcmBytes: _sinePcm16(20, rms: 0.00355),
          rms: 0.00355,
          sampleRate: 16000,
          chunkMs: 20,
        );
      }
      // 0ms onset delay: immediately voiced on frame 1 with fixed Yiwei_C threshold 8!
      expect(vad.hasSpoken, isTrue);
      expect(vad.voicedMs, equals(300));
      // Followed by 900ms silence -> commits 1 segment cleanly!
      vad.ingestPcmFrame(
        pcmBytes: _sinePcm16(900, rms: 0.0005),
        rms: 0.0005,
        sampleRate: 16000,
        chunkMs: 900,
      );
      expect(vad.noiseFloorLevel, equals(0.0));
      expect(vad.noiseFloorSeeded, isTrue);
      expect(vad.effectiveLevelThreshold, equals(VoiceVadDetector.yiweiLevelThreshold));
      expect(segs.length, equals(1));
    });

    test('TC-BF728-02b (BF-736 Yiwei_C 1:1 parity): fixed threshold=8 never climbs under quiet room/speech; sub-threshold silence preserves 300ms preroll and returns silent on stop', () {
      // Part 1: Sub-threshold quiet room (< level 8) -> stop returns 'silent', 0 segments, 300ms preroll preserved!
      final List<RecordedAudioSegment> quietSegs = <RecordedAudioSegment>[];
      final VoiceVadDetector quietVad = VoiceVadDetector(onSegmentReady: quietSegs.add);
      for (int i = 0; i < 30; i += 1) {
        quietVad.ingestPcmFrame(
          pcmBytes: _sinePcm16(20, rms: 0.001),
          rms: 0.001,
          sampleRate: 16000,
          chunkMs: 20,
        );
      }
      expect(quietVad.noiseFloorSeeded, isTrue);
      expect(quietVad.noiseFloorLevel, equals(0.0));
      expect(quietVad.effectiveLevelThreshold, equals(VoiceVadDetector.yiweiLevelThreshold));
      expect(quietVad.hasSpoken, isFalse);
      expect(quietVad.utterSpoken, isFalse);
      expect(quietVad.prerollBytes, equals(9600));
      expect(quietSegs, isEmpty);
      expect(quietVad.finishOnStop(emitFinal: true), equals('silent'));
      expect(quietSegs, isEmpty);

      // Part 2: 600ms soft steady syllable (level=37) -> NEVER suppressed as adaptive floor -> commits on 900ms silence!
      final List<RecordedAudioSegment> segs = <RecordedAudioSegment>[];
      final VoiceVadDetector vad = VoiceVadDetector(onSegmentReady: segs.add);
      for (int i = 0; i < 30; i += 1) {
        vad.ingestPcmFrame(
          pcmBytes: _sinePcm16(20, rms: 0.00562),
          rms: 0.00562,
          sampleRate: 16000,
          chunkMs: 20,
        );
      }
      expect(vad.hasSpoken, isTrue);
      expect(vad.voicedMs, equals(600));
      expect(vad.noiseFloorLevel, equals(0.0));
      expect(vad.effectiveLevelThreshold, equals(VoiceVadDetector.yiweiLevelThreshold));

      vad.ingestPcmFrame(pcmBytes: _sinePcm16(880, rms: 0.0005), rms: 0.0005, sampleRate: 16000, chunkMs: 880);
      expect(segs, isEmpty);
      expect(vad.trailingSilenceMs, equals(880));

      vad.ingestPcmFrame(pcmBytes: _sinePcm16(20, rms: 0.0005), rms: 0.0005, sampleRate: 16000, chunkMs: 20);
      expect(segs.length, equals(1));
      expect(segs.first.isFinal, isFalse);
      expect(vad.noiseFloorLevel, equals(0.0));
      expect(vad.effectiveLevelThreshold, equals(VoiceVadDetector.yiweiLevelThreshold));
    });

    test('TC-BF728-03 (BF-736 Yiwei_C 1:1 parity): single 20ms speech continuation at 880ms (short) and 740ms (long) immediately resets trailingSilenceMs to 0 with 0 premature split', () {
      // Short utterance (< 3s, 890ms pause threshold): resume at 880ms
      final List<RecordedAudioSegment> shortSegs = <RecordedAudioSegment>[];
      final VoiceVadDetector shortVad = VoiceVadDetector(onSegmentReady: shortSegs.add);
      shortVad.ingestPcmFrame(pcmBytes: _sinePcm16(1000, rms: 0.05), rms: 0.05, sampleRate: 16000, chunkMs: 1000);
      shortVad.ingestPcmFrame(pcmBytes: _sinePcm16(880, rms: 0.001), rms: 0.001, sampleRate: 16000, chunkMs: 880);
      expect(shortVad.trailingSilenceMs, equals(880));
      expect(shortSegs, isEmpty);

      // Frame 1 at 880ms: immediately resets trailingSilenceMs to 0 (Yiwei_C 1:1 single-frame reset!).
      shortVad.ingestPcmFrame(pcmBytes: _sinePcm16(20, rms: 0.05), rms: 0.05, sampleRate: 16000, chunkMs: 20);
      expect(shortSegs, isEmpty);
      expect(shortVad.trailingSilenceMs, equals(0));

      // Frame 2 (40ms sustained continuation): stays at 0!
      shortVad.ingestPcmFrame(pcmBytes: _sinePcm16(20, rms: 0.05), rms: 0.05, sampleRate: 16000, chunkMs: 20);
      expect(shortSegs, isEmpty);
      expect(shortVad.trailingSilenceMs, equals(0));

      // Long utterance (>= 3s, 760ms pause threshold): resume at 740ms
      final List<RecordedAudioSegment> longSegs = <RecordedAudioSegment>[];
      final VoiceVadDetector longVad = VoiceVadDetector(onSegmentReady: longSegs.add);
      longVad.ingestPcmFrame(pcmBytes: _sinePcm16(3200, rms: 0.05), rms: 0.05, sampleRate: 16000, chunkMs: 3200);
      longVad.ingestPcmFrame(pcmBytes: _sinePcm16(740, rms: 0.001), rms: 0.001, sampleRate: 16000, chunkMs: 740);
      expect(longVad.trailingSilenceMs, equals(740));
      expect(longSegs, isEmpty);

      longVad.ingestPcmFrame(pcmBytes: _sinePcm16(20, rms: 0.05), rms: 0.05, sampleRate: 16000, chunkMs: 20);
      expect(longSegs, isEmpty);
      expect(longVad.trailingSilenceMs, equals(0));

      longVad.ingestPcmFrame(pcmBytes: _sinePcm16(20, rms: 0.05), rms: 0.05, sampleRate: 16000, chunkMs: 20);
      expect(longSegs, isEmpty);
      expect(longVad.trailingSilenceMs, equals(0));
    });
  });

  group('[BF-729] TC-BF729-01 Desktop-Parity 5 Status Labels, 249ms/250ms Boundary & Cancel->Retry Reset', () {
    test('formatLabel matches Desktop turn-process-model.ts 1:1 across 5 labels, 249ms vs 250ms, customPhaseLabel & post-output', () {
      TurnStreamSnapshot snap(
        String phase, {
        String custom = '',
        String content = '',
        String thinking = '',
        List<TurnToolStep> tools = const <TurnToolStep>[],
      }) =>
          TurnStreamSnapshot(
            convId: 1,
            botId: 1,
            turnId: 1,
            active: true,
            phase: phase,
            startedAtMs: 1000,
            customPhaseLabel: custom,
            content: content,
            thinkingText: thinking,
            toolSteps: tools,
          );

      // 1) connecting / session
      expect(LivePhaseStatusLine.formatLabel(snapshot: snap('connecting'), shownElapsedMs: 249, hasContent: false, hasDetails: false), equals('正在连接引擎…'));
      expect(LivePhaseStatusLine.formatLabel(snapshot: snap('connecting'), shownElapsedMs: 250, hasContent: false, hasDetails: false), equals('正在连接引擎… · 0s'));
      expect(LivePhaseStatusLine.formatLabel(snapshot: snap('session'), shownElapsedMs: 2000, hasContent: false, hasDetails: false), equals('正在连接引擎… · 2s'));

      // 2) configuring
      expect(LivePhaseStatusLine.formatLabel(snapshot: snap('configuring'), shownElapsedMs: 249, hasContent: false, hasDetails: false), equals('正在同步模型与权限配置…'));
      expect(LivePhaseStatusLine.formatLabel(snapshot: snap('configuring'), shownElapsedMs: 250, hasContent: false, hasDetails: false), equals('正在同步模型与权限配置… · 0s'));

      // 3) ready / unknown
      expect(LivePhaseStatusLine.formatLabel(snapshot: snap('ready'), shownElapsedMs: 249, hasContent: false, hasDetails: false), equals('引擎已连接，等待回复…'));
      expect(LivePhaseStatusLine.formatLabel(snapshot: snap('ready'), shownElapsedMs: 250, hasContent: false, hasDetails: false), equals('引擎已连接，等待回复… · 0s'));

      // 4) pre-output thinking / streaming / waiting / prompt_sent
      for (final String p in <String>['thinking', 'streaming', 'waiting', 'prompt_sent']) {
        expect(LivePhaseStatusLine.formatLabel(snapshot: snap(p), shownElapsedMs: 249, hasContent: false, hasDetails: false), equals('等待首字响应…'));
        expect(LivePhaseStatusLine.formatLabel(snapshot: snap(p), shownElapsedMs: 250, hasContent: false, hasDetails: false), equals('等待首字响应… · 0s'));
      }

      // 5) post-output / hasDetails unconditional elapsed + optional step
      expect(
        LivePhaseStatusLine.formatLabel(snapshot: snap('thinking', thinking: '分析中'), shownElapsedMs: 120, hasContent: false, hasDetails: true),
        equals('思考中 · 0s'),
      );
      expect(
        LivePhaseStatusLine.formatLabel(
          snapshot: snap('streaming', content: '结果', tools: const <TurnToolStep>[TurnToolStep(toolId: 't1', name: 'read_file', status: 'done')]),
          shownElapsedMs: 2100,
          hasContent: true,
          hasDetails: true,
        ),
        equals('正在处理 · 2s · 读取文件'),
      );

      // customPhaseLabel honors >=250ms while raw shell commands sanitize; tool_calling preserves BF-630
      expect(LivePhaseStatusLine.formatLabel(snapshot: snap('connecting', custom: '加载工作区'), shownElapsedMs: 249, hasContent: false, hasDetails: false), equals('加载工作区'));
      expect(LivePhaseStatusLine.formatLabel(snapshot: snap('connecting', custom: '加载工作区'), shownElapsedMs: 250, hasContent: false, hasDetails: false), equals('加载工作区 · 0s'));
      expect(LivePhaseStatusLine.formatLabel(snapshot: snap('tool_calling'), shownElapsedMs: 3000, hasContent: false, hasDetails: true), equals('执行工具中… · 3s'));
      expect(LivePhaseStatusLine.formatLabel(snapshot: snap('cancelling'), shownElapsedMs: 249, hasContent: false, hasDetails: false), equals('正在停止当前生成…'));
      expect(LivePhaseStatusLine.formatLabel(snapshot: snap('cancelling'), shownElapsedMs: 250, hasContent: false, hasDetails: false), equals('正在停止当前生成… · 0s'));
    });

    testWidgets('Both LivePhaseStatusLine and LiveTurnStreamBubble share SSOT labels & reset elapsed cleanly across cancelling -> cancelled -> retry',
        (WidgetTester tester) async {
      final int nowMs = DateTime.now().millisecondsSinceEpoch;
      final ValueNotifier<TurnStreamSnapshot> snapNotifier = ValueNotifier<TurnStreamSnapshot>(
        TurnStreamSnapshot(
          convId: 77,
          botId: 101,
          turnId: 0,
          active: true,
          phase: 'cancelling',
          startedAtMs: nowMs - 4000,
        ),
      );
      addTearDown(snapNotifier.dispose);

      await tester.pumpWidget(
        ProviderScope(
          key: const ValueKey<String>('bf728_asr_settings_copy_scope'),
          overrides: buildTestFixtureOverrides(),
          child: MaterialApp(
            home: Scaffold(
              body: ValueListenableBuilder<TurnStreamSnapshot>(
                valueListenable: snapNotifier,
                builder: (BuildContext _, TurnStreamSnapshot s, Widget? __) => Column(
                  children: <Widget>[
                    LivePhaseStatusLine(
                      snapshot: s,
                      hasContent: s.content.isNotEmpty,
                      hasDetails: s.thinkingText.isNotEmpty || s.toolSteps.isNotEmpty,
                      labelKey: const Key('bf729_line_label'),
                    ),
                    LiveTurnStreamBubble(snapshot: s, botName: '测试 Bot'),
                  ],
                ),
              ),
            ),
          ),
        ),
      );
      await tester.pump();

      expect(tester.widget<Text>(find.byKey(const Key('bf729_line_label'))).data, equals('正在停止当前生成… · 4s'));
      expect(tester.widget<Text>(find.byKey(const Key('live_turn_phase_label'))).data, equals('正在停止当前生成… · 4s'));

      // Terminal cancelled freezes timer
      snapNotifier.value = TurnStreamSnapshot(
        convId: 77,
        botId: 101,
        turnId: 0,
        active: false,
        phase: 'cancelled',
        startedAtMs: nowMs - 4000,
        elapsedMs: 4100,
      );
      await tester.pump();
      expect(tester.state<LivePhaseStatusLineState>(find.byType(LivePhaseStatusLine)).hasActiveTimer, isFalse);
      expect(tester.state<LiveTurnStreamBubbleState>(find.byType(LiveTurnStreamBubble)).hasActiveTimer, isFalse);

      // Fresh retry turn resets elapsed cleanly to 0ms (< 250ms -> hides elapsed suffix on BOTH widgets!)
      final int retryStartMs = DateTime.now().millisecondsSinceEpoch;
      snapNotifier.value = TurnStreamSnapshot(
        convId: 77,
        botId: 101,
        turnId: 0,
        active: true,
        phase: 'configuring',
        startedAtMs: retryStartMs,
      );
      await tester.pump();
      expect(tester.widget<Text>(find.byKey(const Key('bf729_line_label'))).data, equals('正在同步模型与权限配置…'));
      expect(tester.widget<Text>(find.byKey(const Key('live_turn_phase_label'))).data, equals('正在同步模型与权限配置…'));
    });

    testWidgets('TC-BF729-02 (QA P2): LivePhaseStatusLine one-shot 250ms timer refreshes 249ms -> 250ms promptly and cancels cleanly on early dispose',
        (WidgetTester tester) async {
      final int nowMs = DateTime.now().millisecondsSinceEpoch + 20;
      await tester.pumpWidget(
        ProviderScope(
          overrides: buildTestFixtureOverrides(),
          child: MaterialApp(
            home: Scaffold(
              body: LivePhaseStatusLine(
                snapshot: TurnStreamSnapshot(
                  convId: 78,
                  botId: 101,
                  turnId: 5,
                  active: true,
                  phase: 'configuring',
                  startedAtMs: nowMs,
                ),
                labelKey: const Key('bf729_oneshot_label'),
              ),
            ),
          ),
        ),
      );
      await tester.pump();
      expect(tester.widget<Text>(find.byKey(const Key('bf729_oneshot_label'))).data, equals('正在同步模型与权限配置…'));

      // At 249ms: still hidden (no ' · 0s' yet).
      await tester.pump(const Duration(milliseconds: 249));
      expect(tester.widget<Text>(find.byKey(const Key('bf729_oneshot_label'))).data, equals('正在同步模型与权限配置…'));

      // At 250ms (+1ms): one-shot timer fires promptly WITHOUT waiting 1000ms for SharedSecondTicker!
      await tester.pump(const Duration(milliseconds: 1));
      expect(tester.widget<Text>(find.byKey(const Key('bf729_oneshot_label'))).data, equals('正在同步模型与权限配置… · 0s'));

      // Early dispose before 250ms on a fresh turn leaves 0 pending timers.
      await tester.pumpWidget(const SizedBox.shrink());
      await tester.pump();
      await tester.pumpWidget(
        ProviderScope(
          key: const ValueKey<String>('bf729_early_dispose_scope'),
          overrides: buildTestFixtureOverrides(),
          child: MaterialApp(
            home: Scaffold(
              body: LivePhaseStatusLine(
                snapshot: TurnStreamSnapshot(
                  convId: 79,
                  botId: 101,
                  turnId: 6,
                  active: true,
                  phase: 'connecting',
                  startedAtMs: DateTime.now().millisecondsSinceEpoch,
                ),
                labelKey: const Key('bf729_early_label'),
              ),
            ),
          ),
        ),
      );
      await tester.pump(const Duration(milliseconds: 100));
      await tester.pumpWidget(const SizedBox.shrink());
      await tester.pump();
    });
  });

  group('[BF-730] TC-BF730-01..03 iOS Left-Edge Interactive Swipe-Back & Android PopScope Isolation', () {
    Future<void> pumpFullscreenChat(
      WidgetTester tester, {
      required TargetPlatform platform,
      required VoidCallback onBack,
    }) async {
      debugDefaultTargetPlatformOverride = platform;
      addTearDown(() => debugDefaultTargetPlatformOverride = null);
      tester.view.physicalSize = const Size(390, 844);
      tester.view.devicePixelRatio = 1.0;
      addTearDown(() {
        tester.view.resetPhysicalSize();
        tester.view.resetDevicePixelRatio();
      });

      await tester.pumpWidget(
        ProviderScope(
          key: const ValueKey<String>('bf728_asr_settings_copy_scope'),
          overrides: buildTestFixtureOverrides(),
          child: MaterialApp(
            home: PhoneFullscreenChatView(
              bot: _testBot,
              convId: 501,
              onBack: onBack,
              onTapBotSpace: () {},
              onSelectConversation: (_) {},
              onOpenStreamRemote: (_) {},
            ),
          ),
        ),
      );
      await tester.pump();
    }

    testWidgets('TC-BF730-01: iOS left-edge swipe from x=24pt and x=30pt live-translates and triggers onBack()',
        (WidgetTester tester) async {
      for (final double startX in <double>[24.0, 30.0]) {
        int backCount = 0;
        await pumpFullscreenChat(
          tester,
          platform: TargetPlatform.iOS,
          onBack: () => backCount += 1,
        );
        expect(find.byKey(const Key('phone_chat_ios_edge_swipe_strip')), findsOneWidget);

        final TestGesture gesture = await tester.startGesture(Offset(startX, 320));
        await gesture.moveBy(const Offset(30, 0));
        await tester.pump();
        await gesture.moveBy(const Offset(130, 0));
        await tester.pump();

        // Mid-drag live Transform.translate offset > 0!
        final Finder translateFinder = find.byKey(const Key('phone_chat_swipe_translate'));
        expect(translateFinder, findsOneWidget);
        final Transform t = tester.widget<Transform>(translateFinder);
        expect(t.transform.getTranslation().x, greaterThan(0.0));

        await gesture.up();
        await tester.pumpAndSettle();
        expect(backCount, equals(1));
      }
    });

    testWidgets('TC-BF730-02 (QA P1-3): short drag & dragCancel spring back to dx=0, mid-spring dispose is leak-free, left-edge vertical scroll scrolls list, x=120pt body drag unaffected, composer unfocus/refocus & chat_back_btn intact',
        (WidgetTester tester) async {
      int backCount = 0;
      debugDefaultTargetPlatformOverride = TargetPlatform.iOS;
      addTearDown(() => debugDefaultTargetPlatformOverride = null);
      tester.view.physicalSize = const Size(390, 844);
      tester.view.devicePixelRatio = 1.0;
      addTearDown(() {
        tester.view.resetPhysicalSize();
        tester.view.resetDevicePixelRatio();
      });

      final List<ChatMessage> longHistory = List<ChatMessage>.generate(
        30,
        (int i) => ChatMessage(
          convId: 501,
          convSeq: i + 1,
          msgId: 1000 + i,
          clientMsgId: 'm_$i',
          senderName: i.isEven ? '你' : _testBot.name,
          isUser: i.isEven,
          content: '历史消息条目 #$i — 用于验证左边缘垂直滚动不触发右滑返回，长度足够换行显示。',
          createdAtMs: 1733390000000 + i * 1000,
        ),
      );
      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          extra: <Override>[
            chatProvider.overrideWith(
              (Ref ref) => ChatNotifier(
                const ChatState.empty().copyWith(
                  activeConvId: 501,
                  messagesByConv: <int, List<ChatMessage>>{501: longHistory},
                ),
                rpc: TestPortableRpcClient(),
              ),
            ),
          ],
        ),
      );
      addTearDown(container.dispose);

      double readSwipeDx() {
        final Transform t = tester.widget<Transform>(
          find.byKey(const Key('phone_chat_swipe_translate')),
        );
        return t.transform.getTranslation().x;
      }

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            home: PhoneFullscreenChatView(
              bot: _testBot,
              convId: 501,
              onBack: () => backCount += 1,
              onTapBotSpace: () {},
              onSelectConversation: (_) {},
              onOpenStreamRemote: (_) {},
            ),
          ),
        ),
      );
      await tester.pumpAndSettle();

      // 1) Composer focus -> left-edge swipe unfocuses keyboard -> short drag springs back cleanly to dx=0 -> re-tap composer focuses cleanly.
      final Finder composerInput = find.byKey(const Key('chat_composer_input_501'));
      final FocusNode composerFocusNode =
          tester.widget<TextField>(composerInput).focusNode!;
      await tester.tap(composerInput);
      await tester.pump();
      expect(composerFocusNode.hasFocus, isTrue);

      final TestGesture shortDrag = await tester.startGesture(const Offset(24, 340));
      await shortDrag.moveBy(const Offset(24, 0));
      await tester.pump();
      expect(composerFocusNode.hasFocus, isFalse);
      await shortDrag.moveBy(const Offset(36, 0));
      await tester.pump();
      expect(readSwipeDx(), greaterThan(0.0));
      await shortDrag.up();
      await tester.pumpAndSettle();
      expect(backCount, equals(0));
      expect(readSwipeDx(), equals(0.0));

      // Re-tap composer still focuses cleanly after spring-back.
      await tester.tap(composerInput);
      await tester.pump();
      expect(composerFocusNode.hasFocus, isTrue);

      // 2) onHorizontalDragCancel springs cleanly back to dx=0 without popping.
      final TestGesture cancelDrag = await tester.startGesture(const Offset(24, 340));
      await cancelDrag.moveBy(const Offset(24, 0));
      await tester.pump();
      await cancelDrag.moveBy(const Offset(42, 0));
      await tester.pump();
      expect(readSwipeDx(), greaterThan(0.0));
      await cancelDrag.cancel();
      await tester.pumpAndSettle();
      expect(backCount, equals(0));
      expect(readSwipeDx(), equals(0.0));

      // 3) Vertical scroll starting inside left edge (x=20pt <= 32pt) scrolls message list with 0 swipe-back!
      final ScrollableState listScrollable =
          tester.state<ScrollableState>(find.byType(Scrollable).first);
      expect(listScrollable.position.maxScrollExtent, greaterThan(0.0));
      final double offsetBefore = listScrollable.position.pixels;
      if (offsetBefore > 0.0) {
        await tester.dragFrom(const Offset(20, 260), const Offset(0, 220));
        await tester.pumpAndSettle();
        expect(listScrollable.position.pixels, lessThan(offsetBefore));
      } else {
        await tester.dragFrom(const Offset(20, 460), const Offset(0, -220));
        await tester.pumpAndSettle();
        expect(listScrollable.position.pixels, greaterThan(offsetBefore));
      }
      expect(readSwipeDx(), equals(0.0));
      expect(backCount, equals(0));

      // 4) Drag starting in message body (x=120pt) -> does NOT translate or pop.
      final TestGesture bodyDrag = await tester.startGesture(const Offset(120, 340));
      await bodyDrag.moveBy(const Offset(160, 0));
      await tester.pump();
      expect(readSwipeDx(), equals(0.0));
      await bodyDrag.up();
      await tester.pumpAndSettle();
      expect(backCount, equals(0));

      // 5) Tapping chat_back_btn (left: 14, overlapping width:32 strip) STILL triggers onBack()!
      await tester.tap(find.byKey(const Key('chat_back_btn')));
      await tester.pump();
      expect(backCount, equals(1));

      // 6) Mid-spring widget disposal -> 0 leaked AnimationController, 0 setState-after-dispose!
      final TestGesture midSpringDrag = await tester.startGesture(const Offset(24, 340));
      await midSpringDrag.moveBy(const Offset(24, 0));
      await tester.pump();
      await midSpringDrag.moveBy(const Offset(45, 0));
      await tester.pump();
      await midSpringDrag.up();
      await tester.pump(const Duration(milliseconds: 60));
      expect(readSwipeDx(), greaterThan(0.0));
      await tester.pumpWidget(const SizedBox.shrink());
      await tester.pumpAndSettle();
    });

    testWidgets('TC-BF730-03 (QA P1-3): real Android PopScope system-back via PhoneShell handlePopRoute closes fullscreen chat without iOS edge strip',
        (WidgetTester tester) async {
      debugDefaultTargetPlatformOverride = TargetPlatform.android;
      addTearDown(() => debugDefaultTargetPlatformOverride = null);
      tester.view.physicalSize = const Size(390, 844);
      tester.view.devicePixelRatio = 1.0;
      addTearDown(() {
        tester.view.resetPhysicalSize();
        tester.view.resetDevicePixelRatio();
      });

      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          extra: <Override>[
            phoneFullScreenConvIdProvider.overrideWith((Ref _) => 101),
          ],
        ),
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: const MaterialApp(home: PhoneShell()),
        ),
      );
      await tester.pump();
      await tester.pump(const Duration(milliseconds: 300));

      // Fullscreen chat is open on Android, iOS edge strip is absent.
      expect(find.byKey(const Key('phone_fullscreen_chat')), findsOneWidget);
      expect(find.byKey(const Key('phone_chat_ios_edge_swipe_strip')), findsNothing);

      // Trigger REAL Android system back (PopScope.onPopInvokedWithResult via handlePopRoute, NOT toolbar button tap!).
      await tester.binding.handlePopRoute();
      await tester.pump();
      await tester.pump(const Duration(milliseconds: 300));

      expect(find.byKey(const Key('phone_fullscreen_chat')), findsNothing);
      expect(find.byKey(const Key('phone_shell_root')), findsOneWidget);
      expect(container.read(phoneFullScreenConvIdProvider), isNull);

      // Quick verify AsrSettingsCard BF-728 default-ON subtitle on iOS
      await tester.pumpWidget(const SizedBox.shrink());
      await tester.pump();
      debugDefaultTargetPlatformOverride = TargetPlatform.iOS;
      final _InMemorySecureStorage storage = _InMemorySecureStorage();
      await tester.pumpWidget(
        ProviderScope(
          key: const ValueKey<String>('bf728_asr_settings_copy_scope'),
          overrides: buildTestFixtureOverrides(
            extra: <Override>[
              secureStorageChannelProvider.overrideWithValue(storage),
              voiceOsNsProvider.overrideWith(
                (Ref ref) => VoiceOsNsNotifier(storage: storage, autoLoad: false),
              ),
            ],
          ),
          child: const MaterialApp(
            home: Scaffold(body: SingleChildScrollView(child: AsrSettingsCard())),
          ),
        ),
      );
      await tester.pumpAndSettle();
      expect(find.textContaining('默认开启'), findsOneWidget);
      expect(tester.widget<Switch>(find.byKey(const Key('settings_asr_os_ns_toggle'))).value, isTrue);
    });

    testWidgets('TC-BF730-04 (QA P1-2): active VoiceRecordButton inside PhoneFullscreenChatView survives short left-edge drag/spring-back and cancelled drag without disposal, emitting final transcript on manual stop',
        (WidgetTester tester) async {
      debugDefaultTargetPlatformOverride = TargetPlatform.iOS;
      addTearDown(() => debugDefaultTargetPlatformOverride = null);
      tester.view.physicalSize = const Size(390, 844);
      tester.view.devicePixelRatio = 1.0;
      addTearDown(() {
        tester.view.resetPhysicalSize();
        tester.view.resetDevicePixelRatio();
      });

      final _SharedSpyAudioBridge bridge = _SharedSpyAudioBridge();
      addTearDown(bridge.dispose);
      final _VoiceTestRpc rpc = _VoiceTestRpc()..nextTranscript = '拖拽保活尾段';
      final _InMemorySecureStorage storage = _InMemorySecureStorage();

      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          rpcClient: rpc,
          extra: <Override>[
            audioRecordChannelProvider.overrideWithValue(bridge),
            secureStorageChannelProvider.overrideWithValue(storage),
            voiceOsNsProvider.overrideWith(
              (Ref ref) => VoiceOsNsNotifier(storage: storage, preloadedEnabled: true, autoLoad: false),
            ),
            voiceAsrProvider.overrideWith(
              (Ref ref) => VoiceAsrNotifier(
                const VoiceAsrState(loaded: true, config: VoiceAsrConfig(enabled: true)),
                rpc: rpc,
              ),
            ),
          ],
        ),
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            home: PhoneFullscreenChatView(
              bot: _testBot,
              convId: 501,
              onBack: () {},
              onTapBotSpace: () {},
              onSelectConversation: (_) {},
              onOpenStreamRemote: (_) {},
            ),
          ),
        ),
      );
      await tester.pump();

      // Start active voice recording inside PhoneFullscreenChatView.
      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pump();
      expect(bridge.nativeCapturing, isTrue);
      expect(bridge.stopCount, equals(0));

      // 1) Short left-edge drag + release -> spring-back MUST NOT dispose VoiceRecordButton!
      final TestGesture shortDrag = await tester.startGesture(const Offset(24, 340));
      await shortDrag.moveBy(const Offset(24, 0));
      await tester.pump();
      await shortDrag.moveBy(const Offset(36, 0));
      await tester.pump();
      expect(bridge.nativeCapturing, isTrue);
      expect(bridge.stopCount, equals(0));
      await shortDrag.up();
      await tester.pump();
      await tester.pump(const Duration(milliseconds: 260));
      expect(
        tester.widget<Transform>(find.byKey(const Key('phone_chat_swipe_translate'))).transform.getTranslation().x,
        equals(0.0),
      );
      expect(bridge.nativeCapturing, isTrue);
      expect(bridge.stopCount, equals(0));

      // 2) Cancelled left-edge drag -> spring-back MUST NOT dispose VoiceRecordButton!
      final TestGesture cancelDrag = await tester.startGesture(const Offset(24, 340));
      await cancelDrag.moveBy(const Offset(24, 0));
      await tester.pump();
      await cancelDrag.moveBy(const Offset(36, 0));
      await tester.pump();
      await cancelDrag.cancel();
      await tester.pump();
      await tester.pump(const Duration(milliseconds: 260));
      expect(
        tester.widget<Transform>(find.byKey(const Key('phone_chat_swipe_translate'))).transform.getTranslation().x,
        equals(0.0),
      );
      expect(bridge.nativeCapturing, isTrue);
      expect(bridge.stopCount, equals(0));

      // 3) PCM capture continues uninterrupted & manual stop emits final transcript into draft!
      bridge.pushPcm(400, rms: 0.08);
      await tester.pump();
      await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
      await tester.pump();
      await tester.pump();

      expect(bridge.nativeCapturing, isFalse);
      expect(rpc.transcribeCalls, equals(1));
      expect(container.read(chatProvider).draftFor(501), equals('拖拽保活尾段'));
    });
  });
}

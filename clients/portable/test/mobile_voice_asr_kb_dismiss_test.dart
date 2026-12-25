import 'dart:async';
import 'dart:typed_data';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/phone/phone_muse_space.dart';
import 'package:botflow_portable/plat/audio_record_channel.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/theme/bf_ui_primitives.dart';
import 'package:botflow_portable/shared/widgets/chat_widgets.dart';
import 'package:botflow_portable/shared/widgets/plush_avatar.dart';

import 'support/test_fixtures.dart';

class _VoiceTestRpc implements PortableRpcClient {
  _VoiceTestRpc({this.asrEnabledOnServer = true, this.transcript = '测试转写结果'});

  final bool asrEnabledOnServer;
  final String transcript;
  final List<({String method, Map<String, Object?> params})> calls =
      <({String method, Map<String, Object?> params})>[];

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async {
    calls.add((method: method, params: Map<String, Object?>.from(params)));
    if (method == 'voice.asr.config.get') {
      return <String, Object?>{
        'ok': true,
        'enabled': asrEnabledOnServer,
        'mode': 'local',
        'language': 'zh',
        'format_bullets': false,
      };
    }
    if (method == 'voice.asr.transcribe') {
      return <String, Object?>{
        'ok': true,
        'text': transcript,
        'latency_ms': 42,
      };
    }
    return <String, Object?>{'ok': true};
  }

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) =>
      call(method, params, linkId: linkId);
}

class _FakeMicBridge implements AudioRecordBridge {
  final StreamController<AudioPcmChunk> controller =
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
  Stream<AudioPcmChunk> get pcmStream => controller.stream;

  void emitPcm(
    int byteLen, {
    required double rms,
    int? durationMs,
    int fillByte = 0,
  }) {
    final Uint8List buf = Uint8List(byteLen);
    if (fillByte != 0) {
      buf.fillRange(0, byteLen, fillByte);
    }
    controller.add(
      AudioPcmChunk(
        bytes: buf,
        rms: rms,
        sampleRate: 16000,
        durationMs: durationMs,
      ),
    );
  }

  Future<void> close() => controller.close();
}

void main() {
  group('BUG 1: Soft keyboard dismiss on tap/drag above composer & mic tap', () {
    Widget buildPhoneChatHarness(ProviderContainer container, BotItem bot) {
      return UncontrolledProviderScope(
        container: container,
        child: MaterialApp(
          theme: buildBotFlowTheme(Brightness.light),
          home: PhoneFullscreenChatView(
            bot: bot,
            convId: 101,
            onBack: () {},
            onTapBotSpace: () {},
            onSelectConversation: (_) {},
            onOpenStreamRemote: (_) {},
          ),
        ),
      );
    }

    Future<void> focusComposer(WidgetTester tester) async {
      final Finder inputFinder = find.byKey(const Key('chat_composer_input_101'));
      expect(inputFinder, findsOneWidget);
      await tester.tap(inputFinder);
      await tester.pump();
      final EditableText editable =
          tester.widget<EditableText>(find.descendant(of: inputFinder, matching: find.byType(EditableText)));
      expect(editable.focusNode.hasFocus, isTrue);
    }

    bool composerHasFocus(WidgetTester tester) {
      final Finder inputFinder = find.byKey(const Key('chat_composer_input_101'));
      final EditableText editable =
          tester.widget<EditableText>(find.descendant(of: inputFinder, matching: find.byType(EditableText)));
      return editable.focusNode.hasFocus;
    }

    testWidgets(
      'tapping hero topbar blank space, message list, and floating controls row blank gap unfocuses composer; dragging message list also unfocuses',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(390, 844);
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.reset);

        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(),
        );
        addTearDown(container.dispose);

        // Seed enough messages so the message list is scrollable for drag test.
        final ChatNotifier chat = container.read(chatProvider.notifier);
        for (int i = 1; i <= 18; i += 1) {
          chat.upsertMessage(
            ChatMessage(
              convId: 101,
              convSeq: 200 + i,
              msgId: 9000 + i,
              clientMsgId: 'kb_msg_$i',
              senderName: i.isOdd ? '我' : '主控Bot',
              isUser: i.isOdd,
              content: '测试键盘收起消息 #$i：点击或拖动消息区应立即隐藏软键盘',
              createdAtMs: 1700000000000 + i * 1000,
            ),
          );
        }

        final BotItem bot = container.read(workspaceProvider).bots.first;
        await tester.pumpWidget(buildPhoneChatHarness(container, bot));
        await tester.pumpAndSettle();

        // 1) Tap blank space on hero topbar (left of center avatar, below back btn) -> unfocuses.
        await focusComposer(tester);
        final Rect topbarRect =
            tester.getRect(find.byKey(const Key('phone_chat_hero_topbar')));
        await tester.tapAt(Offset(topbarRect.left + 64, topbarRect.bottom - 12));
        await tester.pump();
        expect(composerHasFocus(tester), isFalse);

        // 2) Tap blank gap in phone_composer_controls_row (between perm pill & context ring) -> unfocuses.
        await focusComposer(tester);
        final Rect permRect =
            tester.getRect(find.byKey(const Key('composer_perm_btn')));
        final Rect ringRect = tester.getRect(find.byType(ContextRingIndicator));
        expect(ringRect.left - permRect.right, greaterThan(16));
        final Offset controlsGap = Offset(
          (permRect.right + ringRect.left) / 2,
          permRect.center.dy,
        );
        await tester.tapAt(controlsGap);
        await tester.pump();
        expect(composerHasFocus(tester), isFalse);

        // 3) Tap inside message list area -> unfocuses.
        await focusComposer(tester);
        final Rect listRect = tester.getRect(find.byType(ChatMessageList));
        await tester.tapAt(listRect.center);
        await tester.pump();
        expect(composerHasFocus(tester), isFalse);

        // 4) Drag/scroll message list -> keyboardDismissBehavior.onDrag unfocuses.
        await focusComposer(tester);
        final ListView lv = tester.widget<ListView>(
          find.descendant(
            of: find.byType(ChatMessageList),
            matching: find.byType(ListView),
          ),
        );
        expect(
          lv.keyboardDismissBehavior,
          equals(ScrollViewKeyboardDismissBehavior.onDrag),
        );
        await tester.drag(find.byType(ChatMessageList), const Offset(0, 120));
        await tester.pumpAndSettle();
        expect(composerHasFocus(tester), isFalse);
      },
    );
  });

  group('BUG 2: Desktop-aligned Mobile Voice ASR VAD & auto-load config', () {
    test('empty-record instant close: stop() with only silence emits 0 segments and reports silent', () async {
      final _FakeMicBridge bridge = _FakeMicBridge();
      addTearDown(bridge.close);

      final List<RecordedAudioSegment> segments = <RecordedAudioSegment>[];
      final List<String> emptyReasons = <String>[];
      final AudioSegmentRecorder recorder = AudioSegmentRecorder(
        bridge: bridge,
        onSegmentReady: segments.add,
        onEmptyAudio: emptyReasons.add,
      );
      addTearDown(recorder.dispose);

      expect(await recorder.start(), isTrue);

      // Feed 2.5s of quiet room silence (< Yiwei level 8 / -50 dBFS).
      for (int i = 0; i < 25; i += 1) {
        bridge.emitPcm(3200, rms: 0.002, durationMs: 100);
      }
      await Future<void>.delayed(Duration.zero);
      expect(recorder.hasSpoken, isFalse);
      expect(recorder.bufferedBytes, equals(0));
      expect(recorder.prerollBytes, lessThanOrEqualTo(9600));

      // Stop with emitFinal: true -> 0 segments emitted (0 ASR RPC calls!).
      await recorder.stop(emitFinal: true);
      expect(segments, isEmpty);
      expect(emptyReasons, equals(<String>['silent']));
      expect(bridge.stopCount, equals(1));
    });

    test('leading silence dropped with ~300ms pre-roll preserved & 20s silent cap never flushes', () async {
      final _FakeMicBridge bridge = _FakeMicBridge();
      addTearDown(bridge.close);

      final List<RecordedAudioSegment> segments = <RecordedAudioSegment>[];
      final AudioSegmentRecorder recorder = AudioSegmentRecorder(
        bridge: bridge,
        onSegmentReady: segments.add,
      );
      addTearDown(recorder.dispose);

      expect(await recorder.start(), isTrue);

      // Feed 25 seconds of pure room silence (> 20s maxSegmentBytes!): must emit 0 segments!
      for (int i = 0; i < 250; i += 1) {
        bridge.emitPcm(3200, rms: 0.003, durationMs: 100, fillByte: 1);
      }
      await Future<void>.delayed(Duration.zero);
      expect(segments, isEmpty);
      expect(recorder.bufferedBytes, equals(0));
      expect(recorder.prerollBytes, equals(9600)); // Exact 300ms @ 16kHz * 2B

      // Now speak for 1.0s (32000B) and stop -> segment must be ~1.3s (300ms pre-roll + 1.0s speech), NOT 26s!
      for (int i = 0; i < 10; i += 1) {
        bridge.emitPcm(3200, rms: 0.12, durationMs: 100, fillByte: 2);
      }
      await Future<void>.delayed(Duration.zero);
      await recorder.stop(emitFinal: true);

      expect(segments.length, equals(1));
      expect(segments.first.isFinal, isTrue);
      // 9600B pre-roll + 32000B speech = 41600B (1300ms)
      expect(segments.first.pcmBytes.length, equals(41600));
      expect(segments.first.durationMs, equals(1300));
      // Verify pre-roll bytes came first, followed by speech bytes!
      expect(segments.first.pcmBytes.first, equals(1));
      expect(segments.first.pcmBytes.last, equals(2));
    });

    // Updated per BF-679 (S3 R2 PASS R1220-180831, 1:1 Yiwei_C parity):
    // Two-tier pause commit: < 3s spoken -> 890ms, >= 3s spoken -> 760ms.
    test('Yiwei 1:1 VAD pause commits at 890ms (<3s) and 760ms (>=3s) and trims trailing silence', () async {
      expect(AudioRecordChannel.resolveSilenceCommitMs(1000), equals(890));
      expect(AudioRecordChannel.resolveSilenceCommitMs(2999), equals(890));
      expect(AudioRecordChannel.resolveSilenceCommitMs(3000), equals(760));
      expect(AudioRecordChannel.resolveSilenceCommitMs(7999), equals(760));
      expect(AudioRecordChannel.resolveSilenceCommitMs(8000), equals(760));
      expect(AudioRecordChannel.resolveSilenceCommitMs(12000), equals(760));

      final _FakeMicBridge bridge = _FakeMicBridge();
      addTearDown(bridge.close);
      final List<RecordedAudioSegment> segments = <RecordedAudioSegment>[];
      final AudioSegmentRecorder recorder = AudioSegmentRecorder(
        bridge: bridge,
        onSegmentReady: segments.add,
      );
      addTearDown(recorder.dispose);
      expect(await recorder.start(), isTrue);

      // Tier 1 (< 3s spoken -> 890ms pause): 1.5s speech + 700ms silence (NOT committed) + 200ms silence (COMMITS!)
      bridge.emitPcm(48000, rms: 0.10, durationMs: 1500);
      bridge.emitPcm(22400, rms: 0.002, durationMs: 700);
      await Future<void>.delayed(Duration.zero);
      expect(segments.length, equals(0));
      bridge.emitPcm(6400, rms: 0.002, durationMs: 200);
      await Future<void>.delayed(Duration.zero);
      expect(segments.length, equals(1));
      expect(segments[0].isFinal, isFalse);
      // Trailing 900ms silence trimmed down to 100ms (3200B): 48000 + 3200 = 51200B.
      expect(segments[0].pcmBytes.length, equals(51200));

      // Tier 2 (>= 3s spoken -> 760ms pause): 4.0s speech + 600ms silence (NOT committed) + 160ms silence (COMMITS!)
      bridge.emitPcm(128000, rms: 0.10, durationMs: 4000);
      bridge.emitPcm(19200, rms: 0.002, durationMs: 600);
      await Future<void>.delayed(Duration.zero);
      expect(segments.length, equals(1));
      bridge.emitPcm(5120, rms: 0.002, durationMs: 160);
      await Future<void>.delayed(Duration.zero);
      expect(segments.length, equals(2));
      expect(recorder.isRecording, isTrue);
    });

    test('Yiwei 1:1 level threshold ignores sub-threshold room silence (<8) and captures quiet speech (>=8)', () async {
      final _FakeMicBridge bridge = _FakeMicBridge();
      addTearDown(bridge.close);
      final List<RecordedAudioSegment> segments = <RecordedAudioSegment>[];
      final AudioSegmentRecorder recorder = AudioSegmentRecorder(
        bridge: bridge,
        onSegmentReady: segments.add,
      );
      addTearDown(recorder.dispose);
      expect(await recorder.start(), isTrue);

      // Sub-threshold room silence (rms=0.002 -> Yiwei level 0 < 8) never false-triggers.
      for (int i = 0; i < 15; i += 1) {
        bridge.emitPcm(3200, rms: 0.002, durationMs: 100);
      }
      await Future<void>.delayed(Duration.zero);
      expect(recorder.hasSpoken, isFalse);

      // Quiet far-field speech (rms=0.025 -> Yiwei level ~75 >= 8) triggers cleanly!
      bridge.emitPcm(16000, rms: 0.025, durationMs: 500);
      await Future<void>.delayed(Duration.zero);
      expect(recorder.hasSpoken, isTrue);
      await recorder.stop(emitFinal: true);
      expect(segments.length, equals(1));
    });

    testWidgets(
      'VoiceRecordButton auto-loads ASR config when !loaded, unfocuses keyboard on mic tap, and inserts transcript without re-focusing',
      (WidgetTester tester) async {
        final _VoiceTestRpc rpc = _VoiceTestRpc(
          asrEnabledOnServer: true,
          transcript: '你好语音测试',
        );
        final _FakeMicBridge bridge = _FakeMicBridge();
        addTearDown(bridge.close);

        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(
            rpcClient: rpc,
            extra: <Override>[
              // Intentionally unloaded initial ASR state (loaded: false, enabled: false)!
              voiceAsrProvider.overrideWith(
                (Ref ref) => VoiceAsrNotifier(
                  const VoiceAsrState.empty(),
                  rpc: rpc,
                ),
              ),
              audioRecordChannelProvider.overrideWithValue(bridge),
            ],
          ),
        );
        addTearDown(container.dispose);

        final BotItem bot = container.read(workspaceProvider).bots.first;
        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: Scaffold(
                body: Align(
                  alignment: Alignment.bottomCenter,
                  child: ChatComposerBar(
                    bot: bot,
                    convId: 101,
                    v21MobileStyle: true,
                  ),
                ),
              ),
            ),
          ),
        );
        await tester.pumpAndSettle();

        // Focus composer text field first (simulating open soft keyboard).
        final Finder inputFinder = find.byKey(const Key('chat_composer_input_101'));
        await tester.tap(inputFinder);
        await tester.pump();
        EditableText editable = tester.widget<EditableText>(
          find.descendant(of: inputFinder, matching: find.byType(EditableText)),
        );
        expect(editable.focusNode.hasFocus, isTrue);
        expect(container.read(voiceAsrProvider).loaded, isFalse);

        // Tap mic button -> MUST unfocus keyboard, auto-load voice.asr.config.get, and start recording!
        await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
        await tester.pump();
        await tester.pump(const Duration(milliseconds: 50));

        editable = tester.widget<EditableText>(
          find.descendant(of: inputFinder, matching: find.byType(EditableText)),
        );
        expect(editable.focusNode.hasFocus, isFalse);
        expect(container.read(voiceAsrProvider).loaded, isTrue);
        expect(container.read(voiceAsrProvider).config.enabled, isTrue);
        expect(
          rpc.calls.where((c) => c.method == 'voice.asr.config.get').length,
          equals(1),
        );
        expect(find.byKey(const Key('composer_voice_recording_pill')), findsOneWidget);

        // Emit speech + tap stop -> transcribes and inserts into composer WITHOUT popping keyboard back up!
        bridge.emitPcm(32000, rms: 0.14, durationMs: 1000);
        await tester.pump();
        await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
        await tester.pumpAndSettle();

        expect(container.read(chatProvider).draftFor(101), equals('你好语音测试'));
        editable = tester.widget<EditableText>(
          find.descendant(of: inputFinder, matching: find.byType(EditableText)),
        );
        expect(editable.controller.text, equals('你好语音测试'));
        expect(editable.focusNode.hasFocus, isFalse);

        // Second recording: pure silence -> empty-record instant close with 0 new transcribe calls!
        final int priorTranscribeCalls =
            rpc.calls.where((c) => c.method == 'voice.asr.transcribe').length;
        expect(priorTranscribeCalls, equals(1));

        await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
        await tester.pump();
        await tester.pump(const Duration(milliseconds: 50));
        bridge.emitPcm(16000, rms: 0.002, durationMs: 500);
        await tester.pump();
        await tester.tap(find.byKey(const Key('composer_voice_record_btn')));
        await tester.pumpAndSettle();

        expect(
          rpc.calls.where((c) => c.method == 'voice.asr.transcribe').length,
          equals(1),
        );
      },
    );
  });
}

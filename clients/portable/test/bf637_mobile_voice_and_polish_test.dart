import 'dart:async';
import 'dart:typed_data';

import 'package:botflow_portable/plat/audio_record_channel.dart';
import 'package:botflow_portable/shared/proto/gen/vendors.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/presence_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/theme/bf_ui_primitives.dart';
import 'package:botflow_portable/shared/widgets/chat_widgets.dart';
import 'package:botflow_portable/shared/widgets/composer_model_popover.dart';
import 'package:botflow_portable/shared/widgets/composer_perm_popover.dart';
import 'package:botflow_portable/shared/widgets/model_tier_selector.dart';
import 'package:botflow_portable/shared/widgets/voice_record_button.dart';
import 'package:botflow_portable/shared/widgets/voice_wave_painter.dart';
// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'support/test_fixtures.dart';

class _FlushingFakeBridge implements AudioRecordBridge {
  _FlushingFakeBridge({this.tailChunkOnStop});

  final AudioPcmChunk? tailChunkOnStop;
  final StreamController<AudioPcmChunk> controller =
      StreamController<AudioPcmChunk>.broadcast();
  int startCount = 0;
  int stopCount = 0;

  @override
  Future<bool> hasPermission() async => true;

  @override
  Future<bool> requestPermission() async => true;

  @override
  Future<void> start({
    int sampleRate = AudioRecordChannel.defaultSampleRate,
  }) async {
    startCount += 1;
  }

  @override
  Future<void> stop() async {
    stopCount += 1;
    final AudioPcmChunk? tail = tailChunkOnStop;
    if (tail != null) {
      controller.add(tail);
    }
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

class _ControlledUpdateRpc implements PortableRpcClient {
  final List<({String method, Map<String, Object?> params})> calls =
      <({String method, Map<String, Object?> params})>[];
  Future<Map<String, Object?>> Function(
    String method,
    Map<String, Object?> params,
  )? handler;

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
    Duration timeout = const Duration(seconds: 10),
  }) async {
    calls.add((method: method, params: Map<String, Object?>.from(params)));
    if (handler != null) {
      return handler!(method, params);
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

void main() {
  group('BF-637 Part A: Afar-aligned voice pickup, tail flush, meter & waveform', () {
    test('stop(emitFinal: true) drains native tail chunk BEFORE VAD finalization so last syllables are never dropped', () async {
      final Uint8List tailBytes = Uint8List(3200)..fillRange(0, 3200, 0x5A);
      final _FlushingFakeBridge bridge = _FlushingFakeBridge(
        tailChunkOnStop: AudioPcmChunk(
          bytes: tailBytes,
          rms: 0.14,
          sampleRate: 16000,
          durationMs: 100,
        ),
      );
      addTearDown(bridge.close);

      final List<RecordedAudioSegment> segments = <RecordedAudioSegment>[];
      final AudioSegmentRecorder recorder = AudioSegmentRecorder(
        bridge: bridge,
        onSegmentReady: segments.add,
      );
      addTearDown(recorder.dispose);

      expect(await recorder.start(), isTrue);
      // Only 100ms spoken before manual stop; the flushed 100ms tail lifts total to 200ms (>= 150ms)!
      bridge.emitPcm(3200, rms: 0.14, durationMs: 100, fillByte: 0x22);
      await Future<void>.delayed(Duration.zero);

      await recorder.stop(emitFinal: true);
      expect(bridge.stopCount, equals(1));
      expect(segments.length, equals(1));
      expect(segments.first.isFinal, isTrue);
      expect(segments.first.pcmBytes.length, equals(6400));
      expect(segments.first.pcmBytes.first, equals(0x22));
      expect(segments.first.pcmBytes.last, equals(0x5A));
    });

    test('calibrateMeterLevel matches 1:1 Yiwei_C perceptual log curve and preserves quiet speech levels', () async {
      expect(AudioRecordChannel.calibrateMeterLevel(0.0), equals(0.0));
      expect(AudioRecordChannel.calibrateMeterLevel(0.002), equals(0.0));
      expect(AudioRecordChannel.calibrateMeterLevel(0.0309), closeTo(0.80, 0.01));
      expect(AudioRecordChannel.calibrateMeterLevel(0.0722), closeTo(0.95, 0.01));
      expect(AudioRecordChannel.calibrateMeterLevel(0.10), equals(1.0));
      expect(AudioRecordChannel.calibrateMeterLevel(0.35), equals(1.0));

      final _FlushingFakeBridge bridge = _FlushingFakeBridge();
      addTearDown(bridge.close);
      final List<double> levels = <double>[];
      final AudioSegmentRecorder recorder = AudioSegmentRecorder(
        bridge: bridge,
        onSegmentReady: (_) {},
        onLevelChanged: levels.add,
      );
      addTearDown(recorder.dispose);

      expect(await recorder.start(), isTrue);
      bridge.emitPcm(1600, rms: 0.002, durationMs: 50);
      bridge.emitPcm(1600, rms: 0.0309, durationMs: 50);
      bridge.emitPcm(1600, rms: 0.10, durationMs: 50);
      await Future<void>.delayed(Duration.zero);

      expect(levels.length, equals(3));
      expect(levels[0], equals(0.0));
      expect(levels[1], closeTo(0.80, 0.01));
      expect(levels[2], equals(1.0));
    });

    test('VoiceWaveMeterState exponential envelope rises on speech and decays smoothly on silence', () {
      final VoiceWaveMeterState meter = VoiceWaveMeterState();
      meter.pushLevel(0.8);
      for (int i = 0; i < 15; i += 1) {
        meter.step(0.016, phase: VoiceVisualPhase.speaking);
      }
      final double peakEnv = meter.envelope;
      expect(peakEnv, greaterThan(0.75));
      expect(meter.bars[2], greaterThan(0.45));

      meter.pushLevel(0.0);
      for (int i = 0; i < 30; i += 1) {
        meter.step(0.016, phase: VoiceVisualPhase.listening);
      }
      expect(meter.envelope, lessThan(peakEnv * 0.25));
    });

    testWidgets('VoiceRecordButton stays fixed 34pt circle across idle -> listening -> speaking -> transcribing with 0 horizontal jump', (WidgetTester tester) async {
      final Completer<Map<String, Object?>> asrCompleter =
          Completer<Map<String, Object?>>();
      final _ControlledUpdateRpc rpc = _ControlledUpdateRpc()
        ..handler = (String method, Map<String, Object?> params) async {
          if (method == 'voice.asr.transcribe') {
            return asrCompleter.future;
          }
          return <String, Object?>{'ok': true};
        };
      final _FlushingFakeBridge bridge = _FlushingFakeBridge();
      addTearDown(bridge.close);

      final VoiceAsrNotifier asr = VoiceAsrNotifier(
        const VoiceAsrState(
          config: VoiceAsrConfig(enabled: true, mode: 'local', language: 'zh'),
          loaded: true,
        ),
        rpc: rpc,
      );
      final List<String> inserted = <String>[];

      await tester.pumpWidget(
        ProviderScope(
          overrides: <Override>[
            primaryConnectorProvider.overrideWithValue(rpc),
            voiceAsrProvider.overrideWith((Ref ref) => asr),
            audioRecordChannelProvider.overrideWithValue(bridge),
          ],
          child: MaterialApp(
            home: Scaffold(
              body: Center(
                child: VoiceRecordButton(
                  compactMobile: true,
                  onInsertTranscript: inserted.add,
                ),
              ),
            ),
          ),
        ),
      );

      final Finder btn = find.byKey(const Key('composer_voice_record_btn'));
      final Size idleSize = tester.getSize(btn);
      expect(idleSize, equals(const Size(34.0, 34.0)));

      // Start recording -> listening phase, 5-bar waveform rendered, exact same 34x34 footprint!
      await tester.tap(btn);
      await tester.pump();
      await tester.pump(const Duration(milliseconds: 32));
      expect(tester.getSize(btn), equals(const Size(34.0, 34.0)));
      expect(find.byKey(const Key('composer_voice_recording_pill')), findsOneWidget);
      expect(find.byKey(const Key('composer_voice_wave')), findsOneWidget);
      expect(find.byKey(const Key('composer_voice_listening_ring')), findsOneWidget);

      // Emit speech level (>= 0.12 calibrated -> rms 0.04 => 0.222) -> transitions to speaking ring!
      bridge.emitPcm(6400, rms: 0.06, durationMs: 200);
      await tester.pump();
      await tester.pump(const Duration(milliseconds: 32));
      expect(find.byKey(const Key('composer_voice_speaking_ring')), findsOneWidget);

      // Quiet audio (< 0.08 calibrated -> rms 0.002 => Yiwei level 0 => 0.00) decays back to listening after 350ms!
      bridge.emitPcm(1600, rms: 0.002, durationMs: 50);
      await tester.pump(const Duration(milliseconds: 200));
      expect(find.byKey(const Key('composer_voice_speaking_ring')), findsOneWidget);
      await tester.pump(const Duration(milliseconds: 200));
      expect(find.byKey(const Key('composer_voice_listening_ring')), findsOneWidget);

      // Stop recording while ASR RPC is still pending -> shows transcribing arc ring, still 34x34!
      await tester.tap(btn);
      await tester.pump();
      await tester.pump(const Duration(milliseconds: 32));
      expect(tester.getSize(btn), equals(const Size(34.0, 34.0)));
      expect(find.byKey(const Key('composer_voice_transcribing')), findsOneWidget);

      // Complete ASR -> inserts text and returns cleanly to idle with zero active tickers.
      asrCompleter.complete(<String, Object?>{
        'ok': true,
        'text': '波纹测试成功',
        'latency_ms': 25,
      });
      await tester.pumpAndSettle();
      expect(find.byKey(const Key('composer_voice_transcribing')), findsNothing);
      expect(inserted, equals(<String>['波纹测试成功']));
    });
  });

  group('BF-637 Part B: Cold-Blind QA R1219-180744-desktop-win-01 polish items', () {
    test('formatComposerPermLabel localizes all permission titles matching Desktop', () {
      expect(formatComposerPermLabel('Default', 'default'), equals('默认'));
      expect(formatComposerPermLabel('Accept Edits', 'acceptEdits'), equals('自动编辑'));
      expect(formatComposerPermLabel('Plan', 'plan'), equals('仅规划'));
      expect(formatComposerPermLabel('Auto', 'auto'), equals('自动'));
      expect(formatComposerPermLabel('Turbo', 'turbo', skipPerms: true), equals('全自动 (Turbo)'));
      expect(formatComposerPermLabel('Full Auto', 'fullAuto', skipPerms: true), equals('全自动'));
      expect(formatComposerPermLabel('Suggest', 'default'), equals('审批确认'));
      expect(formatComposerPermLabel('Build', 'build'), equals('默认'));
    });

    testWidgets('ComposerPermPopover renders localized Chinese option titles 1:1 with trigger pill', (WidgetTester tester) async {
      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(),
      );
      addTearDown(container.dispose);

      container.read(workspaceProvider.notifier).applyBotUpdatedPush(
        <String, Object?>{
          'event': 'bot_updated',
          'bot_id': 101,
          'vendor': 'agy',
          'model': 'gemini-2.5-pro',
          'perm_mode': 'default',
        },
      );
      final BotItem bot = container.read(workspaceProvider).botById(101)!;

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            theme: buildBotFlowTheme(Brightness.light),
            home: Scaffold(body: ComposerPermPopover(bot: bot)),
          ),
        ),
      );
      await tester.pumpAndSettle();

      expect(find.text('自动编辑'), findsOneWidget);
      expect(find.text('仅规划'), findsOneWidget);
      expect(find.text('自动'), findsOneWidget);
      expect(find.text('全自动 (Turbo)'), findsOneWidget);
      expect(find.text('Accept Edits'), findsNothing);
      expect(find.text('Plan'), findsNothing);
      expect(find.text('Turbo'), findsNothing);
    });

    testWidgets('ComposerModelPopover reverts optimistic selection on failed updateBot, guards out-of-order RPCs, and normalizes antigravity diag key', (WidgetTester tester) async {
      final List<Completer<Map<String, Object?>>> pendingUpdates =
          <Completer<Map<String, Object?>>>[];
      final _ControlledUpdateRpc rpc = _ControlledUpdateRpc()
        ..handler = (String method, Map<String, Object?> params) {
          if (method == 'chat.bot.update') {
            final Completer<Map<String, Object?>> c =
                Completer<Map<String, Object?>>();
            pendingUpdates.add(c);
            return c.future;
          }
          return Future<Map<String, Object?>>.value(<String, Object?>{'ok': true});
        };

      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(rpcClient: rpc),
      );
      addTearDown(container.dispose);

      container.read(catalogModelsProvider.notifier).applyCatalogListResponse(
        <String, Object?>{
          'ok': true,
          'vendors': <Map<String, Object?>>[
            <String, Object?>{
              'id': 'agy',
              'label': 'Antigravity (AGY)',
              'models_live': true,
              'default_model': 'gemini-4-neon-high',
              'thought_levels': <String>['low', 'high'],
            },
            <String, Object?>{
              'id': 'codex',
              'label': 'OpenAI Codex',
              'models_live': true,
              'default_model': 'gpt-5-codex',
              'thought_levels': <String>['medium', 'high'],
            },
          ],
          'models': <Map<String, Object?>>[
            <String, Object?>{
              'vendor': 'agy',
              'id': 'gemini-4-neon-high',
              'display_name': 'Gemini Neon (High)',
            },
            <String, Object?>{
              'vendor': 'agy',
              'id': 'gemini-4-carbon-high',
              'display_name': 'Gemini Carbon (High)',
            },
            <String, Object?>{
              'vendor': 'codex',
              'id': 'gpt-5-codex',
              'display_name': 'GPT-5 Codex',
            },
          ],
        },
      );
      // Use unnormalized alias key 'antigravity' with ready: true & 'CODEX' with ready: false!
      container.read(harnessDiagProvider.notifier).state =
          const <String, VendorHarnessDiag>{
        'antigravity': VendorHarnessDiag(
          vendor: 'antigravity',
          installed: true,
          ready: true,
          unauthenticated: false,
          status: 'ready',
        ),
        'CODEX': VendorHarnessDiag(
          vendor: 'codex',
          installed: true,
          ready: false,
          unauthenticated: true,
          status: 'unauthenticated',
        ),
      };
      container.read(workspaceProvider.notifier).applyBotUpdatedPush(
        <String, Object?>{
          'event': 'bot_updated',
          'bot_id': 101,
          'vendor': 'agy',
          'model': 'gemini-4-neon-high',
          'effort': 'high',
        },
      );
      final BotItem bot = container.read(workspaceProvider).botById(101)!;

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            theme: buildBotFlowTheme(Brightness.light),
            home: Scaffold(body: ComposerModelPopover(bot: bot)),
          ),
        ),
      );
      await tester.pumpAndSettle();

      // Normalized diag key hides unready 'CODEX' while keeping 'antigravity' == 'agy'.
      expect(find.byKey(const Key('model_vendor_group_agy')), findsOneWidget);
      expect(find.byKey(const Key('model_vendor_group_codex')), findsNothing);

      // Tap Carbon (RPC #1), then quickly tap Neon (RPC #2).
      await tester.tap(find.byKey(const Key('model_opt_gemini-4-carbon')));
      await tester.pump();
      await tester.tap(find.byKey(const Key('model_opt_gemini-4-neon')));
      await tester.pump();
      expect(pendingUpdates.length, equals(2));

      // Out-of-order: RPC #2 succeeds first, then stale RPC #1 fails -> MUST NOT revert or toast!
      pendingUpdates[1].complete(<String, Object?>{'ok': true});
      await tester.pumpAndSettle();
      pendingUpdates[0].complete(<String, Object?>{'ok': false, 'error': 'stale'});
      await tester.pumpAndSettle();
      expect(find.text('更新模型与思考档位失败，已保持原配置'), findsNothing);

      // Now tap Carbon (RPC #3) and let it fail -> MUST revert highlight back to Neon & show snackbar!
      await tester.tap(find.byKey(const Key('model_opt_gemini-4-carbon')));
      await tester.pump();
      expect(
        find.descendant(
          of: find.byKey(const Key('model_opt_gemini-4-carbon')),
          matching: find.byType(BfLinearIcon),
        ),
        findsOneWidget,
      );
      pendingUpdates[2].complete(<String, Object?>{'ok': false, 'error': 'denied'});
      await tester.pumpAndSettle();
      expect(find.text('更新模型与思考档位失败，已保持原配置'), findsOneWidget);
      expect(
        find.descendant(
          of: find.byKey(const Key('model_opt_gemini-4-neon')),
          matching: find.byType(BfLinearIcon),
        ),
        findsOneWidget,
      );
      expect(
        find.descendant(
          of: find.byKey(const Key('model_opt_gemini-4-carbon')),
          matching: find.byType(BfLinearIcon),
        ),
        findsNothing,
      );
    });

    testWidgets('ModelTierSelectorSection sanitizes CLI flag descriptions and ChatHeaderBar uses live catalog vendor shortLabel', (WidgetTester tester) async {
      const VendorSpec customVendor = VendorSpec(
        id: 'custom_ai',
        enumId: 99,
        label: 'Custom Live AI',
        shortLabel: 'LiveShort',
        exeName: 'custom',
        capExtraDirs: false,
        capAudio: false,
        capResume: false,
        supportsFast: false,
        serviceTiers: const <String>[],
        usageIsCumulative: false,
        inputIncludesCache: false,
        defaultModel: 'custom-v1',
        reasoningTiers: const <String>['medium'],
        defaultTier: 'medium',
        defaultPermMode: 'default',
        permModes: const <VendorPermMode>[
          VendorPermMode(
            id: 'turbo',
            name: 'Turbo',
            description: '启用 --dangerously-skip-permissions 跳过审批',
            skipPerms: true,
          ),
        ],
        models: const <VendorModelSpec>[
          VendorModelSpec(
            id: 'custom-v1',
            displayName: 'Custom V1',
            contextWindow: 128000,
            maxOutputTokens: 8192,
            supportsVision: false,
            supportsReasoning: true,
            priceInputPerM: 0,
            priceOutputPerM: 0,
            priceCacheReadPerM: 0,
            priceCacheCreatePerM: 0,
          ),
        ],
      );

      final ProviderContainer container = ProviderContainer(
        overrides: buildTestFixtureOverrides(
          extra: <Override>[
            liveCatalogVendorsProvider.overrideWithValue(<VendorSpec>[customVendor]),
          ],
        ),
      );
      addTearDown(container.dispose);

      const BotItem liveBot = BotItem(
        id: 501,
        projId: 1,
        name: '自定义Bot',
        roleTitle: '研发',
        vendorId: 'custom_ai',
        modelId: 'custom-v1',
        reasoningTier: 'medium',
        permMode: 'turbo',
        execDeviceId: 'dev-1',
        bindEpoch: 1,
        accentColorValue: 0xFF3B82F6,
        groupId: 1,
      );

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            theme: buildBotFlowTheme(Brightness.light),
            home: Scaffold(
              body: Column(
                children: <Widget>[
                  const ChatHeaderBar(bot: liveBot, convId: 201),
                  Expanded(
                    child: SingleChildScrollView(
                      child: ModelTierSelectorSection(
                        vendorId: 'custom_ai',
                        modelId: 'custom-v1',
                        reasoningTier: 'medium',
                        serviceTier: 'default',
                        permMode: 'turbo',
                        vendorGroups: <VendorSpec>[customVendor],
                        onModelChanged: (_) {},
                        onReasoningTierChanged: (_) {},
                        onServiceTierChanged: (_) {},
                        onPermModeChanged: (_) {},
                      ),
                    ),
                  ),
                ],
              ),
            ),
          ),
        ),
      );
      await tester.pumpAndSettle();

      // ChatHeaderBar uses live catalog vendor shortLabel ('LiveShort'), never stale fallback!
      expect(find.textContaining('LiveShort · Custom V1'), findsOneWidget);
      // ModelTierSelectorSection sanitizes raw '--dangerously-skip-permissions' text!
      expect(find.textContaining('--dangerously-skip-permissions'), findsNothing);
      expect(find.textContaining('全自动执行文件修改与命令'), findsOneWidget);
      expect(find.text('全自动 (Turbo)'), findsOneWidget);
    });
  });
}

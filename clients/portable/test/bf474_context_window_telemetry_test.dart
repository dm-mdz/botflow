import 'dart:typed_data';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/presence_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/theme/bf_ui_primitives.dart';
import 'package:botflow_portable/shared/widgets/plush_avatar.dart';

class _TelemetryFakeTransport implements PrimaryTransport {
  _TelemetryFakeTransport({
    required this.connectionId,
    required this.endpoint,
    this.historyHandler,
    this.slashHandler,
  });

  @override
  final int connectionId;

  @override
  final PrimaryEndpoint endpoint;

  final Map<String, Object?> Function(Map<String, Object?> params)?
      historyHandler;
  final Map<String, Object?> Function(Map<String, Object?> params)?
      slashHandler;

  bool _closed = false;

  @override
  String get peerSpkiFingerprint => endpoint.spkiFingerprint;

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
    if (method == 'chat.msg.history' && historyHandler != null) {
      return historyHandler!(params);
    }
    if (method == 'chat.slash.exec' && slashHandler != null) {
      return slashHandler!(params);
    }
    return <String, Object?>{'ok': true, 'items': <Object?>[]};
  }

  @override
  Future<void> closeGracefully() async {
    _closed = true;
  }
}

Future<({
  PrimaryConnector connector,
  ChatNotifier chat,
  void Function() unbind,
})> _createWiredEnv({
  Map<String, Object?> Function(Map<String, Object?> params)? historyHandler,
  Map<String, Object?> Function(Map<String, Object?> params)? slashHandler,
}) async {
  const PrimaryEndpoint ep = PrimaryEndpoint(
    deviceId: 'dev-mac-primary',
    host: '192.0.2.10',
    spkiFingerprint: 'aa:bb:cc:dd',
  );
  final PrimaryConnector connector = PrimaryConnector(
    transportFactory: (PrimaryEndpoint target, int connId) async {
      return _TelemetryFakeTransport(
        connectionId: connId,
        endpoint: target,
        historyHandler: historyHandler,
        slashHandler: slashHandler,
      );
    },
    ed25519Verifier: ({
      required Uint8List publicKey,
      required Uint8List message,
      required String signatureHex,
    }) =>
        true,
    trustedGroupPublicKey: Uint8List(32),
  );
  final bool connected = await connector.connect(ep, isTablet: false, epoch: 1);
  expect(connected, isTrue);

  final WorkspaceNotifier workspace = WorkspaceNotifier(
    const WorkspaceState.empty(),
    rpc: connector,
  );
  final ChatNotifier chat = ChatNotifier(
    const ChatState.empty(),
    rpc: connector,
  );
  final PresenceNotifier presence =
      PresenceNotifier(const PresenceState.empty());

  final void Function() unbind = bindPrimaryConnectorPushBridge(
    connector: connector,
    chatNotifier: chat,
    workspaceNotifier: workspace,
    presenceNotifier: presence,
  );
  return (connector: connector, chat: chat, unbind: unbind);
}

void main() {
  group('BF-474: Mobile TOPIC_TURN_METRIC, non-zero-clobber, history hydration & compaction', () {
    test(
      'R9 + R1: push bridge consumes TOPIC_TURN_METRIC and heartbeats never clobber usedTokens',
      () async {
        final env = await _createWiredEnv();
        addTearDown(() async {
          env.unbind();
          await env.connector.dispose();
        });

        // 1. Authoritative usage push arrives on TOPIC_TURN_METRIC (topic=6).
        await env.connector.dispatchPushEnvelope(
          topic: BfTopics.topicTurnMetric,
          seq: 1,
          payload: const <String, Object?>{
            'conv_id': 10,
            'turn_id': 51,
            'used_tokens': 50000,
            'context_window': 200000,
            'context_known': true,
            'context_source': 'authoritative',
            'output_tps': 42.5,
            'ttft_ms': 380,
            'elapsed_ms': 2400,
            'cache_hit_rate': 0.82,
          },
        );

        final ContextUsage afterTurn1 = env.chat.state.usageFor(10);
        expect(afterTurn1.usedTokens, equals(50000));
        expect(afterTurn1.windowSize, equals(200000));
        expect(afterTurn1.tokensPerSec, closeTo(42.5, 0.001));
        expect(afterTurn1.ttftMs, equals(380));
        expect(afterTurn1.lastTurnDurationMs, equals(2400));
        expect(afterTurn1.cacheHitRatio, closeTo(0.82, 0.001));
        expect(afterTurn1.contextSource, equals('authoritative'));
        expect(afterTurn1.contextKnown, isTrue);

        // 2. Next turn stream heartbeat carries used_tokens: 0 without context_known: true -> MUST NOT clobber.
        await env.connector.dispatchPushEnvelope(
          topic: BfTopics.topicTurnMetric,
          seq: 2,
          payload: const <String, Object?>{
            'conv_id': 10,
            'turn_id': 52,
            'used_tokens': 0,
            'context_window': 0,
            'context_known': false,
            'output_tps': 64.0,
            'ttft_ms': 290,
            'elapsed_ms': 1100,
          },
        );

        final ContextUsage afterHeartbeat = env.chat.state.usageFor(10);
        expect(afterHeartbeat.usedTokens, equals(50000));
        expect(afterHeartbeat.windowSize, equals(200000));
        expect(afterHeartbeat.contextSource, equals('authoritative'));
        expect(afterHeartbeat.contextKnown, isTrue);
        expect(afterHeartbeat.tokensPerSec, closeTo(64.0, 0.001));
        expect(afterHeartbeat.ttftMs, equals(290));
        expect(afterHeartbeat.lastTurnDurationMs, equals(1100));

        // 3. Explicit compacted zero metric (context_known: true) resets usedTokens cleanly.
        await env.connector.dispatchPushEnvelope(
          topic: BfTopics.topicTurnMetric,
          seq: 3,
          payload: const <String, Object?>{
            'conv_id': 10,
            'used_tokens': 0,
            'context_known': true,
            'context_source': 'compacted',
          },
        );

        final ContextUsage afterReset = env.chat.state.usageFor(10);
        expect(afterReset.usedTokens, equals(0));
        expect(afterReset.windowSize, equals(200000));
        expect(afterReset.contextSource, equals('compacted'));
        expect(afterReset.contextKnown, isTrue);
      },
    );

    test(
      'R2: loadHistory hydrates telemetry on cold start, skips active streams & older turns',
      () async {
        Map<String, Object?> historyResponse = <String, Object?>{
          'ok': true,
          'has_more': false,
          'items': <Object?>[
            <String, Object?>{
              'id': 1,
              'conv_id': 20,
              'conv_seq': 1,
              'sender_type': 'assistant',
              'body_text': 'hi',
              'status': 'done',
            },
          ],
          'telemetry': <String, Object?>{
            'turn_id': 51,
            'bot_id': 2,
            'used_tokens': 19014,
            'context_window': 1048576,
            'context_source': 'authoritative',
            'context_known': true,
            'ttft_ms': 3749,
            'output_tps': 132.2,
            'cache_hit_rate': 0.8856,
            'elapsed_ms': 4044,
          },
        };
        final env = await _createWiredEnv(
          historyHandler: (_) => historyResponse,
        );
        addTearDown(() async {
          env.unbind();
          await env.connector.dispose();
        });

        await env.chat.loadHistory(convId: 20);
        final ContextUsage hydrated = env.chat.state.usageFor(20);
        expect(hydrated.usedTokens, equals(19014));
        expect(hydrated.windowSize, equals(1048576));
        expect(hydrated.contextSource, equals('authoritative'));
        expect(hydrated.contextKnown, isTrue);
        expect(hydrated.ttftMs, equals(3749));
        expect(hydrated.tokensPerSec, closeTo(132.2, 0.001));
        expect(hydrated.cacheHitRatio, closeTo(0.8856, 0.0001));
        expect(hydrated.lastTurnDurationMs, equals(4044));

        // Pagination (beforeSeq > 0) must not overwrite current telemetry.
        historyResponse = <String, Object?>{
          'ok': true,
          'has_more': false,
          'items': <Object?>[],
          'telemetry': <String, Object?>{
            'turn_id': 99,
            'used_tokens': 999999,
            'context_window': 1048576,
            'context_known': true,
          },
        };
        await env.chat.loadHistory(convId: 20, beforeSeq: 1);
        expect(env.chat.state.usageFor(20).usedTokens, equals(19014));

        // Active live stream must not be overwritten by loadHistory telemetry.
        env.chat.applyTurnStreamPush(
          const <String, Object?>{
            'conv_id': 20,
            'bot_id': 2,
            'turn_id': 55,
            'kind': 'delta',
            'delta': 'streaming...',
          },
          nowMs: 1000,
        );
        await env.chat.loadHistory(convId: 20);
        expect(env.chat.state.usageFor(20).usedTokens, equals(19014));

        // Legacy history without used_tokens (context_known: false) keeps context unknown.
        historyResponse = <String, Object?>{
          'ok': true,
          'has_more': false,
          'items': <Object?>[],
          'telemetry': <String, Object?>{
            'turn_id': 12,
            'used_tokens': 0,
            'context_window': 1048576,
            'context_known': false,
            'ttft_ms': 900,
            'output_tps': 55.0,
            'cache_hit_rate': 0.5,
            'elapsed_ms': 3200,
          },
        };
        await env.chat.loadHistory(convId: 21);
        final ContextUsage legacy = env.chat.state.usageFor(21);
        expect(legacy.usedTokens, equals(0));
        expect(legacy.windowSize, equals(1048576));
        expect(legacy.hasKnownContext, isFalse);
        expect(legacy.ttftMs, equals(900));
        expect(legacy.tokensPerSec, closeTo(55.0, 0.001));
      },
    );

    test(
      'R4: compaction done stream push & /compact /clear session_reset update/zero usage',
      () async {
        Map<String, Object?> slashResponse = <String, Object?>{
          'ok': true,
          'session_reset': true,
          'mode': 'handoff_fallback',
          'message': '已压缩并开启新上下文',
        };
        final env = await _createWiredEnv(
          slashHandler: (_) => slashResponse,
        );
        addTearDown(() async {
          env.unbind();
          await env.connector.dispose();
        });

        env.chat.applyTurnMetricPush(const <String, Object?>{
          'conv_id': 30,
          'turn_id': 8,
          'used_tokens': 160000,
          'context_window': 200000,
          'context_known': true,
          'context_source': 'authoritative',
        });
        expect(env.chat.state.usageFor(30).usedTokens, equals(160000));

        // Running compaction does not prematurely zero usage.
        await env.connector.dispatchPushEnvelope(
          topic: BfTopics.topicTurnStream,
          seq: 1,
          payload: const <String, Object?>{
            'conv_id': 30,
            'kind': 'compaction',
            'state': 'running',
            'before_tokens': 160000,
            'after_tokens': 0,
          },
        );
        expect(env.chat.state.usageFor(30).usedTokens, equals(160000));

        // Native compaction done with after_tokens updates usedTokens & marks compacted.
        await env.connector.dispatchPushEnvelope(
          topic: BfTopics.topicTurnStream,
          seq: 2,
          payload: const <String, Object?>{
            'conv_id': 30,
            'kind': 'compaction',
            'state': 'done',
            'before_tokens': 160000,
            'after_tokens': 12500,
          },
        );
        final ContextUsage afterNativeCompact = env.chat.state.usageFor(30);
        expect(afterNativeCompact.usedTokens, equals(12500));
        expect(afterNativeCompact.windowSize, equals(200000));
        expect(afterNativeCompact.contextSource, equals('compacted'));
        expect(afterNativeCompact.contextKnown, isTrue);

        // /compact returning session_reset: true zeros usage as double insurance.
        final String? msg = await env.chat.executeSlashCommand(
          projId: 1,
          convId: 30,
          botId: 2,
          rawCommand: '/compact',
        );
        expect(msg, isNotNull);
        final ContextUsage afterSlashCompact = env.chat.state.usageFor(30);
        expect(afterSlashCompact.usedTokens, equals(0));
        expect(afterSlashCompact.windowSize, equals(200000));
        expect(afterSlashCompact.contextSource, equals('compacted'));
        expect(afterSlashCompact.contextKnown, isTrue);

        // Terminal done stream event carrying inline telemetry updates usage too.
        await env.connector.dispatchPushEnvelope(
          topic: BfTopics.topicTurnStream,
          seq: 3,
          payload: const <String, Object?>{
            'conv_id': 30,
            'bot_id': 2,
            'turn_id': 9,
            'kind': 'done',
            'used_tokens': 24000,
            'context_window': 200000,
            'context_known': true,
            'context_source': 'authoritative',
          },
        );
        expect(env.chat.state.usageFor(30).usedTokens, equals(24000));

        // /clear returning session_reset: true zeros usage.
        slashResponse = <String, Object?>{
          'ok': true,
          'session_reset': true,
          'message': '已开启新会话',
        };
        await env.chat.executeSlashCommand(
          projId: 1,
          convId: 30,
          botId: 2,
          rawCommand: '/clear',
        );
        expect(env.chat.state.usageFor(30).usedTokens, equals(0));
        expect(env.chat.state.usageFor(30).contextSource, equals('compacted'));
      },
    );

    test(
      'R8: split-style cacheHitRatio fallback never saturates to 100%',
      () {
        final ChatNotifier chat = ChatNotifier(const ChatState.empty());
        chat.applyTurnMetricPush(const <String, Object?>{
          'conv_id': 40,
          'used_tokens': 19014,
          'context_window': 1048576,
          'context_known': true,
          'context_source': 'estimated',
          'input_tokens': 2175,
          'cached_input_tokens': 16839,
        });
        final ContextUsage u = chat.state.usageFor(40);
        // Independent spec truth from Turn 51 (context_window_design.md): 0.8856.
        expect(u.cacheHitRatio, closeTo(0.8856, 0.0001));
        expect(u.cacheHitRatio, lessThan(1.0));
        expect(u.contextSource, equals('estimated'));
      },
    );

    testWidgets(
      'R9 + R8 widget: TOPIC_TURN_METRIC updates ContextRingIndicator & ContextUsagePopover live, handles unknown/<1%/compacted',
      (WidgetTester tester) async {
        final env = await _createWiredEnv();
        addTearDown(() async {
          env.unbind();
          await env.connector.dispose();
        });

        final ProviderContainer container = ProviderContainer(
          overrides: <Override>[
            chatProvider.overrideWith((Ref ref) => env.chat),
          ],
        );
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: Scaffold(
                body: Center(
                  child: Consumer(
                    builder: (BuildContext context, WidgetRef ref, Widget? _) {
                      final ContextUsage u =
                          ref.watch(chatProvider).usageFor(50);
                      return ContextRingIndicator(
                        ratio: u.ratio,
                        usage: u,
                        onCompact: () {},
                      );
                    },
                  ),
                ),
              ),
            ),
          ),
        );

        // Pure circular ring renders with zero adjacent '—' text (matches Desktop ComposerBar);
        // unknown state is exposed via Tooltip and popover.
        expect(find.text('—'), findsNothing);
        expect(
          tester
              .widget<Tooltip>(
                find.descendant(
                  of: find.byType(ContextRingIndicator),
                  matching: find.byType(Tooltip),
                ),
              )
              .message,
          contains('上下文占用 —'),
        );

        // Push low non-zero usage (1.5k / 1.0M = 0.14%) -> Tooltip & popover report `<1%`.
        await env.connector.dispatchPushEnvelope(
          topic: BfTopics.topicTurnMetric,
          seq: 1,
          payload: const <String, Object?>{
            'conv_id': 50,
            'turn_id': 1,
            'used_tokens': 1500,
            'context_window': 1048576,
            'context_known': true,
            'context_source': 'estimated',
            'output_tps': 88.4,
            'ttft_ms': 410,
            'elapsed_ms': 3200,
            'cache_hit_rate': 0.89,
          },
        );
        await tester.pump();
        expect(find.text('<1%'), findsNothing);
        expect(
          tester
              .widget<Tooltip>(
                find.descendant(
                  of: find.byType(ContextRingIndicator),
                  matching: find.byType(Tooltip),
                ),
              )
              .message,
          contains('上下文占用 <1%（估算'),
        );

        // Open popover and verify real telemetry + estimated label.
        await tester.tap(find.byType(ContextRingIndicator));
        await tester.pumpAndSettle();
        expect(find.text('上下文 <1%（估算）'), findsOneWidget);
        expect(find.text('1.5k / 1.0M'), findsOneWidget);
        expect(find.text('88.4 tok/s'), findsOneWidget);
        expect(find.text('410 ms'), findsOneWidget);
        expect(find.text('3.2s'), findsOneWidget);
        expect(find.text('89%'), findsOneWidget);

        // Close popover.
        await tester.tapAt(const Offset(5, 5));
        await tester.pumpAndSettle();

        // Push compaction done -> Tooltip & popover display explicit `0%` & `0 / 1.0M`.
        await env.connector.dispatchPushEnvelope(
          topic: BfTopics.topicTurnStream,
          seq: 1,
          payload: const <String, Object?>{
            'conv_id': 50,
            'kind': 'compaction',
            'phase': 'done',
          },
        );
        await tester.pump();
        expect(find.text('0%'), findsNothing);
        expect(
          tester
              .widget<Tooltip>(
                find.descendant(
                  of: find.byType(ContextRingIndicator),
                  matching: find.byType(Tooltip),
                ),
              )
              .message,
          contains('上下文占用 0%'),
        );
        await tester.tap(find.byType(ContextRingIndicator));
        await tester.pumpAndSettle();
        expect(find.text('上下文 0%'), findsOneWidget);
        expect(find.text('0 / 1.0M'), findsOneWidget);
      },
    );
  });
}

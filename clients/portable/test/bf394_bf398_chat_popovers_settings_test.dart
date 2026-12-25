import 'dart:async';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/phone/phone_shell.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/account_state.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/theme/bf_ui_primitives.dart';
import 'package:botflow_portable/shared/widgets/asr_settings_card.dart';
import 'package:botflow_portable/shared/widgets/chat_stream_and_process.dart';
import 'package:botflow_portable/shared/widgets/command_board_cards.dart';
import 'package:botflow_portable/shared/widgets/context_usage_popover.dart';
import 'package:botflow_portable/shared/widgets/phone_chat_message_row.dart';
import 'package:botflow_portable/shared/widgets/plush_avatar.dart';
import 'package:botflow_portable/shared/widgets/quota_usage_popover.dart';

import 'support/test_fixtures.dart';

class _DelayedSendRpc implements PortableRpcClient {
  final Completer<Map<String, Object?>> sendGate =
      Completer<Map<String, Object?>>();

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
    Duration timeout = const Duration(seconds: 5),
  }) async {
    if (method == 'chat.msg.send') {
      return sendGate.future;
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

void main() {
  group('BF-394: Unified frameless chat & optimistic real-time phases', () {
    testWidgets(
      'PhoneChatMessageRow renders floating 20px user bubble (light #FFF / dark #232730), frameless AI reply, 24dp avatar, and linear action bar',
      (WidgetTester tester) async {
        const BotItem bot = BotItem(
          id: 101,
          projId: 1,
          groupId: 1,
          name: '架构师 Bot',
          roleTitle: '架构',
          vendorId: 'claude',
          modelId: 'claude-sonnet-4-5',
          execDeviceId: 'mac-mini',
          bindEpoch: 1,
          permMode: 'ask',
          accentColorValue: 0xFF5B8AF5,
        );
        const AccountState acct = AccountState(
          accountName: 'mdz',
          avatarJson: '',
          enrolled: true,
          primaryHost: '127.0.0.1',
          primaryPort: 41689,
          lanPeers: <LanDiscoveredPeer>[],
          quotaBuckets: <QuotaBucketItem>[],
        );
        const ChatMessage userMsg = ChatMessage(
          convId: 101,
          convSeq: 1,
          clientMsgId: 'u_394',
          senderName: '我',
          isUser: true,
          content: '检查一下流式阶段反馈',
          createdAtMs: 1733660000000,
        );
        const ChatMessage botMsg = ChatMessage(
          convId: 101,
          convSeq: 2,
          clientMsgId: 'b_394',
          senderName: '架构师 Bot',
          isUser: false,
          content: '已完成桌面无框对齐。',
          createdAtMs: 1733660004000,
        );

        bool copied = false;
        bool quoted = false;
        bool retried = false;

        Future<void> pumpWithBrightness(Brightness b) async {
          await tester.pumpWidget(
            MaterialApp(
              theme: buildBotFlowTheme(b),
              home: Scaffold(
                body: ListView(
                  children: <Widget>[
                    const PhoneChatMessageRow(
                      message: userMsg,
                      senderBot: null,
                      account: acct,
                    ),
                    PhoneChatMessageRow(
                      message: botMsg,
                      senderBot: bot,
                      account: acct,
                      onCopy: () => copied = true,
                      onQuote: () => quoted = true,
                      onRetry: () => retried = true,
                    ),
                  ],
                ),
              ),
            ),
          );
          await tester.pumpAndSettle();
        }

        // Light mode
        await pumpWithBrightness(Brightness.light);
        final Container lightUser =
            tester.widget<Container>(find.byKey(const Key('user_bubble_u_394')));
        final BoxDecoration lightDeco = lightUser.decoration! as BoxDecoration;
        expect(lightDeco.color, equals(const Color(0xFFFFFFFF)));
        expect(lightDeco.borderRadius, equals(BorderRadius.circular(20)));
        expect(lightDeco.boxShadow, isNotEmpty);
        // Frameless AI reply (Padding, no outer bordered box)
        expect(
          tester.widget(find.byKey(const Key('bot_reply_b_394'))),
          isA<Padding>(),
        );
        // BF-397 chat header avatar bumped to 24dp
        final PlushAvatar botHeaderAvatar = tester.widget<PlushAvatar>(
          find.descendant(
            of: find.byKey(const Key('bot_reply_b_394')),
            matching: find.byType(PlushAvatar),
          ),
        );
        expect(botHeaderAvatar.size, equals(24.0));

        // Slim linear action bar (复制 / 引用 / 重试)
        await tester.tap(find.byKey(const Key('ai_action_copy_b_394')));
        await tester.tap(find.byKey(const Key('ai_action_quote_b_394')));
        await tester.tap(find.byKey(const Key('ai_action_retry_b_394')));
        await tester.pump(const Duration(milliseconds: 1500));
        expect(copied, isTrue);
        expect(quoted, isTrue);
        expect(retried, isTrue);

        // Dark mode user bubble `#232730`
        await pumpWithBrightness(Brightness.dark);
        final Container darkUser =
            tester.widget<Container>(find.byKey(const Key('user_bubble_u_394')));
        final BoxDecoration darkDeco = darkUser.decoration! as BoxDecoration;
        expect(darkDeco.color, equals(const Color(0xFF232730)));
      },
    );

    testWidgets(
      'Optimistic submitDraft enters sending -> waking -> ready -> thinking single-line stream',
      (WidgetTester tester) async {
        final _DelayedSendRpc rpc = _DelayedSendRpc();
        final ChatNotifier notifier = ChatNotifier(
          const ChatState.empty(),
          rpc: rpc,
        );
        notifier.setDraft(101, '帮我跑回归测试');

        // Start send without resolving RPC yet -> immediate optimistic bubble + `sending` phase.
        final Future<String?> pendingSend = notifier.submitDraft(convId: 101);
        expect(notifier.state.messagesFor(101).length, equals(1));
        expect(notifier.state.streamFor(101)?.phase, equals('sending'));

        // Resolve RPC -> transitions cleanly to `waking` (`正在唤醒引擎…`).
        rpc.sendGate.complete(const <String, Object?>{
          'ok': true,
          'conv_seq': 1,
          'msg_id': 501,
          'turn_id': 88,
        });
        await pendingSend;
        expect(notifier.state.streamFor(101)?.phase, equals('waking'));

        final int t0 = DateTime.now().millisecondsSinceEpoch - 3000;
        await tester.pumpWidget(
          ProviderScope(
            overrides: buildTestFixtureOverrides(),
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: Scaffold(
                body: Column(
                  children: <Widget>[
                    LiveTurnStreamBubble(
                      botName: '架构师 Bot',
                      snapshot: TurnStreamSnapshot(
                        convId: 1,
                        botId: 101,
                        turnId: 88,
                        active: true,
                        phase: 'sending',
                        startedAtMs: t0,
                      ),
                    ),
                    LiveTurnStreamBubble(
                      botName: '架构师 Bot',
                      snapshot: TurnStreamSnapshot(
                        convId: 2,
                        botId: 101,
                        turnId: 88,
                        active: true,
                        phase: 'waking',
                        startedAtMs: t0,
                      ),
                    ),
                    LiveTurnStreamBubble(
                      botName: '架构师 Bot',
                      snapshot: TurnStreamSnapshot(
                        convId: 3,
                        botId: 101,
                        turnId: 88,
                        active: true,
                        phase: 'ready',
                        startedAtMs: t0,
                      ),
                    ),
                    LiveTurnStreamBubble(
                      botName: '架构师 Bot',
                      snapshot: TurnStreamSnapshot(
                        convId: 4,
                        botId: 101,
                        turnId: 88,
                        active: true,
                        phase: 'thinking',
                        startedAtMs: t0,
                        thinkingText: '正在检查协议字段',
                      ),
                    ),
                  ],
                ),
              ),
            ),
          ),
        );
        await tester.pump();
        expect(find.textContaining('发送至主电脑…'), findsOneWidget);
        expect(find.textContaining('正在唤醒引擎…'), findsOneWidget);
        expect(find.textContaining('引擎已连接，等待回复… · '), findsOneWidget);
        expect(find.textContaining('思考中 · '), findsOneWidget);
        expect(find.textContaining('正在处理…'), findsNothing);
        expect(find.byIcon(Icons.psychology_outlined), findsNothing);
      },
    );
  });

  group('BF-397: Proportional 3D Bot avatar scaling without layout changes', () {
    testWidgets(
      'Home team grid and Command Board BotActivityGrid render 52dp PlushAvatar with zero overflow',
      (WidgetTester tester) async {
        const List<BotItem> bots = <BotItem>[
          BotItem(
            id: 1,
            projId: 1,
            groupId: 1,
            name: '总控经理',
            roleTitle: '管理',
            vendorId: 'claude',
            modelId: 'claude-sonnet-4-5',
            execDeviceId: 'mac-mini',
            bindEpoch: 1,
            permMode: 'ask',
            accentColorValue: 0xFFF97316,
            isManager: true,
          ),
          BotItem(
            id: 2,
            projId: 1,
            groupId: 1,
            name: '架构师',
            roleTitle: '架构',
            vendorId: 'claude',
            modelId: 'claude-sonnet-4-5',
            execDeviceId: 'mac-mini',
            bindEpoch: 1,
            permMode: 'ask',
            accentColorValue: 0xFF5B8AF5,
          ),
          BotItem(
            id: 3,
            projId: 1,
            groupId: 1,
            name: '质检员',
            roleTitle: '质检',
            vendorId: 'codex',
            modelId: 'gpt-5',
            execDeviceId: 'mac-mini',
            bindEpoch: 1,
            permMode: 'ask',
            accentColorValue: 0xFF22C55E,
          ),
        ];

        await tester.pumpWidget(
          ProviderScope(
            overrides: buildTestFixtureOverrides(),
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: Scaffold(
                body: SizedBox(
                  width: 390,
                  child: ListView(
                    children: <Widget>[
                      BotActivityGrid(
                        bots: bots,
                        onTapBot: (_) {},
                      ),
                    ],
                  ),
                ),
              ),
            ),
          ),
        );
        await tester.pumpAndSettle();

        final Iterable<PlushAvatar> avatars =
            tester.widgetList<PlushAvatar>(find.byType(PlushAvatar));
        expect(avatars.length, equals(3));
        for (final PlushAvatar av in avatars) {
          expect(av.size, equals(52.0));
        }
      },
    );
  });

  group('BF-395 & BF-396 & BF-398: Compact popovers & two-column tablet settings', () {
    testWidgets(
      'BF-395 ContextUsagePopover is 228px anchored, 4-segment bar, zero AlertDialog / 关闭 button',
      (WidgetTester tester) async {
        bool compacted = false;
        await tester.pumpWidget(
          MaterialApp(
            theme: buildBotFlowTheme(Brightness.light),
            home: Scaffold(
              body: Align(
                alignment: Alignment.bottomRight,
                child: Padding(
                  padding: const EdgeInsets.all(24),
                  child: ContextRingIndicator(
                    ratio: 0.56,
                    usage: const ContextUsage(
                      usedTokens: 56000,
                      windowSize: 100000,
                      ttftMs: 320,
                      tokensPerSec: 44.5,
                      lastTurnDurationMs: 2800,
                      cacheHitRatio: 0.72,
                    ),
                    onCompact: () => compacted = true,
                  ),
                ),
              ),
            ),
          ),
        );

        await tester.tap(find.byType(ContextRingIndicator));
        await tester.pumpAndSettle();

        expect(find.byType(AlertDialog), findsNothing);
        expect(find.text('关闭'), findsNothing);
        final Size popSize =
            tester.getSize(find.byKey(const Key('context_telemetry_popover')));
        expect(popSize.width, equals(ContextUsagePopover.popoverWidth));
        final BfSegmentedProgressBar bar = tester.widget<BfSegmentedProgressBar>(
          find.byKey(const Key('context_telemetry_segmented_bar')),
        );
        expect(bar.segments, equals(4));
        expect(bar.height, equals(6.0));
        expect(bar.gap, equals(4.0));
        expect(find.text('上下文 56%'), findsOneWidget);
        expect(find.text('压缩上下文'), findsOneWidget);

        await tester.tap(find.byKey(const Key('context_popover_compact_btn')));
        await tester.pumpAndSettle();
        expect(compacted, isTrue);
      },
    );

    testWidgets(
      'BF-396 QuotaUsagePopover is 268px, hides zero-quota channels, uses 4-seg wide & 2-seg dual narrow bars',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(1180, 820);
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.reset);

        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(
            extra: <Override>[
              accountProvider.overrideWith((Ref ref) {
                return AccountNotifier(
                  const AccountState(
                    accountName: 'mdz',
                    avatarJson: '',
                    enrolled: true,
                    primaryHost: '127.0.0.1',
                    primaryPort: 41689,
                    lanPeers: <LanDiscoveredPeer>[],
                    quotaBuckets: <QuotaBucketItem>[
                      QuotaBucketItem(
                        vendorId: 'claude',
                        vendorLabel: 'Claude',
                        windowLabel: '5小时',
                        usedRatio: 0.25,
                        remainingLabel: '75%',
                        resetLabel: '2h 后重置',
                      ),
                      QuotaBucketItem(
                        vendorId: 'gpt',
                        vendorLabel: 'GPT',
                        windowLabel: '5小时',
                        usedRatio: 0.40,
                        remainingLabel: '60%',
                        resetLabel: '3h 后重置',
                      ),
                      QuotaBucketItem(
                        vendorId: 'gemini',
                        vendorLabel: 'Gemini',
                        windowLabel: '每日',
                        usedRatio: 0.20,
                        remainingLabel: '80%',
                        resetLabel: '明日重置',
                      ),
                      QuotaBucketItem(
                        vendorId: 'deepseek',
                        vendorLabel: 'DeepSeek',
                        windowLabel: '每日',
                        usedRatio: 0.0,
                        remainingLabel: '0',
                        resetLabel: '',
                      ),
                    ],
                  ),
                  rpc: ref.read(primaryConnectorProvider),
                );
              }),
            ],
          ),
        );
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: Scaffold(
                body: Builder(
                  builder: (BuildContext ctx) => Align(
                    alignment: Alignment.bottomLeft,
                    child: TextButton(
                      key: const Key('test_open_quota_btn'),
                      onPressed: () => QuotaUsagePopover.show(ctx),
                      child: const Text('打开配额'),
                    ),
                  ),
                ),
              ),
            ),
          ),
        );
        await tester.pumpAndSettle();

        await tester.tap(find.byKey(const Key('test_open_quota_btn')));
        await tester.pumpAndSettle();

        final Size popSize =
            tester.getSize(find.byKey(const Key('quota_usage_popover')));
        expect(popSize.width, equals(QuotaUsagePopover.popoverWidth));
        // Zero-quota DeepSeek hidden by default
        expect(find.text('DeepSeek'), findsNothing);
        // Claude + GPT paired narrow row with 2 segments each
        expect(find.byKey(const Key('quota_dual_row_claude_gpt')), findsOneWidget);
        final BfSegmentedProgressBar claudeBar =
            tester.widget<BfSegmentedProgressBar>(
          find.byKey(const Key('quota_bar_claude_5小时')),
        );
        expect(claudeBar.segments, equals(2));
        // Gemini wide bar with 4 segments
        final BfSegmentedProgressBar geminiBar =
            tester.widget<BfSegmentedProgressBar>(
          find.byKey(const Key('quota_bar_gemini_每日')),
        );
        expect(geminiBar.segments, equals(4));

        // Dismiss QuotaUsagePopover cleanly before mounting PhoneShell Tab 4.
        await tester.tapAt(const Offset(600, 100));
        await tester.pumpAndSettle();

        // Phone Option A + ARCH-PHONE-SETTINGS-SPLIT:
        // Tab 4 (设备) hosts cluster computers; top-right gear opens standalone Settings page.
        tester.view.physicalSize = const Size(414, 896);
        tester.view.devicePixelRatio = 1.0;
        container.read(phoneTabIndexProvider.notifier).state = 4;
        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              key: const ValueKey<String>('phone_me_tab_app'),
              theme: buildBotFlowTheme(Brightness.light),
              home: const PhoneShell(),
            ),
          ),
        );
        await tester.pumpAndSettle();

        expect(find.byKey(const Key('phone_me_devices_tab')), findsOneWidget);
        expect(find.byKey(const Key('me_theme_pill_control')), findsNothing);
        await tester.tap(find.byKey(const Key('topbar_drawer_btn')));
        await tester.pumpAndSettle();

        expect(find.byKey(const Key('left_drawer_panel')), findsOneWidget);
        expect(find.byKey(const Key('drawer_theme_pill_control')), findsOneWidget);
        final Finder asrTile = find.byKey(const Key('drawer_asr_tile'));
        expect(asrTile, findsOneWidget);
        await tester.tap(asrTile);
        await tester.pumpAndSettle();
        expect(find.byType(AsrSettingsCard), findsOneWidget);
      },
    );
  });
}

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/phone/phone_bots_row_widgets.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/presence_state.dart';
import 'package:botflow_portable/shared/state/todos_tasks_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/theme/ui_text_sanitizer.dart';
import 'support/test_fixtures.dart';

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  group('BF-704: Bot list status parity, narrow-screen reflow & Emoji sanitization', () {
    test('historical REVIEW/SUBMITTED/BLOCKED tasks never force idle Bot to waiting; real WAITING_USER & todos still show 待确认', () {
      const BotItem bot = BotItem(
        id: 201,
        projId: 1,
        groupId: 10,
        name: '独立测试负责人',
        roleTitle: '测试架构',
        vendorId: 'claude',
        modelId: 'claude-sonnet-4-5',
        permMode: 'default',
        execDeviceId: 'dev-mac',
        bindEpoch: 1,
      );
      final TodosTasksState withBlockedTasks = TodosTasksState(
        todos: const <ApprovalTodoItem>[],
        tasks: <PortableTaskItem>[
          PortableTaskItem(
            id: 1,
            projId: 1,
            botId: 201,
            assigneeBot: bot.name,
            title: '历史审核单',
            status: parsePortableTaskStatus('REVIEW'),
          ),
          PortableTaskItem(
            id: 2,
            projId: 1,
            botId: 201,
            assigneeBot: bot.name,
            title: '历史阻塞单',
            status: parsePortableTaskStatus('BLOCKED'),
          ),
        ],
        schedules: const <PortableScheduleItem>[],
        vaultItems: const <VaultMetadataItem>[],
        usageBuckets: const <UsageBucketSummary>[],
      );

      final BotStatusDisplay idleRes = resolveBotStatusDisplay(
        bot: bot,
        presence: const PresenceState.empty(),
        chat: const ChatState.empty(),
        todosTasks: withBlockedTasks,
      );
      expect(idleRes.status, equals(BotDisplayStatus.idle));
      expect(idleRes.title, isNot(equals('待确认')));

      // Real pending ApprovalTodoItem -> waiting.
      final TodosTasksState withRealTodo = withBlockedTasks.copyWith(
        todos: const <ApprovalTodoItem>[
          ApprovalTodoItem(
            todoId: 'td-704-1',
            projId: 1,
            convId: 301,
            botName: '独立测试负责人',
            kind: 'tool_exec',
            title: 'Approve command',
            detail: 'rm -rf tmp',
            createdAtLabel: '刚刚',
          ),
        ],
      );
      final BotStatusDisplay todoWaiting = resolveBotStatusDisplay(
        bot: bot,
        presence: const PresenceState.empty(),
        chat: const ChatState.empty(),
        todosTasks: withRealTodo,
      );
      expect(todoWaiting.status, equals(BotDisplayStatus.waiting));

      // Real backend WAITING_USER presence -> waiting.
      final PresenceNotifier pn = PresenceNotifier(const PresenceState.empty());
      pn.applyPushJson(const <String, Object?>{
        'bot_id': 201,
        'state_name': 'WAITING_USER',
        'wait_kind': 'approval',
        'presence_seq': 1,
      });
      final BotStatusDisplay presenceWaiting = resolveBotStatusDisplay(
        bot: bot,
        presence: pn.state,
        chat: const ChatState.empty(),
      );
      expect(presenceWaiting.status, equals(BotDisplayStatus.waiting));
      expect(presenceWaiting.title, equals('待审批'));

      // Error summary strips ⚠️ Emoji cleanly.
      final BotStatusDisplay errRes = resolveBotStatusFromParts(
        presenceCode: BotPresenceCode.error,
        errorSummary: '⚠️ Individual quota reached 🚀',
      );
      expect(errRes.status, equals(BotDisplayStatus.error));
      expect(errRes.title.contains('⚠️'), isFalse);
      expect(errRes.title.contains('🚀'), isFalse);
      expect(errRes.title, contains('Individual quota reached'));
    });

    test('sanitizeBotPreviewText strips ⚠️ and flags hasWarningPrefix', () {
      final res = sanitizeBotPreviewText('⚠️ Individual quota reached for Claude');
      expect(res.hasWarningPrefix, isTrue);
      expect(res.text, equals('Individual quota reached for Claude'));
      expect(res.text.contains('⚠️'), isFalse);

      final normal = sanitizeBotPreviewText('构建与回归测试已全部通过');
      expect(normal.hasWarningPrefix, isFalse);
      expect(normal.text, equals('构建与回归测试已全部通过'));
    });

    Future<void> pumpExpandableForemanAtWidth(
      WidgetTester tester,
      double width,
    ) async {
      tester.view.physicalSize = Size(width, 800);
      tester.view.devicePixelRatio = 1.0;
      addTearDown(tester.view.reset);

      const BotItem foreman = BotItem(
        id: 202,
        projId: 1,
        groupId: 10,
        name: '独立测试负责人',
        roleTitle: '测试架构',
        vendorId: 'claude',
        modelId: 'claude-sonnet-4-5',
        permMode: 'default',
        execDeviceId: 'dev-mac',
        bindEpoch: 1,
        orgRole: BotItem.orgRoleForeman,
      );
      final ChatMessage warnMsg = ChatMessage(
        convId: 302,
        convSeq: 1,
        msgId: 10,
        clientMsgId: 'srv_302_10',
        senderName: foreman.name,
        isUser: false,
        content: '⚠️ Individual quota reached on Claude',
        createdAtMs: DateTime.now().millisecondsSinceEpoch,
      );

      final PresenceNotifier pn = PresenceNotifier(const PresenceState.empty());
      pn.applyPushJson(const <String, Object?>{
        'bot_id': 202,
        'state_name': 'THINKING',
        'presence_seq': 1,
      });

      final ProviderContainer container = ProviderContainer(
        overrides: <Override>[
          ...buildTestFixtureOverrides(),
          presenceProvider.overrideWith((_) => pn),
        ],
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: MaterialApp(
            home: Scaffold(
              body: ListView(
                padding: const EdgeInsets.symmetric(horizontal: 16, vertical: 8),
                children: <Widget>[
                  PhoneBotDirectoryRow(
                    bot: foreman,
                    isForeman: true,
                    isBusy: true,
                    busySubCount: 3,
                    hasUnread: true,
                    hasCollapsibleChildren: true,
                    childrenExpanded: true,
                    onToggleChildren: () {},
                    msgs: <ChatMessage>[warnMsg],
                    onTap: () {},
                    onMore: (_) {},
                  ),
                ],
              ),
            ),
          ),
        ),
      );
      await tester.pump();
      await tester.pump(const Duration(milliseconds: 50));

      // Zero RenderFlex overflow.
      expect(tester.takeException(), isNull);

      // Both mandatory 44dp touch targets preserved.
      expect(
        tester.getSize(find.byKey(const Key('phone_tree_foreman_toggle_202'))),
        equals(const Size(44, 44)),
      );
      expect(
        tester.getSize(find.byKey(const Key('bot_more_202'))),
        equals(const Size(44, 44)),
      );

      // Dedicated Line 1 width for bot.name: >= 115dp @ 320dp, >= 140dp @ 360dp!
      final Finder nameFinder = find.text('独立测试负责人');
      expect(nameFinder, findsOneWidget);
      final double nameWidth = tester.getSize(nameFinder).width;
      expect(
        nameWidth,
        greaterThanOrEqualTo(width <= 320 ? 115.0 : 140.0),
      );

      // Metadata, indicators, and linear warning icon preserved; raw ⚠️ stripped!
      expect(find.byKey(const Key('bot_role_badge_202')), findsOneWidget);
      expect(find.byKey(const Key('bot_active_status_202')), findsOneWidget);
      expect(find.byKey(const Key('bot_indicators_202')), findsOneWidget);
      expect(find.byKey(const Key('foreman_busy_count_202')), findsOneWidget);
      expect(find.byKey(const Key('bot_unread_dot_202')), findsOneWidget);
      expect(find.byKey(const Key('bot_preview_warn_icon_202')), findsOneWidget);
      expect(find.textContaining('⚠️'), findsNothing);
      expect(find.textContaining('Individual quota reached'), findsOneWidget);
    }

    testWidgets('320dp expandable Foreman reflows cleanly with >=115dp name, 44dp targets & 0 overflow',
        (WidgetTester tester) async {
      await pumpExpandableForemanAtWidth(tester, 320);
    });

    testWidgets('360dp expandable Foreman reflows cleanly with >=140dp name, 44dp targets & 0 overflow',
        (WidgetTester tester) async {
      await pumpExpandableForemanAtWidth(tester, 360);
    });
  });
}

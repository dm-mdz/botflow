import 'dart:io';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/shared/state/account_state.dart';
import 'package:botflow_portable/shared/state/chat_models.dart';
import 'package:botflow_portable/shared/widgets/markdown_message_view.dart';
import 'package:botflow_portable/shared/widgets/phone_chat_message_row.dart';
import 'package:botflow_portable/shared/widgets/system_notice_card.dart';

void main() {
  group('TC-W6-567-L1-05: SystemNoticeCard refined parsing & rendering', () {
    test('localizes all 7 status enums into Chinese and falls back cleanly', () {
      expect(localizeNoticeTaskStatus('REVIEW').label, '待验收');
      expect(localizeNoticeTaskStatus('IN_REVIEW').label, '待验收');
      expect(localizeNoticeTaskStatus('ACCEPTED').label, '已通过');
      expect(localizeNoticeTaskStatus('DONE').label, '已通过');
      expect(localizeNoticeTaskStatus('REJECTED').label, '已驳回');
      expect(localizeNoticeTaskStatus('FAILED').label, '已驳回');
      expect(localizeNoticeTaskStatus('TODO').label, '待处理');
      expect(localizeNoticeTaskStatus('IN_PROGRESS').label, '进行中');
      expect(localizeNoticeTaskStatus('BLOCKED').label, '已阻塞');
      expect(localizeNoticeTaskStatus('CANCELLED').label, '已取消');
      expect(localizeNoticeTaskStatus('MYSTERY_STATE').label, '已更新');
      expect(resolveSystemNoticeBotName(99999, (int _) => null), '协作成员');
      expect(resolveSystemNoticeBotName(101, (int id) => id == 101 ? '便携端研发' : null), '便携端研发');
    });

    test('strips markdown markup and long absolute paths for plain summary', () {
      final String summary = buildNoticePlainSummary(
        '## 完成说明\n- 修改了 `/Volumes/Example/Developer/Projects/foo/bar.dart` 的 **核心逻辑**\n```dart\nfinal x = 1;\n```',
      );
      expect(summary.contains('#'), isFalse);
      expect(summary.contains('**'), isFalse);
      expect(summary.contains('/Volumes/Example'), isFalse);
      expect(summary.contains('bar.dart'), isTrue);
      expect(summary.contains('核心逻辑'), isTrue);
    });

    testWidgets('hides raw #batchId/#taskId, localizes status pills, and expands Markdown details', (WidgetTester tester) async {
      const String body = '[批次提审汇总 #19] 进度 2/2（待验收）\n'
          '- #11468 [bot=86866] 便携端滚动修复 (REVIEW): **修复完成**\n'
          '- 修改文件 `/Volumes/Example/Developer/Projects/chat_scroll_pin.dart`\n'
          '- #11469 [bot=99999] 卡片精修 (ACCEPTED): 已通过单测';

      const ChatMessage msg = ChatMessage(
        convId: 101,
        convSeq: 5,
        msgId: 901,
        clientMsgId: 'sys_notice_19',
        senderName: 'BotFlow 系统',
        isUser: false,
        isSystem: true,
        msgKind: 'system',
        content: body,
        createdAtMs: 1700000000000,
      );

      await tester.pumpWidget(
        MaterialApp(
          home: Scaffold(
            body: SingleChildScrollView(
              child: PhoneChatMessageRow(
                message: msg,
                senderBot: null,
                account: const AccountState.empty(),
                lookupBotName: (int id) => id == 86866 ? '冷盲质检官' : null,
              ),
            ),
          ),
        ),
      );

      // Mascot avatar retained, zero raw #id or raw English status leaked.
      expect(find.byKey(const Key('system_mascot_avatar_sys_notice_19')), findsOneWidget);
      expect(find.textContaining('#19'), findsNothing);
      expect(find.textContaining('#11468'), findsNothing);
      expect(find.textContaining('#11469'), findsNothing);
      expect(find.textContaining('Bot #99999'), findsNothing);
      expect(find.text('REVIEW'), findsNothing);
      expect(find.text('ACCEPTED'), findsNothing);

      expect(find.text('批次提审汇总 · 进度 2/2 · 待验收'), findsOneWidget);
      expect(find.text('冷盲质检官'), findsOneWidget);
      expect(find.text('协作成员'), findsOneWidget);
      expect(find.text('待验收'), findsOneWidget);
      expect(find.text('已通过'), findsOneWidget);
      expect(find.byKey(const Key('system_notice_task_11468')), findsOneWidget);
      expect(find.byKey(const Key('system_notice_task_status_11468')), findsOneWidget);

      // Collapsed: plain text summary (no MarkdownMessageView rendered yet for task 11468).
      expect(find.byType(MarkdownMessageView), findsNothing);

      // Tap expand -> renders MarkdownMessageView.
      await tester.tap(find.byKey(const Key('system_notice_toggle_11468')));
      await tester.pump();
      expect(find.byType(MarkdownMessageView), findsOneWidget);
      expect(find.text('收起详情'), findsOneWidget);
    });

    test('enforces P1-4 line budgets for phone_chat_message_row.dart and system_notice_card.dart', () {
      final int rowLines = File('lib/shared/widgets/phone_chat_message_row.dart').readAsLinesSync().length;
      final int cardLines = File('lib/shared/widgets/system_notice_card.dart').readAsLinesSync().length;
      expect(rowLines, lessThanOrEqualTo(770));
      expect(cardLines, lessThanOrEqualTo(800));
    });
  });
}

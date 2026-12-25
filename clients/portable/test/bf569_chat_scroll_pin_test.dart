import 'dart:io';

// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/widgets/chat_scroll_pin.dart';
import 'package:botflow_portable/shared/widgets/chat_widgets.dart';

BotItem _bot(int id, String name) => BotItem(
      id: id,
      projId: 1,
      groupId: 1,
      name: name,
      roleTitle: '研发',
      vendorId: 'claude',
      modelId: 'claude-sonnet-4-5',
      permMode: 'default',
      execDeviceId: 'dev-mac',
      bindEpoch: 1,
      accentColorValue: 0xFF2563EB,
    );

void main() {
  group('TC-W6-569-L1-06: ChatScrollPinController state machine & ChatMessageList', () {
    test('pure state machine detaches only on user intent > 100px and re-pins <= 36px or listKey change', () {
      int clock = 1000;
      final ChatScrollPinController pin = ChatScrollPinController(nowMsProvider: () => clock);
      expect(pin.onListKeyChanged('dialog:10:1'), isFalse);
      expect(pin.pinned, isTrue);

      // Passive layout shrink (no user intent) at dist=150px MUST NOT detach.
      final FixedScrollMetrics passiveAway = FixedScrollMetrics(
        minScrollExtent: 0, maxScrollExtent: 1000, pixels: 850,
        viewportDimension: 500, axisDirection: AxisDirection.down, devicePixelRatio: 1.0,
      );
      pin.evaluateMetrics(passiveAway, nowMs: clock);
      expect(pin.pinned, isTrue);

      // Explicit user drag moving dist > 100px -> DETACHED.
      clock += 200;
      final ScrollUpdateNotification userDragUp = ScrollUpdateNotification(
        metrics: FixedScrollMetrics(
          minScrollExtent: 0, maxScrollExtent: 1000, pixels: 820,
          viewportDimension: 500, axisDirection: AxisDirection.down, devicePixelRatio: 1.0,
        ),
        context: _FakeBuildContext(),
        dragDetails: DragUpdateDetails(globalPosition: Offset.zero),
      );
      pin.handleScrollNotification(userDragUp);
      expect(pin.pinned, isFalse);

      // Scrolling back to dist=50px (> 36px) remains DETACHED (hysteresis).
      final FixedScrollMetrics mid = FixedScrollMetrics(
        minScrollExtent: 0, maxScrollExtent: 1000, pixels: 950,
        viewportDimension: 500, axisDirection: AxisDirection.down, devicePixelRatio: 1.0,
      );
      pin.evaluateMetrics(mid, nowMs: clock + 50);
      expect(pin.pinned, isFalse);

      // Scrolling to dist=20px (<= 36px) automatically re-pins.
      final FixedScrollMetrics nearBottom = FixedScrollMetrics(
        minScrollExtent: 0, maxScrollExtent: 1000, pixels: 980,
        viewportDimension: 500, axisDirection: AxisDirection.down, devicePixelRatio: 1.0,
      );
      pin.evaluateMetrics(nearBottom, nowMs: clock + 100);
      expect(pin.pinned, isTrue);

      // Detach again, then switch listKey -> unconditionally resets PINNED.
      pin.handleScrollNotification(userDragUp);
      expect(pin.pinned, isFalse);
      expect(pin.onListKeyChanged('bot:10:1'), isTrue);
      expect(pin.pinned, isTrue);
    });

    testWidgets('auto-pins on new stream tokens, respects user drag detach, and re-pins on send', (WidgetTester tester) async {
      final BotItem b = _bot(101, '便携Bot');
      final WorkspaceNotifier ws = WorkspaceNotifier(
        WorkspaceState(
          projects: const <ProjectItem>[],
          groups: const <BotGroupItem>[],
          bots: <BotItem>[b],
          conversations: const <ConversationItem>[
            ConversationItem(id: 101, projId: 1, title: '便携Bot', isGroup: false, memberBotIds: <int>[101]),
          ],
          selectedProjectId: 1,
          selectedBotId: 101,
          selectedConvId: 101,
        ),
      );
      final List<ChatMessage> seed = List<ChatMessage>.generate(
        24,
        (int i) => ChatMessage(
          convId: 101,
          convSeq: i + 1,
          msgId: i + 1,
          clientMsgId: 'm_$i',
          senderName: i.isEven ? '我' : '便携Bot',
          isUser: i.isEven,
          senderBotId: i.isEven ? 0 : 101,
          content: '测试滚动消息 #$i\n多行内容撑开列表高度用于验证贴底状态机',
          createdAtMs: 1700000000000 + i * 1000,
        ),
      );
      final ChatNotifier chat = ChatNotifier(const ChatState.empty());

      await tester.pumpWidget(
        ProviderScope(
          overrides: <Override>[
            workspaceProvider.overrideWith((Ref ref) => ws),
            chatProvider.overrideWith((Ref ref) => chat),
          ],
          child: const MaterialApp(
            home: Scaffold(body: SizedBox(height: 360, child: ChatMessageList(convId: 101))),
          ),
        ),
      );
      await tester.pump();

      // Seed 24 history messages -> auto-pins to exact bottom on content growth.
      for (final ChatMessage m in seed) {
        chat.upsertMessage(m);
      }
      await tester.pump();
      await tester.pump();

      final ScrollableState scrollable = tester.state<ScrollableState>(find.byType(Scrollable).first);
      expect(scrollable.position.maxScrollExtent - scrollable.position.pixels, lessThanOrEqualTo(2.0));

      // Streaming delta while pinned -> stays pinned at bottom.
      chat.applyTurnStreamPush(<String, Object?>{
        'conv_id': 101, 'bot_id': 101, 'turn_id': 8, 'kind': 'delta',
        'delta': '流式新增内容第一段\n第二段\n第三段\n第四段',
      });
      chat.flushPendingStreamDeltas(101);
      await tester.pump();
      await tester.pump();
      expect(scrollable.position.maxScrollExtent - scrollable.position.pixels, lessThanOrEqualTo(2.0));

      // User drags up > 100px -> DETACHED; further stream deltas must NOT yank back to bottom.
      await tester.drag(find.byType(ListView), const Offset(0, 260));
      await tester.pump();
      await tester.pump(const Duration(milliseconds: 350));
      final double detachedDist = scrollable.position.maxScrollExtent - scrollable.position.pixels;
      expect(detachedDist, greaterThan(100.0));

      chat.applyTurnStreamPush(<String, Object?>{
        'conv_id': 101, 'bot_id': 101, 'turn_id': 8, 'kind': 'delta',
        'delta': '\n继续流式吐字但用户正在向上阅读不应强拽回底',
      });
      chat.flushPendingStreamDeltas(101);
      await tester.pump();
      await tester.pump();
      expect(scrollable.position.maxScrollExtent - scrollable.position.pixels, greaterThan(100.0));

      // User sends a new message (queueState='SENDING') -> immediately re-pins to bottom.
      chat.upsertMessage(
        const ChatMessage(
          convId: 101, convSeq: 25, msgId: 0, clientMsgId: 'cmsg_send_1',
          senderName: '我', isUser: true, content: '发一条新消息重钉回底',
          createdAtMs: 1700000099000, queueState: 'SENDING',
        ),
      );
      await tester.pump();
      await tester.pump();
      expect(scrollable.position.maxScrollExtent - scrollable.position.pixels, lessThanOrEqualTo(2.0));
    });

    test('enforces P1-4 line budgets for chat_widgets.dart and chat_scroll_pin.dart', () {
      final int widgetsLines = File('lib/shared/widgets/chat_widgets.dart').readAsLinesSync().length;
      final int pinLines = File('lib/shared/widgets/chat_scroll_pin.dart').readAsLinesSync().length;
      expect(widgetsLines, lessThanOrEqualTo(785));
      expect(pinLines, lessThanOrEqualTo(800));
    });
  });
}

class _FakeBuildContext extends Fake implements BuildContext {}

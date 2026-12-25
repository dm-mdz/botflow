// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/widgets/chat_widgets.dart';
import 'support/test_fixtures.dart';

List<ChatMessage> _buildTallConversation(int convId, int count) {
  return List<ChatMessage>.generate(count, (int i) {
    final int seq = i + 1;
    final bool tall = seq % 3 == 0;
    return ChatMessage(
      convId: convId,
      convSeq: seq,
      msgId: convId * 1000 + seq,
      clientMsgId: 'srv_${convId}_$seq',
      senderName: seq.isOdd ? '我' : '架构师',
      isUser: seq.isOdd,
      content: tall
          ? '第 $seq 条长消息\n```dart\nvoid line1() {}\nvoid line2() {}\nvoid line3() {}\n```\n补充说明段落 $seq。'
          : '消息 #$seq',
      createdAtMs: 1700000000000 + seq * 1000,
    );
  });
}

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  group('BF-705: Deterministic initial bottom-settle convergence & zero scroll-steal', () {
    testWidgets('cached 50-message conversation settles to extentAfter==0 on isInitialBind with 0 scroll-to-bottom flash',
        (WidgetTester tester) async {
      tester.view.physicalSize = const Size(390, 844);
      tester.view.devicePixelRatio = 1.0;
      addTearDown(tester.view.reset);

      final ChatState seed = const ChatState.empty().copyWith(
        activeConvId: 101,
        messagesByConv: <int, List<ChatMessage>>{
          101: _buildTallConversation(101, 50),
        },
      );
      final ProviderContainer container = ProviderContainer(
        overrides: <Override>[
          ...buildTestFixtureOverrides(),
          chatProvider.overrideWith((_) => ChatNotifier(seed)),
        ],
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: const MaterialApp(
            home: Scaffold(body: ChatMessageList(convId: 101)),
          ),
        ),
      );
      await tester.pumpAndSettle();

      final ScrollableState scrollable = tester.state<ScrollableState>(
        find
            .descendant(
              of: find.byType(ChatMessageList),
              matching: find.byType(Scrollable),
            )
            .first,
      );
      expect(scrollable.position.maxScrollExtent, greaterThan(500));
      expect(scrollable.position.extentAfter, lessThanOrEqualTo(1.0));
      expect(find.byKey(const Key('chat_scroll_to_bottom_btn')), findsNothing);
      expect(find.textContaining('消息 #50'), findsOneWidget);

      // Dragging upward detaches immediately and shows scroll-to-bottom button without snap-back!
      await tester.drag(find.byType(ListView), const Offset(0, 420));
      await tester.pumpAndSettle();
      expect(scrollable.position.extentAfter, greaterThan(180));
      expect(find.byKey(const Key('chat_scroll_to_bottom_btn')), findsOneWidget);

      // Programmatic jumpTo(max - 240) (bf473 compatibility) also keeps button visible!
      scrollable.position.jumpTo(scrollable.position.maxScrollExtent);
      await tester.pumpAndSettle();
      scrollable.position.jumpTo(scrollable.position.maxScrollExtent - 240);
      await tester.pumpAndSettle();
      expect(find.byKey(const Key('chat_scroll_to_bottom_btn')), findsOneWidget);
    });

    testWidgets('empty conversation that receives async history settles cleanly to bottom',
        (WidgetTester tester) async {
      tester.view.physicalSize = const Size(390, 844);
      tester.view.devicePixelRatio = 1.0;
      addTearDown(tester.view.reset);

      final ChatNotifier notifier = ChatNotifier(
        const ChatState.empty().copyWith(activeConvId: 102),
      );
      final ProviderContainer container = ProviderContainer(
        overrides: <Override>[
          ...buildTestFixtureOverrides(),
          chatProvider.overrideWith((_) => notifier),
        ],
      );
      addTearDown(container.dispose);

      await tester.pumpWidget(
        UncontrolledProviderScope(
          container: container,
          child: const MaterialApp(
            home: Scaffold(body: ChatMessageList(convId: 102)),
          ),
        ),
      );
      await tester.pumpAndSettle();

      // Simulate async 5911 history arrival.
      for (final ChatMessage m in _buildTallConversation(102, 40)) {
        notifier.upsertMessage(m);
      }
      await tester.pumpAndSettle();

      final ScrollableState scrollable = tester.state<ScrollableState>(
        find
            .descendant(
              of: find.byType(ChatMessageList),
              matching: find.byType(Scrollable),
            )
            .first,
      );
      expect(scrollable.position.maxScrollExtent, greaterThan(400));
      expect(scrollable.position.extentAfter, lessThanOrEqualTo(1.0));
      expect(find.byKey(const Key('chat_scroll_to_bottom_btn')), findsNothing);
    });
  });
}

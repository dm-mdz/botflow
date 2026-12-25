// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/widgets/chat_popovers_and_sheets.dart';

void main() {
  const ChatMessage sampleMsg = ChatMessage(
    convId: 627,
    convSeq: 5,
    msgId: 9005,
    clientMsgId: 'msg_bf627_1',
    senderName: '架构师 Bot',
    isUser: false,
    content: '前面无关内容 SELECTED_PARTIAL_SNIPPET 后面无关内容',
    createdAtMs: 1733660005000,
  );

  group('BF-627: Mobile partial text-selection quote in 自由选字 sheet', () {
    testWidgets(
      'header 引用选中 button is disabled until selection exists and quotes ONLY selected snippet',
      (WidgetTester tester) async {
        final ProviderContainer container = ProviderContainer();
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              home: Scaffold(
                body: Consumer(
                  builder: (BuildContext context, WidgetRef ref, _) =>
                      Center(
                    child: ElevatedButton(
                      key: const Key('open_sheet_btn'),
                      onPressed: () =>
                          showChatMessageActionSheet(context, ref, sampleMsg),
                      child: const Text('Open'),
                    ),
                  ),
                ),
              ),
            ),
          ),
        );

        await tester.tap(find.byKey(const Key('open_sheet_btn')));
        await tester.pumpAndSettle();

        await tester.tap(find.byKey(const Key('msg_action_select_text')));
        await tester.pumpAndSettle();

        expect(find.byKey(const Key('free_select_text_sheet')), findsOneWidget);

        // Initially no text span selected -> 引用选中 button is disabled
        final Finder quoteBtnFinder =
            find.byKey(const Key('free_select_quote_selected_btn'));
        expect(quoteBtnFinder, findsOneWidget);
        final ButtonStyleButton initialBtn =
            tester.widget<ButtonStyleButton>(quoteBtnFinder);
        expect(initialBtn.onPressed, isNull);

        // Trigger partial text selection on SelectableText
        final SelectableText selectable = tester.widget<SelectableText>(
          find.byKey(const Key('free_select_selectable_text')),
        );
        const String snippet = 'SELECTED_PARTIAL_SNIPPET';
        final int start = sampleMsg.content.indexOf(snippet);
        final int end = start + snippet.length;
        selectable.onSelectionChanged!(
          TextSelection(baseOffset: start, extentOffset: end),
          SelectionChangedCause.drag,
        );
        await tester.pump();

        final ButtonStyleButton enabledBtn =
            tester.widget<ButtonStyleButton>(quoteBtnFinder);
        expect(enabledBtn.onPressed, isNotNull);

        await tester.tap(quoteBtnFinder);
        await tester.pumpAndSettle();

        // Sheet dismissed & toast shown
        expect(find.byKey(const Key('free_select_text_sheet')), findsNothing);
        expect(find.text('已引用选中片段到输入框'), findsOneWidget);

        // chatProvider replyTarget contains ONLY the selected snippet (not full message)
        final ChatMessage? reply =
            container.read(chatProvider).replyTargetFor(sampleMsg.convId);
        expect(reply, isNotNull);
        expect(reply!.msgId, sampleMsg.msgId);
        expect(reply.convId, sampleMsg.convId);
        expect(reply.senderName, sampleMsg.senderName);
        expect(reply.content, snippet);
        expect(reply.content.contains('前面无关内容'), isFalse);
        expect(reply.content.contains('后面无关内容'), isFalse);
      },
    );

    testWidgets(
      'SelectableText contextMenuBuilder exposes 引用选中片段 and quotes ONLY selected snippet',
      (WidgetTester tester) async {
        final ProviderContainer container = ProviderContainer();
        addTearDown(container.dispose);

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              home: Scaffold(
                body: Builder(
                  builder: (BuildContext context) => Center(
                    child: ElevatedButton(
                      key: const Key('open_free_select_btn'),
                      onPressed: () =>
                          showFreeSelectTextSheet(context, sampleMsg),
                      child: const Text('FreeSelect'),
                    ),
                  ),
                ),
              ),
            ),
          ),
        );

        await tester.tap(find.byKey(const Key('open_free_select_btn')));
        await tester.pumpAndSettle();

        final EditableTextState editableState =
            tester.state<EditableTextState>(find.byType(EditableText));
        const String snippet = 'SELECTED_PARTIAL_SNIPPET';
        final int start = sampleMsg.content.indexOf(snippet);
        final int end = start + snippet.length;

        editableState.userUpdateTextEditingValue(
          TextEditingValue(
            text: sampleMsg.content,
            selection: TextSelection(baseOffset: start, extentOffset: end),
          ),
          SelectionChangedCause.longPress,
        );
        await tester.pump();

        editableState.showToolbar();
        await tester.pumpAndSettle();

        final Finder menuAction = find.text('引用选中片段');
        expect(menuAction, findsOneWidget);

        await tester.tap(menuAction);
        await tester.pumpAndSettle();

        expect(find.byKey(const Key('free_select_text_sheet')), findsNothing);
        final ChatMessage? reply =
            container.read(chatProvider).replyTargetFor(sampleMsg.convId);
        expect(reply, isNotNull);
        expect(reply!.msgId, sampleMsg.msgId);
        expect(reply.content, snippet);
      },
    );
  });
}

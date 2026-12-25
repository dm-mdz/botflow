// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/shared/proto/gen/rpc.gen.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/theme/bf_ui_primitives.dart';
import 'package:botflow_portable/shared/widgets/chat_continue_bar.dart';
import 'package:botflow_portable/shared/widgets/chat_widgets.dart';

import 'support/test_fixtures.dart';

class _ContinueSpyRpc implements PortableRpcClient {
  final List<Map<String, Object?>> calls = <Map<String, Object?>>[];
  bool failBusy = false;

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
    Duration timeout = const Duration(seconds: 10),
  }) async {
    calls.add(<String, Object?>{
      'method': method,
      'linkId': linkId,
      'params': Map<String, Object?>.from(params),
    });
    if (failBusy) {
      return <String, Object?>{'ok': false, 'error': 'DM_BUSY'};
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

ChatMessage _assistantMsg({
  required String clientMsgId,
  required int convSeq,
  String msgStatus = 'interrupted',
  String abortReason = 'exec_crash',
  String turnUid = 'turn-uid-1',
}) =>
    ChatMessage(
      convId: 1001,
      convSeq: convSeq,
      clientMsgId: clientMsgId,
      senderName: '研发Bot',
      senderBotId: 101,
      isUser: false,
      content: '部分输出内容',
      createdAtMs: 1700000000000 + convSeq * 1000,
      msgId: convSeq,
      msgUid: 'msg-uid-$convSeq',
      turnUid: turnUid,
      msgStatus: msgStatus,
      abortReason: abortReason,
    );

void main() {
  group('BF-639-D: Scoped Mobile Continue Guard & 5913 RPC Shell', () {
    test('shouldShowContinueButton strictly enforces 3-part Desktop guard', () {
      final ChatMessage crashed = _assistantMsg(
        clientMsgId: 'm-crash',
        convSeq: 2,
        abortReason: 'exec_crash',
      );
      expect(
        shouldShowContinueButton(
          message: crashed,
          isLatestAssistantMsg: true,
          isBotBusy: false,
        ),
        isTrue,
      );
      // Hidden when not latest assistant message
      expect(
        shouldShowContinueButton(
          message: crashed,
          isLatestAssistantMsg: false,
          isBotBusy: false,
        ),
        isFalse,
      );
      // Hidden when bot is busy
      expect(
        shouldShowContinueButton(
          message: crashed,
          isLatestAssistantMsg: true,
          isBotBusy: true,
        ),
        isFalse,
      );
      // Hidden for user_stop, preempt_human, superseded
      for (final String reason in const <String>[
        'user_stop',
        'preempt_human',
        'superseded',
      ]) {
        final ChatMessage m = _assistantMsg(
          clientMsgId: 'm-$reason',
          convSeq: 3,
          abortReason: reason,
        );
        expect(
          shouldShowContinueButton(
            message: m,
            isLatestAssistantMsg: true,
            isBotBusy: false,
          ),
          isFalse,
          reason: 'reason=$reason must never show Continue',
        );
      }
      expect(
        abortedStatusPillLabel(
          _assistantMsg(clientMsgId: 'u', convSeq: 4, abortReason: 'user_stop'),
        ),
        equals('已停止'),
      );
      expect(
        abortedStatusPillLabel(
          _assistantMsg(
            clientMsgId: 'p',
            convSeq: 5,
            abortReason: 'preempt_human',
          ),
        ),
        equals('已切换新请求'),
      );
    });

    testWidgets(
      'ChatMessageList shows 点击继续 only on latest crashed idle turn and sends 5913 target_turn_uid',
      (WidgetTester tester) async {
        final _ContinueSpyRpc rpc = _ContinueSpyRpc();
        const int botId = 101;
        const int convId = 101;

        const ChatMessage oldCrash = ChatMessage(
          convId: convId,
          convSeq: 1,
          clientMsgId: 'old-crash',
          senderName: '统筹总管',
          senderBotId: botId,
          isUser: false,
          content: '旧中断',
          createdAtMs: 1700000001000,
          msgId: 1,
          turnUid: 'turn-old',
          msgStatus: 'interrupted',
          abortReason: 'silence_timeout',
        );
        const ChatMessage latestCrash = ChatMessage(
          convId: convId,
          convSeq: 2,
          clientMsgId: 'latest-crash',
          senderName: '统筹总管',
          senderBotId: botId,
          isUser: false,
          content: '中断回复',
          createdAtMs: 1700000005000,
          msgId: 2,
          msgUid: 'msg-uid-2',
          turnUid: 'turn-latest-639',
          msgStatus: 'interrupted',
          abortReason: 'exec_crash',
        );

        final ProviderContainer container = ProviderContainer(
          overrides: <Override>[
            ...buildTestFixtureOverrides(rpcClient: rpc),
            chatProvider.overrideWith(
              (Ref ref) => ChatNotifier(
                const ChatState.empty().copyWith(
                  messagesByConv: <int, List<ChatMessage>>{
                    convId: <ChatMessage>[oldCrash, latestCrash],
                  },
                ),
                rpc: rpc,
              ),
            ),
          ],
        );
        addTearDown(container.dispose);
        final BotItem bot = container.read(workspaceProvider).botById(botId)!;

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.light),
              home: const Scaffold(
                body: ChatMessageList(convId: convId, v21MobileStyle: true),
              ),
            ),
          ),
        );
        await tester.pumpAndSettle();

        // Shown ONLY on latestCrash, NOT on old-crash
        expect(find.byKey(const Key('chat_continue_turn_btn_old-crash')), findsNothing);
        expect(
          find.byKey(const Key('chat_continue_turn_btn_latest-crash')),
          findsOneWidget,
        );

        await tester.tap(find.byKey(const Key('chat_continue_turn_btn_latest-crash')));
        await tester.pump();

        expect(rpc.calls, isNotEmpty);
        expect(rpc.calls.last['method'], equals('chat.msg.continue'));
        expect(rpc.calls.last['linkId'], equals(BfRpcIds.chatMsgContinue));
        final Map<String, Object?> params =
            rpc.calls.last['params']! as Map<String, Object?>;
        expect(params['conv_id'], equals(convId));
        expect(params['bot_id'], equals(bot.id));
        expect(params['target_turn_uid'], equals('turn-latest-639'));

        // Bot becomes busy -> button hides immediately
        container.read(presenceProvider.notifier).applyPushJson(<String, Object?>{
          'bot_id': bot.id,
          'state_name': 'STREAMING',
          'presence_seq': 42,
        });
        await tester.pumpAndSettle();
        expect(
          find.byKey(const Key('chat_continue_turn_btn_latest-crash')),
          findsNothing,
        );

        // Graceful DM_BUSY handling
        rpc.failBusy = true;
        final bool ok = await container.read(chatProvider.notifier).continueInterruptedTurn(
          convId: convId,
          botId: bot.id,
          targetTurnUid: 'turn-latest-639',
        );
        expect(ok, isFalse);
      },
    );
  });
}

import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/presence_state.dart';
import 'package:flutter_test/flutter_test.dart';

void main() {
  const int convMain = 9559;
  const int convCollab = 9560;
  const int botId = 559;

  group('BF-559: presence state normalization', () {
    test('parses all 7 busy/waiting states via state_name and numeric codes', () {
      const List<(String, int, BotPresenceStatus)> cases =
          <(String, int, BotPresenceStatus)>[
        ('QUEUED', 1, BotPresenceStatus.starting),
        ('STARTING', 2, BotPresenceStatus.starting),
        ('THINKING', 5, BotPresenceStatus.starting),
        ('TOOL_CALLING', 6, BotPresenceStatus.streaming),
        ('STREAMING', 3, BotPresenceStatus.streaming),
        ('CANCELLING', 4, BotPresenceStatus.streaming),
        ('WAITING_USER', 7, BotPresenceStatus.waitingApproval),
      ];
      for (final (String name, int code, BotPresenceStatus expected) in cases) {
        expect(parseBotPresenceStatus(code, name), equals(expected));
        expect(parseBotPresenceStatus(code), equals(expected));
        expect(parseBotPresenceStatus(name), equals(expected));
        expect(expected.isBusy, isTrue);
      }
      expect(parseBotPresenceStatus(0, 'IDLE'), equals(BotPresenceStatus.idle));
      expect(parseBotPresenceStatus(8, 'PAUSED'), equals(BotPresenceStatus.paused));
      expect(parseBotPresenceStatus(9, 'ERROR'), equals(BotPresenceStatus.error));
      expect(parseBotPresenceStatus(10, 'OFFLINE'), equals(BotPresenceStatus.offline));
    });
  });

  group('BF-559 / BF-623: cross-conv presence & single-source stream isolation', () {
    test('cross-conv streaming updates target only their own convId and msgId', () {
      final PresenceNotifier presence =
          PresenceNotifier(const PresenceState.empty());
      presence.applyPushJson(<String, Object?>{
        'bot_id': botId,
        'state': 5,
        'state_name': 'THINKING',
        'active_conv_id': convCollab,
        'presence_seq': 1,
      });
      expect(presence.state.isBotBusy(botId), isTrue);
      expect(presence.state.forBot(botId)?.activeConvId, equals(convCollab));

      final ChatNotifier chat = ChatNotifier(const ChatState.empty());
      chat.applyTurnStreamPush(<String, Object?>{
        'kind': 'delta',
        'conv_id': convCollab,
        'bot_id': botId,
        'turn_id': 10,
        'msg_id': 55901,
        'conv_seq': 1,
        'delta': '协作窗口输出',
      }, nowMs: 1000);
      chat.applyTurnStreamPush(<String, Object?>{
        'kind': 'delta',
        'conv_id': convMain,
        'bot_id': botId,
        'turn_id': 11,
        'msg_id': 55902,
        'conv_seq': 1,
        'delta': '人类主窗抢话回复',
      }, nowMs: 1100);
      chat.flushPendingStreamDeltas();

      expect(chat.state.messagesFor(convCollab).single.content, equals('协作窗口输出'));
      expect(chat.state.messagesFor(convMain).single.content, equals('人类主窗抢话回复'));

      chat.applyTurnStreamPush(<String, Object?>{
        'kind': 'cancelled',
        'conv_id': convCollab,
        'bot_id': botId,
        'turn_id': 10,
        'msg_id': 55901,
      }, nowMs: 1200);
      expect(chat.state.messagesFor(convCollab).single.msgStatus, equals('aborted'));
      expect(chat.state.messagesFor(convMain).single.msgStatus, equals('streaming'));
    });
  });
}

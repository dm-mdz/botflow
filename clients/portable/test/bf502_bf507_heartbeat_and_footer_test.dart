// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/shared/state/account_state.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/presence_state.dart';
import 'package:botflow_portable/shared/state/workspace_models.dart';
import 'package:botflow_portable/shared/widgets/phone_chat_message_row.dart';

void main() {
  test('BF-502 portable: heartbeat frames refresh liveness without mutating stream content/blocks & tool_calling maps to streaming', () {
    final ChatNotifier chat = ChatNotifier(const ChatState.empty());
    final StreamTimelineNotifier timeline =
        StreamTimelineNotifier(const StreamTimelineState.empty());
    final PresenceNotifier presence =
        PresenceNotifier(const PresenceState.empty());

    chat.applyTurnStreamPush(
      <String, Object?>{
        'conv_id': 801,
        'bot_id': 31,
        'turn_id': 901,
        'kind': 'delta',
        'delta': '正文进行中',
        'block_seq': 1,
      },
      nowMs: 1000,
    );
    chat.flushPendingStreamDeltas(801);
    final TurnStreamSnapshot beforeSnap = chat.state.streamsByConv[801]!;
    expect(beforeSnap.content, '正文进行中');
    expect(chat.lastHeartbeatMsFor(801), 1000);

    // Lightweight heartbeat frame updates liveness timestamp without replacing state or mutating blocks
    chat.applyTurnStreamPush(
      <String, Object?>{
        'conv_id': 801,
        'turn_id': 901,
        'event': 'stream_heartbeat',
      },
      nowMs: 95000,
    );
    expect(chat.lastHeartbeatMsFor(801), 95000);
    expect(identical(chat.state.streamsByConv[801], beforeSnap), isTrue);

    // Timeline notifier ignores heartbeat frames (does not create empty live entry)
    timeline.applyTurnStreamPush(
      <String, Object?>{
        'conv_id': 802,
        'turn_id': 902,
        'type': 'heartbeat',
      },
      nowMs: 96000,
    );
    expect(timeline.snapshotState.liveByConv.containsKey(802), isFalse);

    // Presence tool_calling maps to busy streaming & bot heartbeat touch updates conv heartbeat
    expect(
      presence.applyPushJson(<String, Object?>{
        'bot_id': 31,
        'presence_seq': 1,
        'state': 'tool_calling',
        'active_conv_id': 801,
        'active_turn_id': 901,
      }),
      isTrue,
    );
    expect(presence.state.forBot(31)?.status, BotPresenceStatus.streaming);
    expect(presence.state.isBotBusy(31), isTrue);

    final int touched = chat.touchActiveStreamHeartbeatForBot(
      botId: 31,
      activeConvId: 801,
      activeTurnId: 901,
      nowMs: 180000,
    );
    expect(touched, 1);
    expect(chat.lastHeartbeatMsFor(801), 180000);

    // BF-744 Track S: steer segment rollover preserves same-turn startedAtMs
    // while resetting elapsedMs & adopting next_msg_id (or 0, never stale msgId).
    chat.applyTurnStreamPush(
      <String, Object?>{
        'conv_id': 801,
        'bot_id': 31,
        'turn_id': 901,
        'kind': 'turn_segment_reset',
      },
      nowMs: 240000,
    );
    expect(chat.state.streamsByConv[801]?.startedAtMs, beforeSnap.startedAtMs);
    expect(chat.state.streamsByConv[801]?.elapsedMs, 0);

    chat.dispose();
    timeline.dispose();
    presence.dispose();
  });

  testWidgets('BF-507 portable: completed Bot reply shows relative completion time at bottom action bar', (WidgetTester tester) async {
    const int doneMs = 1765780000000;
    final DateTime fakeNow =
        DateTime.fromMillisecondsSinceEpoch(doneMs + 4 * 60 * 1000);
    final MinuteClockNotifier clock = MinuteClockNotifier(
      nowProvider: () => fakeNow,
      startPaused: true,
    );

    const BotItem bot = BotItem(
      id: 41,
      projId: 1,
      name: 'DevBot',
      roleTitle: '研发',
      vendorId: 'claude',
      modelId: 'claude-sonnet-4-5',
      reasoningTier: 'medium',
      permMode: 'default',
      execDeviceId: 'dev-1',
      bindEpoch: 1,
      accentColorValue: 0xFF00A884,
      isManager: false,
      groupId: 0,
    );
    const ChatMessage msg = ChatMessage(
      convId: 1,
      convSeq: 2,
      clientMsgId: 'msg_507_footer',
      senderName: 'DevBot',
      isUser: false,
      content: '这是一条较长的回复正文，底部也能看到完成时间。',
      createdAtMs: doneMs - 2000,
      finishedAtMs: doneMs,
      status: 'done',
    );
    const AccountState account = AccountState.empty();

    await tester.pumpWidget(
      ProviderScope(
        overrides: <Override>[
          minuteClockProvider.overrideWith((Ref ref) => clock),
        ],
        child: MaterialApp(
          home: Scaffold(
            body: PhoneChatMessageRow(
              message: msg,
              senderBot: bot,
              account: account,
              finishedAtMs: doneMs,
              pendingReview: true,
              onCopy: () {},
            ),
          ),
        ),
      ),
    );
    await tester.pump();

    expect(find.byKey(const Key('msg_completed_rel_msg_507_footer')), findsNothing);
    expect(find.byKey(const Key('msg_completed_rel_bottom_msg_507_footer')), findsOneWidget);
    expect(find.text('已完成 · 4 分钟前 · 待审阅'), findsOneWidget);
  });
}

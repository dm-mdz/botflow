// ignore: deprecated_member_use
import 'package:flutter/material.dart';
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/layouts/phone/phone_shell.dart';
import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/app_providers.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/presence_state.dart';
import 'package:botflow_portable/shared/state/workspace_state.dart';
import 'package:botflow_portable/shared/theme/bf_ui_primitives.dart';

import 'support/test_fixtures.dart';

class _ResumeRolloverRpc implements PortableRpcClient {
  _ResumeRolloverRpc(this.resumeResp);
  final Map<String, Object?> resumeResp;

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) async =>
      method == 'chat.stream.resume' ? resumeResp : const <String, Object?>{'ok': true};

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) async =>
      const <String, Object?>{'ok': true};
}

void main() {
  group('BF-744 Track S: Portable streaming state continuity regressions', () {
    test(
      '1. turn_segment_reset adopts next_msg_id/new_msg_id (or 0, never stale done msgId), preserves startedAtMs & keeps streamsByConv alive',
      () {
        final ChatNotifier chat = ChatNotifier(const ChatState.empty());
        final StreamTimelineNotifier timeline =
            StreamTimelineNotifier(const StreamTimelineState.empty());
        addTearDown(() {
          chat.dispose();
          timeline.dispose();
        });

        const int convId = 501;
        const int botId = 12;
        const int turnId = 9001;
        const int startMs = 1765000000000;

        // Seed active segment backed by msgId=1001.
        chat.applyTurnStreamPush(
          <String, Object?>{
            'conv_id': convId,
            'bot_id': botId,
            'turn_id': turnId,
            'turn_uid': 'tu_744',
            'msg_id': 1001,
            'kind': 'tool_step',
            'tool_id': 't1',
            'name': 'read_file',
            'status': 'done',
            'started_at_ms': startMs,
            'local_anchor_start': true,
            'has_authoritative_start': true,
          },
          nowMs: startMs + 2000,
        );
        timeline.applyTurnStreamPush(
          <String, Object?>{
            'conv_id': convId,
            'bot_id': botId,
            'turn_id': turnId,
            'turn_uid': 'tu_744',
            'msg_id': 1001,
            'kind': 'tool_step',
            'tool_id': 't1',
            'name': 'read_file',
            'status': 'done',
            'started_at_ms': startMs,
            'local_anchor_start': true,
            'has_authoritative_start': true,
          },
          nowMs: startMs + 2000,
        );

        // Old msg 1001 is already persisted as done while live stream still holds stale msgId=1001
        // (exact RCA §2 collision path where turn_segment_reset previously wiped streamsByConv).
        chat.upsertMessage(
          const ChatMessage(
            clientMsgId: 'm_1001',
            msgId: 1001,
            convId: convId,
            convSeq: 10,
            senderBotId: botId,
            senderName: 'Bot',
            isUser: false,
            content: '中间进度已落盘',
            createdAtMs: startMs,
            msgStatus: 'done',
          ),
        );

        // turn_segment_reset with next_msg_id=1002 must bind 1002, preserve startedAtMs,
        // NOT collide with done msg 1001, and NOT delete streamsByConv[convId].
        chat.applyTurnStreamPush(
          <String, Object?>{
            'conv_id': convId,
            'bot_id': botId,
            'turn_id': turnId,
            'turn_uid': 'tu_744',
            'kind': 'turn_segment_reset',
            'flushed_msg_id': 1001,
            'next_msg_id': 1002,
          },
          nowMs: startMs + 9000,
        );
        timeline.applyTurnStreamPush(
          <String, Object?>{
            'conv_id': convId,
            'bot_id': botId,
            'turn_id': turnId,
            'turn_uid': 'tu_744',
            'kind': 'turn_segment_reset',
            'flushed_msg_id': 1001,
            'next_msg_id': 1002,
          },
          nowMs: startMs + 9000,
        );

        final TurnStreamSnapshot? snap = chat.state.streamsByConv[convId];
        expect(snap, isNotNull);
        expect(snap!.active, isTrue);
        expect(snap.msgId, equals(1002));
        expect(snap.startedAtMs, equals(startMs));
        expect(snap.hasAuthoritativeStart, isTrue);

        final ResumedStreamRecord? live = timeline.state.liveByConv[convId];
        expect(live, isNotNull);
        expect(live!.msgId, equals(1002));
        expect(live.startedAtMs, equals(startMs));

        // Mark msg 1002 finalized before reset without next_msg_id -> msgId resets to 0
        // (never re-binds finalized 1002 and never wipes streamsByConv).
        chat.upsertMessage(
          const ChatMessage(
            clientMsgId: 'srv_501_1002',
            msgId: 1002,
            convId: convId,
            convSeq: 11,
            senderBotId: botId,
            senderName: 'Bot',
            isUser: false,
            content: '第二段已落盘',
            createdAtMs: startMs + 9000,
            msgStatus: 'done',
          ),
        );
        chat.applyTurnStreamPush(
          <String, Object?>{
            'conv_id': convId,
            'bot_id': botId,
            'turn_id': turnId,
            'turn_uid': 'tu_744',
            'kind': 'turn_segment_reset',
            'flushed_msg_id': 1002,
          },
          nowMs: startMs + 15000,
        );
        expect(chat.state.streamsByConv[convId]?.active, isTrue);
        expect(chat.state.streamsByConv[convId]?.msgId, equals(0));
        expect(chat.state.streamsByConv[convId]?.startedAtMs, equals(startMs));

        // new_msg_id alias is also honored.
        chat.applyTurnStreamPush(
          <String, Object?>{
            'conv_id': convId,
            'bot_id': botId,
            'turn_id': turnId,
            'turn_uid': 'tu_744',
            'kind': 'turn_segment_reset',
            'new_msg_id': 1003,
          },
          nowMs: startMs + 16000,
        );
        expect(chat.state.streamsByConv[convId]?.msgId, equals(1003));
      },
    );

    test(
      '2. isMessageMatchedByLiveStream never lets finalized row hide active LiveTurnStreamBubble while keeping terminal dedup',
      () {
        const ChatMessage doneRow = ChatMessage(
          clientMsgId: 'm_2001',
          msgId: 2001,
          convId: 501,
          convSeq: 1,
          senderBotId: 12,
          senderName: 'Bot',
          isUser: false,
          content: 'done segment',
          createdAtMs: 1765000000000,
          msgStatus: 'done',
        );
        const ChatMessage streamingRow = ChatMessage(
          clientMsgId: 'm_2001',
          msgId: 2001,
          convId: 501,
          convSeq: 1,
          senderBotId: 12,
          senderName: 'Bot',
          isUser: false,
          content: 'streaming...',
          createdAtMs: 1765000000000,
          msgStatus: 'streaming',
        );
        const TurnStreamSnapshot activeSnap = TurnStreamSnapshot(
          convId: 501,
          botId: 12,
          turnId: 77,
          msgId: 2001,
          active: true,
          phase: 'thinking',
          startedAtMs: 1765000000000,
        );
        const TurnStreamSnapshot terminalSnap = TurnStreamSnapshot(
          convId: 501,
          botId: 12,
          turnId: 77,
          msgId: 2001,
          active: false,
          phase: 'done',
          startedAtMs: 1765000000000,
        );

        // Finalized row MUST NOT match or cover an active live stream.
        expect(isMessageMatchedByLiveStream(doneRow, activeSnap), isFalse);
        expect(
          isLiveStreamCoveredBySingleSource(
            const <ChatMessage>[doneRow],
            activeSnap,
          ),
          isFalse,
        );

        // Streaming row still covers an active stream (single-source).
        expect(isMessageMatchedByLiveStream(streamingRow, activeSnap), isTrue);

        // Terminal snapshot still dedupes against finalized row.
        expect(isMessageMatchedByLiveStream(doneRow, terminalSnap), isTrue);
        expect(
          isLiveStreamCoveredBySingleSource(
            const <ChatMessage>[doneRow],
            terminalSnap,
          ),
          isTrue,
        );
      },
    );

    testWidgets(
      '3. _openBotSpace -> _closeBotSpace roundtrip preserves active fullScreenConvId stream & continuous startedAtMs while evicting background convs',
      (WidgetTester tester) async {
        tester.view.physicalSize = const Size(390, 844);
        tester.view.devicePixelRatio = 1.0;
        addTearDown(tester.view.reset);

        final ProviderContainer container = ProviderContainer(
          overrides: buildTestFixtureOverrides(),
        );
        addTearDown(container.dispose);

        final WorkspaceState ws = container.read(workspaceProvider);
        final BotItem bot = ws.bots.first;
        final int activeConvId =
            ws.findDirectConvIdForBot(bot) ?? ws.conversations.first.id;
        final int bgConvId = activeConvId + 999;
        final int anchorStartMs =
            DateTime.now().millisecondsSinceEpoch - 12000;

        container.read(phoneFullScreenConvIdProvider.notifier).state =
            activeConvId;
        container.read(workspaceProvider.notifier).selectConversation(
              activeConvId,
            );
        container.read(chatProvider.notifier).selectConversation(activeConvId);

        // Seed active foreground turn stream + unrelated background stream.
        container.read(chatProvider.notifier).applyTurnStreamPush(
          <String, Object?>{
            'conv_id': activeConvId,
            'bot_id': bot.id,
            'turn_id': 7441,
            'kind': 'thinking',
            'delta': 'analyzing',
            'started_at_ms': anchorStartMs,
            'local_anchor_start': true,
            'has_authoritative_start': true,
          },
        );
        container.read(chatProvider.notifier).applyTurnStreamPush(
          <String, Object?>{
            'conv_id': bgConvId,
            'bot_id': bot.id,
            'turn_id': 7442,
            'kind': 'delta',
            'delta': 'bg-noise',
          },
        );
        container.read(streamTimelineProvider.notifier).applyTurnStreamPush(
          <String, Object?>{
            'conv_id': activeConvId,
            'bot_id': bot.id,
            'turn_id': 7441,
            'kind': 'thinking',
            'delta': 'analyzing',
            'started_at_ms': anchorStartMs,
            'local_anchor_start': true,
            'has_authoritative_start': true,
          },
        );
        container.read(streamTimelineProvider.notifier).applyTurnStreamPush(
          <String, Object?>{
            'conv_id': bgConvId,
            'bot_id': bot.id,
            'turn_id': 7442,
            'kind': 'delta',
            'delta': 'bg-noise',
          },
        );

        await tester.pumpWidget(
          UncontrolledProviderScope(
            container: container,
            child: MaterialApp(
              theme: buildBotFlowTheme(Brightness.dark),
              home: const PhoneShell(),
            ),
          ),
        );
        await tester.pump(const Duration(milliseconds: 200));

        // Open BotSpace overlay.
        await tester.tap(find.byKey(const Key('chat_center_bot_avatar')));
        await tester.pump(const Duration(milliseconds: 100));
        await tester.pump(const Duration(milliseconds: 350));

        expect(
          container.read(chatVisibilityGateProvider).botSpaceOpen,
          isTrue,
        );
        expect(
          container.read(chatProvider).streamsByConv.containsKey(activeConvId),
          isTrue,
        );
        expect(
          container.read(chatProvider).streamsByConv[activeConvId]?.startedAtMs,
          equals(anchorStartMs),
        );
        expect(
          container.read(chatProvider).streamsByConv.containsKey(bgConvId),
          isFalse,
        );
        expect(
          container
              .read(streamTimelineProvider)
              .liveByConv
              .containsKey(activeConvId),
          isTrue,
        );
        expect(
          container
              .read(streamTimelineProvider)
              .liveByConv
              .containsKey(bgConvId),
          isFalse,
        );

        // Close BotSpace overlay -> continuous startedAtMs intact (zero reset to 0s).
        await tester.tap(find.byKey(const Key('muse_space_back_btn')));
        await tester.pump(const Duration(milliseconds: 100));
        await tester.pump(const Duration(milliseconds: 320));

        final TurnStreamSnapshot? afterSnap =
            container.read(chatProvider).streamsByConv[activeConvId];
        expect(afterSnap, isNotNull);
        expect(afterSnap!.active, isTrue);
        expect(afterSnap.startedAtMs, equals(anchorStartMs));
        expect(afterSnap.hasAuthoritativeStart, isTrue);
      },
    );

    test(
      '4. buildResumeTurnStreamPayloads propagates started_at_ms, local_anchor_start & has_authoritative_start on tool_step payloads',
      () {
        const ResumedStreamRecord rec = ResumedStreamRecord(
          convId: 601,
          botId: 9,
          turnId: 88,
          turnUid: 'tu_resume',
          msgId: 3001,
          active: true,
          phase: 'tool_calling',
          startedAtMs: 1765000123456,
          hasAuthoritativeStart: true,
          blocks: <StreamTimelineBlock>[
            StreamTimelineBlock(
              seq: 1,
              kind: 'tool',
              toolId: 'call_1',
              name: 'run_command',
              status: 'running',
              detail: 'flutter test',
            ),
          ],
        );

        final List<Map<String, Object?>> payloads =
            buildResumeTurnStreamPayloads(
          rec: rec,
          prevText: '',
          prevThink: '',
        );
        final Map<String, Object?> toolPayload = payloads.firstWhere(
          (Map<String, Object?> p) => p['kind'] == 'tool_step',
        );
        expect(toolPayload['started_at_ms'], equals(1765000123456));
        expect(toolPayload['local_anchor_start'], isTrue);
        expect(toolPayload['has_authoritative_start'], isTrue);
      },
    );

    test(
      '5. P1.3: BOTH event orders with next_msg_id=0 & card_json.segment=true preserve stream, clock & never rebind flushed 1001',
      () {
        const int convId = 701;
        const int botId = 15;
        const int turnId = 9744;
        const int startMs = 1765000500000;

        // Order A: turn_segment_reset(1001, next=0) -> late msg_created(1001, card_json.segment=true, done) -> delta(1002)
        final ChatNotifier chatA = ChatNotifier(const ChatState.empty());
        addTearDown(chatA.dispose);
        chatA.applyTurnStreamPush(
          <String, Object?>{
            'conv_id': convId,
            'bot_id': botId,
            'turn_id': turnId,
            'turn_uid': 'tu_a',
            'msg_id': 1001,
            'kind': 'delta',
            'delta': 'seg1-streaming',
            'started_at_ms': startMs,
            'local_anchor_start': true,
            'has_authoritative_start': true,
          },
          nowMs: startMs + 1000,
        );
        // Reset while 1001 is still streaming in messagesByConv and next_msg_id=0.
        chatA.applyTurnStreamPush(
          <String, Object?>{
            'conv_id': convId,
            'bot_id': botId,
            'turn_id': turnId,
            'turn_uid': 'tu_a',
            'kind': 'turn_segment_reset',
            'flushed_msg_id': 1001,
            'next_msg_id': 0,
          },
          nowMs: startMs + 4000,
        );
        final ChatMessage msg1001A = chatA.state.messagesByConv[convId]!
            .firstWhere((ChatMessage m) => m.msgId == 1001);
        expect(msg1001A.isStreamingStatus, isFalse);
        expect(chatA.state.streamsByConv[convId]?.active, isTrue);
        expect(chatA.state.streamsByConv[convId]?.msgId, equals(0));
        expect(chatA.state.streamsByConv[convId]?.startedAtMs, equals(startMs));
        expect(chatA.state.streamsByConv[convId]?.flushedMsgIds, contains(1001));

        // Late msg_created(1001, card_json: '{"segment":true}', status: 'done') MUST NOT wipe stream.
        chatA.applyMessagePush(<String, Object?>{
          'event': 'msg_created',
          'conv_id': convId,
          'msg_id': 1001,
          'conv_seq': 10,
          'sender_type': 'bot',
          'sender_bot_id': botId,
          'turn_id': turnId,
          'status': 'done',
          'card_json': '{"segment":true}',
          'body_text': 'seg1-flushed',
        });
        expect(chatA.state.streamsByConv[convId]?.active, isTrue);
        expect(chatA.state.streamsByConv[convId]?.startedAtMs, equals(startMs));

        chatA.applyTurnStreamPush(
          <String, Object?>{
            'conv_id': convId,
            'bot_id': botId,
            'turn_id': turnId,
            'turn_uid': 'tu_a',
            'msg_id': 1002,
            'kind': 'delta',
            'delta': 'seg2-final',
          },
          nowMs: startMs + 6000,
        );
        expect(chatA.state.streamsByConv[convId]?.msgId, equals(1002));
        expect(chatA.state.streamsByConv[convId]?.content, equals('seg2-final'));
        expect(chatA.state.streamsByConv[convId]?.startedAtMs, equals(startMs));

        // Order B: msg_created(1001, card_json.segment=true, done) -> turn_segment_reset(1001, next=0) -> delta(1002)
        final ChatNotifier chatB = ChatNotifier(const ChatState.empty());
        addTearDown(chatB.dispose);
        chatB.applyTurnStreamPush(
          <String, Object?>{
            'conv_id': convId,
            'bot_id': botId,
            'turn_id': turnId,
            'turn_uid': 'tu_b',
            'msg_id': 1001,
            'kind': 'delta',
            'delta': 'seg1-streaming',
            'started_at_ms': startMs,
            'local_anchor_start': true,
            'has_authoritative_start': true,
          },
          nowMs: startMs + 1000,
        );
        chatB.applyMessagePush(<String, Object?>{
          'event': 'msg_created',
          'conv_id': convId,
          'msg_id': 1001,
          'conv_seq': 10,
          'sender_type': 'bot',
          'sender_bot_id': botId,
          'turn_id': turnId,
          'status': 'done',
          'card_json': '{"segment":true}',
          'body_text': 'seg1-flushed',
        });
        expect(chatB.state.streamsByConv[convId]?.active, isTrue);
        expect(chatB.state.streamsByConv[convId]?.startedAtMs, equals(startMs));

        chatB.applyTurnStreamPush(
          <String, Object?>{
            'conv_id': convId,
            'bot_id': botId,
            'turn_id': turnId,
            'turn_uid': 'tu_b',
            'kind': 'turn_segment_reset',
            'flushed_msg_id': 1001,
            'next_msg_id': 0,
          },
          nowMs: startMs + 4000,
        );
        expect(chatB.state.streamsByConv[convId]?.active, isTrue);
        expect(chatB.state.streamsByConv[convId]?.msgId, equals(0));
        expect(chatB.state.streamsByConv[convId]?.startedAtMs, equals(startMs));

        chatB.applyTurnStreamPush(
          <String, Object?>{
            'conv_id': convId,
            'bot_id': botId,
            'turn_id': turnId,
            'turn_uid': 'tu_b',
            'msg_id': 1002,
            'kind': 'delta',
            'delta': 'seg2-final',
          },
          nowMs: startMs + 6000,
        );
        expect(chatB.state.streamsByConv[convId]?.msgId, equals(1002));
        expect(chatB.state.streamsByConv[convId]?.content, equals('seg2-final'));
        expect(chatB.state.streamsByConv[convId]?.startedAtMs, equals(startMs));
      },
    );

    test(
      '6. P1.4: 5929 resume after hidden same-turn rollover resets seg1 text, accepts lower block_seq & preserves turn startedAtMs',
      () async {
        const int convId = 702;
        const int botId = 16;
        const int turnId = 9745;
        const int startMs = 1765000800000;

        final ChatNotifier chat = ChatNotifier(const ChatState.empty());
        final StreamTimelineNotifier timeline =
            StreamTimelineNotifier(const StreamTimelineState.empty());
        final PresenceNotifier presence =
            PresenceNotifier(const PresenceState.empty());
        addTearDown(() {
          chat.dispose();
          timeline.dispose();
          presence.dispose();
        });

        // Active seg1 (msg 1001, block_seq=5, text='seg1').
        final Map<String, Object?> seg1 = <String, Object?>{
          'conv_id': convId,
          'bot_id': botId,
          'turn_id': turnId,
          'turn_uid': 'tu_roll',
          'msg_id': 1001,
          'conv_seq': 20,
          'block_seq': 5,
          'kind': 'delta',
          'delta': 'seg1',
          'started_at_ms': startMs,
          'local_anchor_start': true,
          'has_authoritative_start': true,
        };
        chat.applyTurnStreamPush(seg1, nowMs: startMs + 2000);
        timeline.applyTurnStreamPush(seg1, nowMs: startMs + 2000);

        // Hidden rollover occurred -> 5929 returns same turn_id with msg_id=1002, lower block_seq=1, text='seg2'.
        final _ResumeRolloverRpc rpc = _ResumeRolloverRpc(<String, Object?>{
          'ok': true,
          'active_streams': <Map<String, Object?>>[
            <String, Object?>{
              'conv_id': convId,
              'bot_id': botId,
              'turn_id': turnId,
              'turn_uid': 'tu_roll',
              'msg_id': 1002,
              'conv_seq': 21,
              'block_seq': 1,
              'active': true,
              'phase': 'streaming',
              'text': 'seg2',
              'started_at_ms': startMs + 8000,
            },
          ],
        });

        await resumeActiveStreamsFromCore(
          rpc: rpc,
          chatNotifier: chat,
          presenceNotifier: presence,
          timelineNotifier: timeline,
          currentChatState: chat.state,
          convId: convId,
        );

        final ResumedStreamRecord? live = timeline.state.liveByConv[convId];
        expect(live, isNotNull);
        expect(live!.msgId, equals(1002));
        expect(live.blockSeq, equals(1));
        expect(live.text, equals('seg2'));
        expect(live.startedAtMs, equals(startMs));

        final TurnStreamSnapshot? snap = chat.state.streamsByConv[convId];
        expect(snap, isNotNull);
        expect(snap!.active, isTrue);
        expect(snap.msgId, equals(1002));
        expect(snap.content, equals('seg2'));
        expect(snap.content, isNot(contains('seg1')));
        expect(snap.blockSeq, equals(1));
        expect(snap.startedAtMs, equals(startMs));
        final ChatMessage msg1001 = chat.state.messagesByConv[convId]!
            .firstWhere((ChatMessage m) => m.msgId == 1001);
        expect(msg1001.isStreamingStatus, isFalse);
      },
    );
  });
}

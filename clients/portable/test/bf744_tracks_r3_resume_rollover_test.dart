import 'dart:async';

import 'package:flutter_test/flutter_test.dart';

import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:botflow_portable/shared/state/presence_state.dart';
import 'package:botflow_portable/shared/state/stream_handoff_state.dart';

class _ControlledResumeRpc implements PortableRpcClient {
  _ControlledResumeRpc(this.handler);

  final Future<Map<String, Object?>> Function(
    String method,
    Map<String, Object?> params,
  ) handler;

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
  }) =>
      handler(method, params);

  @override
  Future<Map<String, Object?>> callSensitive(
    int linkId,
    String method,
    Map<String, Object?> params,
  ) async =>
      const <String, Object?>{'ok': true};
}

void main() {
  group('BF-744 Track S R3: 5929 cleared-segment (0,0,empty) rollover & stale/OOO guards', () {
    const int convId = 811;
    const int botId = 21;
    const int turnId = 9811;
    const int startMs = 1765001000000;

    Map<String, Object?> seedSeg1Payload({
      int msgId = 1001,
      int convSeq = 20,
      int blockSeq = 3,
      String delta = 'old progress',
    }) =>
        <String, Object?>{
          'conv_id': convId,
          'bot_id': botId,
          'turn_id': turnId,
          'turn_uid': 'tu_r3',
          'msg_id': msgId,
          'conv_seq': convSeq,
          'block_seq': blockSeq,
          'kind': 'delta',
          'delta': delta,
          'started_at_ms': startMs,
          'local_anchor_start': true,
          'has_authoritative_start': true,
        };

    Map<String, Object?> clearedResumeResp({int? startedAtMs}) =>
        <String, Object?>{
          'ok': true,
          'active_streams': <Map<String, Object?>>[
            <String, Object?>{
              'conv_id': convId,
              'bot_id': botId,
              'turn_id': turnId,
              'turn_uid': 'tu_r3',
              'msg_id': 0,
              'conv_seq': 0,
              'block_seq': 0,
              'active': true,
              'phase': 'thinking',
              'text': '',
              'thinking': '',
              'blocks': const <Object?>[],
              'started_at_ms': startedAtMs ?? (startMs + 9000),
            },
          ],
        };

    test(
      '(a) Hidden cleared reset (1001,20,seq3,"old progress") -> 5929 (0,0,empty) -> next delta "new" renders ONLY "new", clock preserved & 1001 finalized',
      () async {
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

        final Map<String, Object?> seg1 = seedSeg1Payload();
        chat.applyTurnStreamPush(seg1, nowMs: startMs + 2000);
        timeline.applyTurnStreamPush(seg1, nowMs: startMs + 2000);

        final _ControlledResumeRpc rpc =
            _ControlledResumeRpc((String _, Map<String, Object?> __) async {
          return clearedResumeResp();
        });

        // Omit currentChatState intentionally to verify liveStreamForConv lookup.
        await resumeActiveStreamsFromCore(
          rpc: rpc,
          chatNotifier: chat,
          presenceNotifier: presence,
          timelineNotifier: timeline,
          convId: convId,
        );

        final ResumedStreamRecord? liveAfter = timeline.state.liveByConv[convId];
        expect(liveAfter, isNotNull);
        expect(liveAfter!.msgId, equals(0));
        expect(liveAfter.convSeq, equals(0));
        expect(liveAfter.blockSeq, equals(0));
        expect(liveAfter.text, isEmpty);
        expect(liveAfter.startedAtMs, equals(startMs));

        final TurnStreamSnapshot? snapAfter = chat.state.streamsByConv[convId];
        expect(snapAfter, isNotNull);
        expect(snapAfter!.active, isTrue);
        expect(snapAfter.msgId, equals(0));
        expect(snapAfter.content, isEmpty);
        expect(snapAfter.startedAtMs, equals(startMs));
        expect(snapAfter.flushedMsgIds, contains(1001));
        final ChatMessage row1001 = chat.state.messagesByConv[convId]!
            .firstWhere((ChatMessage m) => m.msgId == 1001);
        expect(row1001.isStreamingStatus, isFalse);

        // Next delta "new" must render ONLY "new" (never "old progressnew").
        chat.applyTurnStreamPush(
          <String, Object?>{
            'conv_id': convId,
            'bot_id': botId,
            'turn_id': turnId,
            'turn_uid': 'tu_r3',
            'msg_id': 1002,
            'block_seq': 1,
            'kind': 'delta',
            'delta': 'new',
          },
          nowMs: startMs + 12000,
        );
        expect(chat.state.streamsByConv[convId]?.msgId, equals(1002));
        expect(chat.state.streamsByConv[convId]?.content, equals('new'));
        expect(chat.state.streamsByConv[convId]?.startedAtMs, equals(startMs));
      },
    );

    test(
      '(b) Hidden cleared reset + late msg_created for 1001 (with AND without card_json.segment) preserves active live stream & clock',
      () async {
        for (final bool includeSegmentCard in <bool>[true, false]) {
          final ChatNotifier chat = ChatNotifier(const ChatState.empty());
          final StreamTimelineNotifier timeline =
              StreamTimelineNotifier(const StreamTimelineState.empty());
          final PresenceNotifier presence =
              PresenceNotifier(const PresenceState.empty());

          final Map<String, Object?> seg1 = seedSeg1Payload();
          chat.applyTurnStreamPush(seg1, nowMs: startMs + 2000);
          timeline.applyTurnStreamPush(seg1, nowMs: startMs + 2000);

          final _ControlledResumeRpc rpc = _ControlledResumeRpc(
            (String _, Map<String, Object?> __) async => clearedResumeResp(),
          );
          await resumeActiveStreamsFromCore(
            rpc: rpc,
            chatNotifier: chat,
            presenceNotifier: presence,
            timelineNotifier: timeline,
            currentChatState: chat.state,
            convId: convId,
          );

          chat.applyMessagePush(<String, Object?>{
            'event': 'msg_created',
            'conv_id': convId,
            'msg_id': 1001,
            'conv_seq': 20,
            'sender_type': 'bot',
            'sender_bot_id': botId,
            'turn_id': turnId,
            'status': 'done',
            if (includeSegmentCard) 'card_json': '{"segment":true}',
            'body_text': 'old progress',
          });

          final TurnStreamSnapshot? snap = chat.state.streamsByConv[convId];
          expect(
            snap?.active,
            isTrue,
            reason: 'includeSegmentCard=$includeSegmentCard must keep stream active',
          );
          expect(snap?.startedAtMs, equals(startMs));

          chat.dispose();
          timeline.dispose();
          presence.dispose();
        }
      },
    );

    test(
      '(c) Stale in-flight 5929 (0,0,empty) resolving AFTER live pushes arrived during await leaves live text & msgId=1001 untouched',
      () async {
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

        final Map<String, Object?> initialSeg = seedSeg1Payload(
          blockSeq: 1,
          delta: 'initial',
        );
        chat.applyTurnStreamPush(initialSeg, nowMs: startMs + 1000);
        timeline.applyTurnStreamPush(initialSeg, nowMs: startMs + 1000);

        final Completer<Map<String, Object?>> rpcGate =
            Completer<Map<String, Object?>>();
        final _ControlledResumeRpc rpc = _ControlledResumeRpc(
          (String _, Map<String, Object?> __) => rpcGate.future,
        );

        final Future<List<ResumedStreamRecord>> resumeFuture =
            resumeActiveStreamsFromCore(
          rpc: rpc,
          chatNotifier: chat,
          presenceNotifier: presence,
          timelineNotifier: timeline,
          currentChatState: chat.state,
          convId: convId,
        );

        // Live pushes arrive while 5929 RPC is in flight.
        final Map<String, Object?> liveDelta = <String, Object?>{
          'conv_id': convId,
          'bot_id': botId,
          'turn_id': turnId,
          'turn_uid': 'tu_r3',
          'msg_id': 1001,
          'conv_seq': 20,
          'block_seq': 2,
          'kind': 'delta',
          'delta': ' live text',
        };
        chat.applyTurnStreamPush(liveDelta, nowMs: startMs + 3000);
        timeline.applyTurnStreamPush(liveDelta, nowMs: startMs + 3000);
        chat.flushPendingStreamDeltas(convId);
        timeline.flushPendingDeltas(convId);

        // Stale pre-push 5929 (0,0,empty) resolves late.
        rpcGate.complete(clearedResumeResp());
        await resumeFuture;

        expect(chat.state.streamsByConv[convId]?.msgId, equals(1001));
        expect(
          chat.state.streamsByConv[convId]?.content,
          equals('initial live text'),
        );
        expect(chat.state.streamsByConv[convId]?.startedAtMs, equals(startMs));
        expect(timeline.state.liveByConv[convId]?.msgId, equals(1001));
        expect(
          timeline.state.liveByConv[convId]?.text,
          equals('initial live text'),
        );
      },
    );

    test(
      '(d) Out-of-order overlapping 5929 responses: slow older request resolving after newer request is dropped',
      () async {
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

        final Completer<Map<String, Object?>> olderGate =
            Completer<Map<String, Object?>>();
        final Completer<Map<String, Object?>> newerGate =
            Completer<Map<String, Object?>>();
        int callIdx = 0;
        final _ControlledResumeRpc rpc = _ControlledResumeRpc(
          (String _, Map<String, Object?> __) {
            callIdx += 1;
            return callIdx == 1 ? olderGate.future : newerGate.future;
          },
        );

        final Future<List<ResumedStreamRecord>> olderFuture =
            resumeActiveStreamsFromCore(
          rpc: rpc,
          chatNotifier: chat,
          presenceNotifier: presence,
          timelineNotifier: timeline,
          convId: convId,
        );
        final Future<List<ResumedStreamRecord>> newerFuture =
            resumeActiveStreamsFromCore(
          rpc: rpc,
          chatNotifier: chat,
          presenceNotifier: presence,
          timelineNotifier: timeline,
          convId: convId,
        );

        // Newer request resolves first with fresh msg 1002 & "fresh reply".
        newerGate.complete(<String, Object?>{
          'ok': true,
          'active_streams': <Map<String, Object?>>[
            <String, Object?>{
              'conv_id': convId,
              'bot_id': botId,
              'turn_id': turnId,
              'turn_uid': 'tu_r3',
              'msg_id': 1002,
              'conv_seq': 21,
              'block_seq': 2,
              'active': true,
              'phase': 'streaming',
              'text': 'fresh reply',
              'started_at_ms': startMs,
            },
          ],
        });
        await newerFuture;

        // Slower older request resolves afterward with stale cleared (0,0,empty).
        olderGate.complete(clearedResumeResp());
        final List<ResumedStreamRecord> staleApplied = await olderFuture;

        expect(staleApplied, isEmpty);
        expect(chat.state.streamsByConv[convId]?.msgId, equals(1002));
        expect(chat.state.streamsByConv[convId]?.content, equals('fresh reply'));
        expect(timeline.state.liveByConv[convId]?.msgId, equals(1002));
        expect(timeline.state.liveByConv[convId]?.text, equals('fresh reply'));
      },
    );

    test(
      '(e) Stale in-flight 5929 & direct applyResumeResponse returning older seg1 (1001,20) after live rollover to seg2 (1002,21) are dropped without rolling backwards',
      () async {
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

        // Start on seg1 (1001, convSeq=20).
        final Map<String, Object?> seg1 = seedSeg1Payload(
          msgId: 1001,
          convSeq: 20,
          blockSeq: 3,
          delta: 'old',
        );
        chat.applyTurnStreamPush(seg1, nowMs: startMs + 1000);
        timeline.applyTurnStreamPush(seg1, nowMs: startMs + 1000);

        final Completer<Map<String, Object?>> rpcGate =
            Completer<Map<String, Object?>>();
        final _ControlledResumeRpc rpc = _ControlledResumeRpc(
          (String _, Map<String, Object?> __) => rpcGate.future,
        );

        // Fire 5929 while still on seg1 (1001, 20).
        final Future<List<ResumedStreamRecord>> staleFuture =
            resumeActiveStreamsFromCore(
          rpc: rpc,
          chatNotifier: chat,
          presenceNotifier: presence,
          timelineNotifier: timeline,
          currentChatState: chat.state,
          convId: convId,
        );

        // While 5929 is in flight, live pushes roll local state forward to seg2 (1002, 21).
        final Map<String, Object?> resetPayload = <String, Object?>{
          'conv_id': convId,
          'bot_id': botId,
          'turn_id': turnId,
          'turn_uid': 'tu_r3',
          'kind': 'turn_segment_reset',
          'flushed_msg_id': 1001,
          'next_msg_id': 1002,
        };
        final Map<String, Object?> seg2Delta = <String, Object?>{
          'conv_id': convId,
          'bot_id': botId,
          'turn_id': turnId,
          'turn_uid': 'tu_r3',
          'msg_id': 1002,
          'conv_seq': 21,
          'block_seq': 1,
          'kind': 'delta',
          'delta': 'seg2 live',
        };
        chat.applyTurnStreamPush(resetPayload, nowMs: startMs + 3000);
        timeline.applyTurnStreamPush(resetPayload, nowMs: startMs + 3000);
        chat.applyTurnStreamPush(seg2Delta, nowMs: startMs + 3500);
        timeline.applyTurnStreamPush(seg2Delta, nowMs: startMs + 3500);
        chat.flushPendingStreamDeltas(convId);
        timeline.flushPendingDeltas(convId);

        final Map<String, Object?> staleSeg1Resp = <String, Object?>{
          'ok': true,
          'active_streams': <Map<String, Object?>>[
            <String, Object?>{
              'conv_id': convId,
              'bot_id': botId,
              'turn_id': turnId,
              'turn_uid': 'tu_r3',
              'msg_id': 1001,
              'conv_seq': 20,
              'block_seq': 5,
              'active': true,
              'phase': 'streaming',
              'text': 'old',
              'started_at_ms': startMs,
            },
          ],
        };

        // 1) In-flight stale 5929 returns older (1001, 20) -> MUST be dropped.
        rpcGate.complete(staleSeg1Resp);
        final List<ResumedStreamRecord> inFlightApplied = await staleFuture;
        expect(inFlightApplied, isEmpty);
        expect(chat.state.streamsByConv[convId]?.msgId, equals(1002));
        expect(chat.state.streamsByConv[convId]?.content, equals('seg2 live'));
        expect(timeline.state.liveByConv[convId]?.msgId, equals(1002));
        expect(timeline.state.liveByConv[convId]?.text, equals('seg2 live'));

        // 2) Direct applyResumeResponse with older (1001, 20, higher block_seq=5) -> MUST NOT roll backward.
        final List<ResumedStreamRecord> directApplied =
            timeline.applyResumeResponse(staleSeg1Resp);
        expect(directApplied, isEmpty);
        expect(timeline.state.liveByConv[convId]?.msgId, equals(1002));
        expect(timeline.state.liveByConv[convId]?.text, equals('seg2 live'));
      },
    );
  });
}

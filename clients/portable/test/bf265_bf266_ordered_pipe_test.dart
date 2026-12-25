import 'package:botflow_portable/shared/proto/primary_connector.dart';
import 'package:botflow_portable/shared/state/chat_state.dart';
import 'package:flutter_test/flutter_test.dart';

class _FakeChatRpc implements PortableRpcClient {
  final List<Map<String, Object?>> calls = <Map<String, Object?>>[];
  int nextMsgId = 900;
  int nextSeq = 10;
  bool nextSendQueued = false;

  @override
  Future<Map<String, Object?>> call(
    String method,
    Map<String, Object?> params, {
    int? linkId,
    int timeoutMs = 8000,
  }) async {
    calls.add(<String, Object?>{'method': method, 'params': params});
    if (method == 'chat.msg.send') {
      final int mid = nextMsgId++;
      final int seq = nextSeq++;
      return <String, Object?>{
        'ok': true,
        'msg_id': mid,
        'conv_seq': seq,
        'turn_id': nextSendQueued ? 0 : 77,
        'queue_state': nextSendQueued ? 'QUEUED' : 'DISPATCHED',
      };
    }
    if (method == 'chat.msg.withdraw') {
      return <String, Object?>{'ok': true};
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

void main() {
  group('BF-266 Unified Ordered Pipe & BF-623 Single-Source (Portable)', () {
    test('sorts strictly by convSeq ASC, keeps unsequenced after sequenced, excludes WITHDRAWN, and handles msg_dispatched atomically', () async {
      final _FakeChatRpc rpc = _FakeChatRpc();
      final ChatNotifier notifier = ChatNotifier(const ChatState.empty(), rpc: rpc);
      const int convId = 401;

      notifier.upsertMessage(
        const ChatMessage(
          convId: convId,
          convSeq: 0,
          msgId: 0,
          clientMsgId: 'opt_tail',
          senderName: '我',
          isUser: true,
          content: 'optimistic',
          createdAtMs: 1,
        ),
      );
      notifier.applyMessagePush(<String, Object?>{
        'event': 'msg_created',
        'conv_id': convId,
        'msg_id': 202,
        'conv_seq': 2,
        'sender_type': 'human',
        'client_msg_id': 'c2',
        'body_text': '排队 2',
        'queue_state': 'QUEUED',
        'created_ms': 100,
      });
      notifier.applyMessagePush(<String, Object?>{
        'event': 'msg_created',
        'conv_id': convId,
        'msg_id': 201,
        'conv_seq': 1,
        'sender_type': 'human',
        'client_msg_id': 'c1',
        'body_text': '排队 1',
        'queue_state': 'QUEUED',
        'created_ms': 9999,
      });
      notifier.applyMessagePush(<String, Object?>{
        'event': 'msg_created',
        'conv_id': convId,
        'msg_id': 203,
        'conv_seq': 3,
        'sender_type': 'human',
        'client_msg_id': 'c3',
        'body_text': '要撤回的消息',
        'queue_state': 'QUEUED',
        'created_ms': 200,
      });

      // BF-661: QUEUED messages stay exclusively in queuedFor until msg_dispatched
      // (zero double-render in main chat bubbles).
      expect(
        notifier.state.messagesFor(convId).map((ChatMessage m) => m.convSeq).toList(),
        equals(<int>[0]),
      );
      expect(
        notifier.state.queuedFor(convId).map((QueuedMessage q) => q.msgId).toList(),
        equals(<int>[201, 202, 203]),
      );

      // Withdraw msg 203 -> sends real msg_id to C11, restores text to draft, hides from messagesFor
      final bool wdOk = await notifier.withdrawQueuedMessage(
        convId: convId,
        queueId: 'msg_203',
      );
      expect(wdOk, isTrue);
      expect(rpc.calls.last['params'], containsPair('msg_id', 203));
      expect(notifier.state.draftFor(convId), contains('要撤回的消息'));
      expect(
        notifier.state.messagesFor(convId).any((ChatMessage m) => m.msgId == 203),
        isFalse,
      );
      expect(
        notifier.state.queuedFor(convId).map((QueuedMessage q) => q.msgId).toList(),
        equals(<int>[201, 202]),
      );

      // C11 msg_dispatched batch event atomically marks 201 & 202 as DISPATCHED with fedTurnId=88
      notifier.applyMessagePush(<String, Object?>{
        'event': 'msg_dispatched',
        'conv_id': convId,
        'bot_id': 11,
        'turn_id': 88,
        'fed_turn_id': 88,
        'fed_msg_ids': <int>[201, 202],
        'queue_state': 'DISPATCHED',
      });

      expect(notifier.state.queuedFor(convId), isEmpty);
      final List<ChatMessage> afterDisp = notifier.state.messagesFor(convId);
      expect(
        afterDisp.map((ChatMessage m) => m.convSeq).toList(),
        equals(<int>[1, 2, 0]),
      );
      expect(
        afterDisp.firstWhere((ChatMessage m) => m.msgId == 201).queueState,
        equals('DISPATCHED'),
      );
      expect(
        afterDisp.firstWhere((ChatMessage m) => m.msgId == 202).fedTurnId,
        equals(88),
      );
    });

    test('guards active live stream against stale older turn deltas', () {
      final ChatNotifier notifier = ChatNotifier(const ChatState.empty());
      const int convId = 402;
      notifier.applyTurnStreamPush(<String, Object?>{
        'kind': 'delta',
        'conv_id': convId,
        'bot_id': 5,
        'turn_id': 20,
        'delta': 'new turn output',
      });
      notifier.applyTurnStreamPush(<String, Object?>{
        'kind': 'delta',
        'conv_id': convId,
        'bot_id': 5,
        'turn_id': 19,
        'delta': 'stale old turn',
      });
      expect(notifier.state.streamFor(convId)?.turnId, equals(20));
      expect(notifier.state.streamFor(convId)?.content, equals('new turn output'));
    });

    test('BF-623 S-1: decouples queueState vs msgStatus, enforces terminal anti-regression, and updates pre-created msg_id in-place', () {
      expect(normalizeQueueState(null, 'streaming'), equals('SENT'));
      expect(normalizeMsgStatus('streaming'), equals('streaming'));
      expect(normalizeMsgStatus('cancelled'), equals('aborted'));
      expect(normalizeMsgStatus('interrupted'), equals('interrupted'));
      expect(normalizeMsgStatus('error'), equals('error'));
      expect(mergeMsgStatus('done', 'streaming'), equals('done'));
      expect(mergeMsgStatus('aborted', 'streaming'), equals('aborted'));
      expect(mergeMsgStatus('interrupted', 'streaming'), equals('interrupted'));
      expect(mergeMsgStatus('error', 'streaming'), equals('error'));
      expect(mergeMsgStatus('streaming', 'done'), equals('done'));

      final ChatNotifier notifier = ChatNotifier(const ChatState.empty());
      const int convId = 404;

      // 1. Pre-created streaming placeholder arrives via TOPIC_MSG
      notifier.applyMessagePush(<String, Object?>{
        'event': 'msg_created',
        'conv_id': convId,
        'msg_id': 910,
        'conv_seq': 5,
        'turn_id': 30,
        'sender_type': 'bot',
        'sender_bot_id': 11,
        'body_text': '',
        'status': 'streaming',
        'created_ms': 1000,
      });
      final ChatMessage created =
          notifier.state.messagesFor(convId).singleWhere((ChatMessage m) => m.msgId == 910);
      expect(created.msgStatus, equals('streaming'));
      expect(created.isStreamingStatus, isTrue);
      expect(created.queueState, equals('SENT'));

      // 2. Streaming deltas with msg_id update the SAME message in-place (0 duplicate entries)
      notifier.applyTurnStreamPush(<String, Object?>{
        'kind': 'delta',
        'conv_id': convId,
        'bot_id': 11,
        'turn_id': 30,
        'msg_id': 910,
        'conv_seq': 5,
        'delta': 'Hello ',
      }, nowMs: 1100);
      notifier.applyTurnStreamPush(<String, Object?>{
        'kind': 'delta',
        'conv_id': convId,
        'bot_id': 11,
        'turn_id': 30,
        'msg_id': 910,
        'conv_seq': 5,
        'delta': 'World',
      }, nowMs: 1200);
      notifier.flushPendingStreamDeltas(convId);

      expect(notifier.state.messagesFor(convId), hasLength(1));
      expect(notifier.state.messagesFor(convId).first.content, equals('Hello World'));
      expect(notifier.state.messagesFor(convId).first.msgStatus, equals('streaming'));

      // 3. Terminal done event finalizes in-place and clears live stream
      notifier.applyTurnStreamPush(<String, Object?>{
        'kind': 'done',
        'conv_id': convId,
        'bot_id': 11,
        'turn_id': 30,
        'msg_id': 910,
        'conv_seq': 5,
        'finished_at_ms': 1500,
      }, nowMs: 1500);

      expect(notifier.state.messagesFor(convId), hasLength(1));
      final ChatMessage finalized = notifier.state.messagesFor(convId).first;
      expect(finalized.msgStatus, equals('done'));
      expect(finalized.isStreamingStatus, isFalse);
      expect(finalized.finishedAtMs, equals(1500));
      expect(notifier.state.streamFor(convId), isNull);

      // 4. Out-of-order late streaming push NEVER regresses done back to streaming
      notifier.applyMessagePush(<String, Object?>{
        'event': 'msg_created',
        'conv_id': convId,
        'msg_id': 910,
        'conv_seq': 5,
        'turn_id': 30,
        'sender_type': 'bot',
        'body_text': 'Hello',
        'status': 'streaming',
      });
      expect(notifier.state.messagesFor(convId).first.msgStatus, equals('done'));
    });
  });
}

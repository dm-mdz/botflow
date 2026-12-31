import { afterEach, describe, expect, it } from 'vitest';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { chatStore } from '../bindings/chat.svelte';
import {
  mergeMsgLifecycleStatus,
  normalizeChatMessage,
  normalizeMsgLifecycleStatus,
  normalizeQueueState,
} from '../bindings/chat_normalizers';
import { applyDispatchedBatchToPipe, compareOrderedChatMessages, projectQueuedMessages } from '../bindings/chat_stream_merge';
import { draftsStore } from '../bindings/drafts.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { buildConvTimeline } from '../components/chat/chat_timeline_merge';
import { mockRpcTransport } from './test_harness';

describe('BF-266 Unified Ordered Message Pipe & BF-623 S-1 Single-Source Decoupling (Desktop)', () => {
  afterEach(() => {
    draftsStore.clearAll();
    streamStore.clearConv(8101);
    streamStore.clearConv(8102);
    chatStore.messagesByConv = {};
    chatStore.queuedByConv = {};
    mockRpcTransport(null);
  });

  it('BF-266: sorts strictly by convSeq ASC (ignoring createdAtMs) and keeps unsequenced items after sequenced items', () => {
    const items = [
      { id: 0, convSeq: 0, clientMsgId: 'opt-1', createdAtMs: 10 },
      { id: 12, convSeq: 3, clientMsgId: 'c3', createdAtMs: 100 },
      { id: 10, convSeq: 1, clientMsgId: 'c1', createdAtMs: 99999 },
      { id: 11, convSeq: 2, clientMsgId: 'c2', createdAtMs: 50 },
    ];
    const sorted = [...items].sort(compareOrderedChatMessages);
    expect(sorted.map((x) => x.convSeq)).toEqual([1, 2, 3, 0]);
  });

  it('BF-623 S-1: decouples queueState from msgStatus, locks key msg:<id> across streaming->done, and blocks terminal regression', () => {
    const convId = 8101;
    expect(normalizeQueueState('QUEUED', 'streaming')).toBe('QUEUED');
    expect(normalizeQueueState(undefined, 'streaming')).toBe('SENT');
    expect(normalizeMsgLifecycleStatus('streaming')).toBe('streaming');
    expect(normalizeMsgLifecycleStatus('aborted')).toBe('aborted');
    expect(normalizeMsgLifecycleStatus('interrupted')).toBe('interrupted');
    expect(normalizeMsgLifecycleStatus('error')).toBe('error');
    expect(mergeMsgLifecycleStatus('done', 'streaming')).toBe('done');
    expect(mergeMsgLifecycleStatus('aborted', 'streaming')).toBe('aborted');
    expect(mergeMsgLifecycleStatus('interrupted', 'streaming')).toBe('interrupted');
    expect(mergeMsgLifecycleStatus('error', 'streaming')).toBe('error');
    expect(mergeMsgLifecycleStatus('streaming', 'done')).toBe('done');

    chatStore.upsertMessage(
      normalizeChatMessage(
        { id: 101, conv_id: convId, conv_seq: 1, sender_type: 'human', body_text: '第一轮提问', queue_state: 'DISPATCHED', fed_turn_id: 50 },
        convId,
      ),
    );
    chatStore.upsertMessage(
      normalizeChatMessage(
        { id: 103, conv_id: convId, conv_seq: 2, sender_type: 'human', body_text: '已撤回消息', queue_state: 'WITHDRAWN' },
        convId,
      ),
    );
    chatStore.upsertMessage(
      normalizeChatMessage(
        { id: 105, conv_id: convId, conv_seq: 3, sender_type: 'bot', bot_id: 7, body_text: '', status: 'streaming', turn_id: 50 },
        convId,
      ),
    );

    streamStore.ingestStreamDelta({
      conv_id: convId,
      msg_id: 105,
      conv_seq: 3,
      turn_id: 50,
      bot_id: 7,
      kind: 'delta',
      delta: '正在回答第一轮…',
    });

    const duringStream = buildConvTimeline(chatStore.getMessages(convId), streamStore.get(convId));
    expect(duringStream.map((m) => m.id)).toEqual([101, 105]);
    expect(duringStream[1]?.key).toBe('msg:105');
    expect(duringStream[1]?.streaming).toBe(true);
    expect(duringStream[1]?.content).toBe('正在回答第一轮…');

    streamStore.ingestStreamDelta({
      conv_id: convId,
      msg_id: 105,
      conv_seq: 3,
      turn_id: 50,
      bot_id: 7,
      kind: 'done',
      elapsed_ms: 4200,
    });
    const afterDone = buildConvTimeline(chatStore.getMessages(convId), streamStore.get(convId));
    expect(afterDone.filter((m) => m.senderRole === 'assistant')).toHaveLength(1);
    const reply = afterDone.find((m) => m.id === 105);
    expect(reply?.key).toBe('msg:105');
    expect(reply?.elapsedMs).toBe(4200);
    expect(reply?.streaming).toBe(false);

    // Late out-of-order streaming frame must NOT regress terminal msgStatus back to streaming
    chatStore.upsertMessage(
      normalizeChatMessage({ id: 105, conv_id: convId, conv_seq: 3, status: 'streaming', body_text: '' }, convId),
    );
    expect(chatStore.getMessages(convId).find((m) => m.id === 105)?.msgStatus).toBe('done');
  });

  it('BF-266: preserves offline QUEUED status across RPC ack and transitions atomically on msg_dispatched push', async () => {
    const convId = 8102;
    chatStore.init();

    let capturedClientId = '';
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.send') {
        const body = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as {
          params?: { client_msg_id?: string; body_text?: string };
        };
        capturedClientId = body.params?.client_msg_id ?? '';
        const seq = 10;
        const mid = 510;
        await pushRouter.handleMessage({
          topic: TOPICS.TOPIC_MSG,
          seq: 110,
          payload: {
            event: 'msg_created',
            kind: 'msg_created',
            id: mid,
            msg_id: mid,
            conv_id: convId,
            conv_seq: seq,
            queue_state: 'QUEUED',
            fed_turn_id: 0,
            sender_type: 'human',
            client_msg_id: capturedClientId,
            body_text: body.params?.body_text ?? '',
            attachments_json: '[]',
          },
        });
        return {
          ok: true,
          result: {
            msg_id: mid,
            conv_seq: seq,
            turn_id: 0,
            dedup_hit: false,
            exec_device_offline: true,
          },
        };
      }
      return { ok: true, result: { ok: true } };
    });

    const m1 = await chatStore.sendMessage(convId, '离线暂存 A');
    expect(m1.queueState).toBe('QUEUED');
    expect(m1.status).toBe('QUEUED');
    expect(chatStore.getQueuedMessages(convId)).toHaveLength(1);

    chatStore.upsertMessage({
      id: 512,
      convId,
      convSeq: 12,
      clientMsgId: 'c-q2',
      senderRole: 'user',
      senderName: '我',
      content: '离线暂存 B',
      queueState: 'QUEUED',
      msgStatus: 'done',
      status: 'QUEUED',
      createdAtMs: 2000,
    });
    expect(chatStore.getQueuedMessages(convId).map((m) => m.id)).toEqual([m1.id, 512]);

    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_MSG,
      seq: 200,
      payload: {
        event: 'msg_dispatched',
        kind: 'msg_dispatched',
        conv_id: convId,
        bot_id: 9,
        turn_id: 61,
        fed_turn_id: 61,
        fed_count: 2,
        fed_msg_ids: [m1.id, 512],
        queue_state: 'DISPATCHED',
      },
    });

    expect(chatStore.getQueuedMessages(convId)).toHaveLength(0);
    const all = chatStore.getMessages(convId);
    expect(all.find((m) => m.id === m1.id)?.status).toBe('DISPATCHED');
    expect(all.find((m) => m.id === m1.id)?.fedTurnId).toBe(61);
    expect(all.find((m) => m.id === 512)?.status).toBe('DISPATCHED');
    expect(all.find((m) => m.id === 512)?.fedTurnId).toBe(61);

    // Stale older turn event (turn 60) must NOT corrupt newer active turn 61
    streamStore.ingestStreamDelta({
      conv_id: convId,
      msg_id: 610,
      conv_seq: 13,
      turn_id: 61,
      bot_id: 9,
      kind: 'delta',
      delta: 'Turn 61 live',
    });
    streamStore.ingestStreamDelta({
      conv_id: convId,
      msg_id: 600,
      conv_seq: 12,
      turn_id: 60,
      bot_id: 9,
      kind: 'delta',
      delta: 'STALE_TURN_60',
    });
    expect(streamStore.get(convId)?.turnId).toBe(61);
    expect(chatStore.getStreamingMessage(convId, 610, 61)?.content).toBe('Turn 61 live');

    const projected = projectQueuedMessages(applyDispatchedBatchToPipe(all, [], 0));
    expect(projected).toHaveLength(0);
  });
});

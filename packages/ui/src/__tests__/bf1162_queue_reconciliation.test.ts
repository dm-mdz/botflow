// @vitest-environment jsdom
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { chatStore, type ChatMessage } from '../bindings/chat.svelte';
import { mergeHistoryWithLiveStreamingInList, projectQueuedMessages } from '../bindings/chat_stream_merge';
import { mockRpcTransport, resetTestHarness } from './test_harness';

function makeQueuedUser(over: Partial<ChatMessage> & { id: number; convId: number; convSeq: number }): ChatMessage {
  return {
    senderRole: 'user',
    senderName: '我',
    content: `queued-${over.id}`,
    status: 'QUEUED',
    queueState: 'QUEUED',
    canWithdraw: true,
    canPromote: true,
    execDeviceOffline: false,
    msgStatus: 'done',
    createdAtMs: 1_700_000_000_000 + over.convSeq * 1000,
    ...over,
  };
}

function makeAsst(over: Partial<ChatMessage> & { id: number; convId: number; convSeq: number }): ChatMessage {
  return {
    senderRole: 'assistant',
    senderBotId: 42,
    senderName: 'Bot',
    content: `reply-${over.id}`,
    status: 'SENT',
    queueState: 'SENT',
    msgStatus: 'done',
    createdAtMs: 1_700_000_000_000 + over.convSeq * 1000,
    ...over,
  };
}

describe('BF-1162 FE: Deterministic Queue Chip Reconciliation', () => {
  const CONV_ID = 116201;

  beforeEach(() => {
    resetTestHarness();
    chatStore.conversations = [];
    chatStore.messagesByConv = {};
    chatStore.queuedByConv = {};
  });

  afterEach(() => {
    mockRpcTransport(null);
    chatStore.messagesByConv = {};
    chatStore.queuedByConv = {};
    vi.restoreAllMocks();
  });

  it('msg_dispatched accepts fed_msg_ids, msg_ids, dispatched_msg_ids, single msg_id, [first_msg_id..last_msg_id] range, client_msg_ids, and fed_turn_id/uid', () => {
    const q1 = makeQueuedUser({ id: 101, convId: CONV_ID, convSeq: 1 });
    const q2 = makeQueuedUser({ id: 102, convId: CONV_ID, convSeq: 2 });
    const q3 = makeQueuedUser({ id: 103, convId: CONV_ID, convSeq: 3 });
    const q4 = makeQueuedUser({ id: 104, convId: CONV_ID, convSeq: 4 });
    const q5 = makeQueuedUser({ id: 105, convId: CONV_ID, convSeq: 5 });
    const q6 = makeQueuedUser({ id: 106, convId: CONV_ID, convSeq: 6 });
    const q7 = makeQueuedUser({ id: 107, convId: CONV_ID, convSeq: 7, clientMsgId: 'cm-q7' });
    const q8 = makeQueuedUser({ id: 108, convId: CONV_ID, convSeq: 8, fedTurnId: 88 });
    chatStore.setConvMessagesBatch([{ convId: CONV_ID, list: [q1, q2, q3, q4, q5, q6, q7, q8] }]);
    expect(chatStore.getQueuedMessages(CONV_ID).map((m) => m.id)).toEqual([101, 102, 103, 104, 105, 106, 107, 108]);

    // 1) fed_msg_ids
    chatStore.ingestMessagePush({ event: 'msg_dispatched', conv_id: CONV_ID, fed_msg_ids: [101], fed_turn_id: 71 });
    expect(chatStore.getQueuedMessages(CONV_ID).map((m) => m.id)).not.toContain(101);

    // 2) [first_msg_id..last_msg_id] range (exact bf_biz_chat_msg_pipe.c:755 wire schema even when fed_msg_ids is empty!)
    chatStore.ingestMessagePush({ event: 'msg_dispatched', conv_id: CONV_ID, fed_msg_ids: [], first_msg_id: 102, last_msg_id: 103, turn_id: 72 });
    expect(chatStore.getQueuedMessages(CONV_ID).map((m) => m.id)).not.toContain(102);
    expect(chatStore.getQueuedMessages(CONV_ID).map((m) => m.id)).not.toContain(103);

    // 3) msg_ids & dispatched_msg_ids & single msg_id & client_msg_ids & fed_turn_id
    chatStore.ingestMessagePush({ event: 'msg_dispatched', conv_id: CONV_ID, msg_ids: [104], turn_id: 73 });
    chatStore.ingestMessagePush({ event: 'msg_dispatched', conv_id: CONV_ID, dispatched_msg_ids: [105], turn_id: 74 });
    chatStore.ingestMessagePush({ event: 'msg_dispatched', conv_id: CONV_ID, msg_id: 106, turn_id: 75 });
    chatStore.ingestMessagePush({ event: 'msg_dispatched', conv_id: CONV_ID, client_msg_ids: ['cm-q7'], turn_id: 76 });
    chatStore.ingestMessagePush({ event: 'msg_dispatched', conv_id: CONV_ID, fed_turn_id: 88 });

    expect(chatStore.getQueuedMessages(CONV_ID)).toEqual([]);
    for (const id of [101, 102, 103, 104, 105, 106, 107, 108]) {
      const row = chatStore.getMessages(CONV_ID).find((m) => m.id === id)!;
      expect(row.queueState).toBe('DISPATCHED');
      expect(row.canWithdraw).toBe(false);
      expect(row.canPromote).toBe(false);
    }
  });

  it('chat.msg.history authoritative res.queued=[] clears stale non-offline QUEUED chips while preserving offline queued messages', async () => {
    const staleOnline = makeQueuedUser({ id: 201, convId: CONV_ID, convSeq: 2, execDeviceOffline: false });
    const offlineQueued = makeQueuedUser({ id: 202, convId: CONV_ID, convSeq: 3, execDeviceOffline: true });
    chatStore.setConvMessagesBatch([{ convId: CONV_ID, list: [staleOnline, offlineQueued] }]);
    expect(chatStore.getQueuedMessages(CONV_ID).map((m) => m.id)).toEqual([201, 202]);

    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.history') {
        return {
          ok: true,
          result: {
            items: [
              { id: 201, conv_id: CONV_ID, conv_seq: 2, sender_role: 'user', sender_name: '我', content: 'queued-201', queue_state: 'QUEUED', status: 'QUEUED', exec_device_offline: false, created_at_ms: staleOnline.createdAtMs },
              { id: 202, conv_id: CONV_ID, conv_seq: 3, sender_role: 'user', sender_name: '我', content: 'queued-202', queue_state: 'QUEUED', status: 'QUEUED', exec_device_offline: true, created_at_ms: offlineQueued.createdAtMs },
            ],
            queued: [],
            has_more: false,
          },
        };
      }
      return { ok: true, result: {} };
    });

    await chatStore.loadHistory(CONV_ID);
    expect(chatStore.getQueuedMessages(CONV_ID).map((m) => m.id)).toEqual([202]);
    const row201 = chatStore.getMessages(CONV_ID).find((m) => m.id === 201)!;
    expect(row201.queueState).toBe('DISPATCHED');
    expect(row201.canWithdraw).toBe(false);
    expect(row201.canPromote).toBe(false);
    const row202 = chatStore.getMessages(CONV_ID).find((m) => m.id === 202)!;
    expect(row202.queueState).toBe('QUEUED');
    expect(row202.execDeviceOffline).toBe(true);
  });

  it('QA R2 P0-1 negative+positive: authoritative-only reconciliation — NEVER wipes legitimately QUEUED Msg B on Turn 1 reply, error/cancelled reply, or subbot_reply', () => {
    const msgA = makeQueuedUser({ id: 301, convId: CONV_ID, convSeq: 1, execDeviceOffline: false });
    const msgB = makeQueuedUser({ id: 302, convId: CONV_ID, convSeq: 2, execDeviceOffline: false });
    const msgOffline = makeQueuedUser({ id: 303, convId: CONV_ID, convSeq: 2, execDeviceOffline: true });
    chatStore.setConvMessagesBatch([{ convId: CONV_ID, list: [msgA, msgB, msgOffline] }]);

    // (i) Turn 1's done reply (convSeq=3, fedMsgIds=[301]) flips Msg A -> DISPATCHED, while Msg B (convSeq=2 < 3) STAYS QUEUED!
    chatStore.upsertMessage(makeAsst({ id: 304, convId: CONV_ID, convSeq: 3, msgStatus: 'done', fedMsgIds: [301], content: 'Turn 1 answered A' }));
    expect(chatStore.getMessages(CONV_ID).find((m) => m.id === 301)?.queueState).toBe('DISPATCHED');
    expect(chatStore.getQueuedMessages(CONV_ID).map((m) => m.id)).toEqual([302, 303]);

    // (i-b) Error / cancelled / interrupted / aborted assistant replies at higher convSeq MUST NOT wipe Msg B (even with fedMsgIds!)
    chatStore.upsertMessage(makeAsst({ id: 305, convId: CONV_ID, convSeq: 4, msgStatus: 'error', fedMsgIds: [302], errorMessage: 'boom' }));
    chatStore.upsertMessage(makeAsst({ id: 306, convId: CONV_ID, convSeq: 5, msgStatus: 'aborted', cancelled: true, fedMsgIds: [302] }));
    chatStore.upsertMessage(makeAsst({ id: 307, convId: CONV_ID, convSeq: 6, msgStatus: 'interrupted', fedMsgIds: [302] }));
    expect(chatStore.getQueuedMessages(CONV_ID).map((m) => m.id)).toEqual([302, 303]);

    // (ii) subbot_reply arriving in dm_human at higher convSeq MUST NOT wipe Msg B!
    chatStore.upsertMessage(makeAsst({ id: 308, convId: CONV_ID, convSeq: 7, msgStatus: 'done', msgKind: 'subbot_reply', fedMsgIds: [302], content: '[子Bot回复 @worker] ok' }));
    expect(chatStore.getQueuedMessages(CONV_ID).map((m) => m.id)).toEqual([302, 303]);

    // (iii-a) Done assistant with fedMsgRange clears Msg B authoritatively while offline msg stays QUEUED
    chatStore.upsertMessage(makeAsst({ id: 309, convId: CONV_ID, convSeq: 8, msgStatus: 'done', fedMsgRange: { firstId: 302, lastId: 302, count: 1 }, content: 'Turn 2 answered B' }));
    expect(chatStore.getMessages(CONV_ID).find((m) => m.id === 302)?.queueState).toBe('DISPATCHED');
    expect(chatStore.getQueuedMessages(CONV_ID).map((m) => m.id)).toEqual([303]);

    // (iii-b) User message carrying fedTurnId > 0 flips to DISPATCHED; mergeHistoryWithLiveStreamingInList with authoritative serverQueuedIds=[402] clears 401 & keeps 402
    const m400 = makeQueuedUser({ id: 400, convId: CONV_ID, convSeq: 9, fedTurnId: 99 });
    const m401 = makeQueuedUser({ id: 401, convId: CONV_ID, convSeq: 10 });
    const m402 = makeQueuedUser({ id: 402, convId: CONV_ID, convSeq: 11 });
    const merged = mergeHistoryWithLiveStreamingInList([m400, m401, m402], [m400, m401, m402], null, new Set([402]));
    expect(projectQueuedMessages(merged).map((m) => m.id)).toEqual([402]);
    expect(merged.find((m) => m.id === 400)?.queueState).toBe('DISPATCHED');
    expect(merged.find((m) => m.id === 401)?.queueState).toBe('DISPATCHED');
  });
});

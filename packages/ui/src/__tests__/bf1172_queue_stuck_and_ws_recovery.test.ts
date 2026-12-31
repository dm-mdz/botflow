// @vitest-environment jsdom
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { BF_ERRORS } from '@botflow/core/protocol';
import { chatStore, type ChatMessage } from '../bindings/chat.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { rpcClient } from '../rpc/client';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { mockRpcTransport, resetTestHarness } from './test_harness';

class FakeWs {
  static OPEN = 1;
  static CONNECTING = 0;
  static CLOSING = 2;
  static CLOSED = 3;
  static instances: FakeWs[] = [];

  readyState = FakeWs.OPEN;
  sent: string[] = [];
  closed = false;
  onopen: (() => void) | null = null;
  onmessage: ((ev: { data: string }) => void) | null = null;
  onclose: ((ev: { code?: number }) => void) | null = null;
  onerror: ((ev?: unknown) => void) | null = null;

  constructor(_url: string) {
    FakeWs.instances.push(this);
  }
  send(data: string): void {
    this.sent.push(data);
  }
  close(): void {
    this.closed = true;
    this.readyState = FakeWs.CLOSED;
  }
  lastHello(): { id: number; method: string; params: Record<string, unknown> } {
    const frames = this.sent.map((s) => JSON.parse(s) as { id: number; method: string; params: Record<string, unknown> });
    const h = frames.find((f) => f.method === 'dm.hello');
    expect(h).toBeDefined();
    return h!;
  }
}

async function flushMicrotasks(): Promise<void> {
  for (let i = 0; i < 25; i += 1) await Promise.resolve();
}

function makeQueued(over: Partial<ChatMessage> & { id: number; convId: number; convSeq: number }): ChatMessage {
  return {
    senderRole: 'user',
    senderName: '我',
    content: `B12B_Q${over.id}`,
    status: 'QUEUED',
    queueState: 'QUEUED',
    canWithdraw: true,
    canPromote: true,
    execDeviceOffline: false,
    msgStatus: 'done',
    createdAtMs: 1_760_000_000_000 + over.convSeq * 1000,
    ...over,
  };
}

describe('BF-1172 (P0, linked BF-1162): WS snapshotRecoveryPendingGen zero-deadlock, withdraw -207011 self-heal, & terminal-turn queue reconcile', () => {
  const CONV_ID = 117201;
  const origWs = globalThis.WebSocket;

  beforeEach(() => {
    vi.useFakeTimers();
    FakeWs.instances = [];
    (globalThis as unknown as { WebSocket: typeof WebSocket }).WebSocket = FakeWs as unknown as typeof WebSocket;
    resetTestHarness();
    pushRouter.stop();
    rpcClient.disconnectPush();
    rpcClient.setNeedSnapshotHandler(null);
    chatStore.resetForHostSwitch();
    streamStore.resetForHostSwitch();
  });

  afterEach(() => {
    pushRouter.stop();
    rpcClient.disconnectPush();
    rpcClient.setNeedSnapshotHandler(null);
    mockRpcTransport(null);
    (globalThis as unknown as { WebSocket: typeof WebSocket }).WebSocket = origWs;
    vi.useRealTimers();
    vi.restoreAllMocks();
  });

  it('Bug A1: need_snapshot arriving before setNeedSnapshotHandler registers runs immediately on registration and unblocks buffered TOPIC_MSG', async () => {
    pushRouter.start();
    const received: number[] = [];
    const offMsg = pushRouter.onTopic(TOPICS.TOPIC_MSG, (_p, raw) => { received.push(raw.seq ?? 0); });

    rpcClient.connectPush();
    const s1 = FakeWs.instances[0]!;
    s1.onopen?.();
    s1.onmessage?.({
      data: JSON.stringify({
        id: s1.lastHello().id,
        ok: true,
        result: { boot_id: 'boot-a1', server_push_seq: 100, need_snapshot: true, replayed: 0 },
      }),
    });
    expect(rpcClient.isRecoveryPending()).toBe(true);

    // Live TOPIC_MSG arrives while handler is not yet registered -> buffered, not dropped permanently
    s1.onmessage?.({ data: JSON.stringify({ topic: TOPICS.TOPIC_MSG, seq: 101, payload: { event: 'msg_dispatched', conv_id: CONV_ID, fed_msg_ids: [26] } }) });
    await flushMicrotasks();
    expect(received).toEqual([]);

    // Now handler registers late -> immediately executes recovery, commits 100, un-faults barrier, and drains seq 101!
    let handlerCalls = 0;
    const offHandler = rpcClient.setNeedSnapshotHandler(async () => { handlerCalls += 1; });
    await flushMicrotasks();

    expect(handlerCalls).toBe(1);
    expect(rpcClient.isRecoveryPending()).toBe(false);
    expect(pushRouter.isBarrierFaulted()).toBe(false);
    expect(received).toEqual([101]);
    expect(rpcClient.getPushCursor()).toEqual({ bootId: 'boot-a1', lastPushSeq: 101 });

    offHandler();
    offMsg();
  });

  it('Bug A2: transient needSnapshotHandler rejection retries with backoff (recovering buffered TOPIC_MSG), and persistent failure reconnects cleanly', async () => {
    pushRouter.start();
    const received: number[] = [];
    const offMsg = pushRouter.onTopic(TOPICS.TOPIC_MSG, (_p, raw) => { received.push(raw.seq ?? 0); });

    // 1) Transient failure -> retry #1 after 1000ms succeeds & drains buffered seq 201
    let attempts = 0;
    let offHandler = rpcClient.setNeedSnapshotHandler(async () => {
      attempts += 1;
      if (attempts === 1) throw new Error('transient host-switch error');
    });

    rpcClient.connectPush();
    const s1 = FakeWs.instances[0]!;
    s1.onopen?.();
    s1.onmessage?.({
      data: JSON.stringify({
        id: s1.lastHello().id,
        ok: true,
        result: { boot_id: 'boot-a2', server_push_seq: 200, need_snapshot: true, replayed: 0 },
      }),
    });
    s1.onmessage?.({ data: JSON.stringify({ topic: TOPICS.TOPIC_MSG, seq: 201, payload: { event: 'msg_dispatched', conv_id: CONV_ID, fed_msg_ids: [26, 27, 28] } }) });
    await flushMicrotasks();
    // Immediately after rejection #1, fence stays latched (preserving BF-833 R2.1 invariant)
    expect(attempts).toBe(1);
    expect(rpcClient.isRecoveryPending()).toBe(true);
    expect(received).toEqual([]);

    // After 1000ms backoff -> retry #1 runs and succeeds!
    vi.advanceTimersByTime(1000);
    await flushMicrotasks();
    expect(attempts).toBe(2);
    expect(rpcClient.isRecoveryPending()).toBe(false);
    expect(pushRouter.isBarrierFaulted()).toBe(false);
    expect(received).toEqual([201]);
    expect(rpcClient.getPushCursor()).toEqual({ bootId: 'boot-a2', lastPushSeq: 201 });
    offHandler();

    // 2) Persistent failure across all 3 retries -> closes wedged socket & reconnects fresh
    let failCount = 0;
    offHandler = rpcClient.setNeedSnapshotHandler(async () => {
      failCount += 1;
      throw new Error('persistent failure');
    });
    rpcClient.reconnectNow();
    const s2 = FakeWs.instances[1]!;
    s2.onopen?.();
    s2.onmessage?.({
      data: JSON.stringify({
        id: s2.lastHello().id,
        ok: true,
        result: { boot_id: 'boot-a2b', server_push_seq: 300, need_snapshot: true, replayed: 0 },
      }),
    });
    await flushMicrotasks();
    expect(failCount).toBe(1);
    for (const ms of [1000, 2000, 4000]) {
      vi.advanceTimersByTime(ms);
      await flushMicrotasks();
    }
    expect(failCount).toBe(4);
    expect(s2.closed).toBe(false);
    // Exhausted backoff fires reconnectNow() -> closes s2 and opens s3
    vi.advanceTimersByTime(4000);
    await flushMicrotasks();
    expect(s2.closed).toBe(true);
    expect(FakeWs.instances.length).toBe(3);

    offHandler();
    offMsg();
  });

  it('Bug A3: mid-flight cursorEpoch bump on same socket gen schedules recovery retry instead of wedging forever', async () => {
    pushRouter.start();
    let calls = 0;
    const offHandler = rpcClient.setNeedSnapshotHandler(async () => {
      calls += 1;
      if (calls === 1) {
        // Simulate mid-flight cursorEpoch drift on the same socketGen
        (rpcClient as unknown as { cursorEpoch: number }).cursorEpoch += 1;
      }
    });

    rpcClient.connectPush();
    const s1 = FakeWs.instances[0]!;
    s1.onopen?.();
    s1.onmessage?.({
      data: JSON.stringify({
        id: s1.lastHello().id,
        ok: true,
        result: { boot_id: 'boot-a3', server_push_seq: 400, need_snapshot: true, replayed: 0 },
      }),
    });
    await flushMicrotasks();
    expect(calls).toBe(1);
    expect(rpcClient.isRecoveryPending()).toBe(true);

    // Retry fires after 1000ms and commits cleanly!
    vi.advanceTimersByTime(1000);
    await flushMicrotasks();
    expect(calls).toBe(2);
    expect(rpcClient.isRecoveryPending()).toBe(false);
    expect(rpcClient.getPushCursor()).toEqual({ bootId: 'boot-a3', lastPushSeq: 400 });

    offHandler();
  });

  it('Bug B: withdrawQueuedMessage on -207011 (BF_CHAT_E_ALREADY_DISPATCHED) flips row to DISPATCHED and reconciles sibling pills via loadHistory while preserving offline queue', async () => {
    const q1 = makeQueued({ id: 26, convId: CONV_ID, convSeq: 1 });
    const q2 = makeQueued({ id: 27, convId: CONV_ID, convSeq: 2 });
    const q3 = makeQueued({ id: 28, convId: CONV_ID, convSeq: 3 });
    const qOff = makeQueued({ id: 29, convId: CONV_ID, convSeq: 4, execDeviceOffline: true });
    chatStore.setConvMessagesBatch([{ convId: CONV_ID, list: [q1, q2, q3, qOff] }]);
    expect(chatStore.getQueuedMessages(CONV_ID).map((m) => m.id)).toEqual([26, 27, 28, 29]);

    let historyCalls = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.withdraw') {
        return {
          ok: false,
          error: { code: BF_ERRORS.BF_CHAT_E_ALREADY_DISPATCHED ?? -207011, name: 'BF_CHAT_E_ALREADY_DISPATCHED', message: 'already dispatched' },
        };
      }
      if (req.method === 'chat.msg.history') {
        historyCalls += 1;
        return {
          ok: true,
          result: {
            items: [
              { id: 26, conv_id: CONV_ID, conv_seq: 1, sender_type: 'human', body_text: 'B12B_Q26', queue_state: 'DISPATCHED', status: 'done', can_withdraw: false, can_promote: false, created_ms: q1.createdAtMs },
              { id: 27, conv_id: CONV_ID, conv_seq: 2, sender_type: 'human', body_text: 'B12B_Q27', queue_state: 'QUEUED', exec_device_offline: false, created_ms: q2.createdAtMs },
              { id: 28, conv_id: CONV_ID, conv_seq: 3, sender_type: 'human', body_text: 'B12B_Q28', queue_state: 'QUEUED', exec_device_offline: false, created_ms: q3.createdAtMs },
              { id: 29, conv_id: CONV_ID, conv_seq: 4, sender_type: 'human', body_text: 'B12B_Q29', queue_state: 'QUEUED', exec_device_offline: true, created_ms: qOff.createdAtMs },
            ],
            queued: [],
            has_more: false,
          },
        };
      }
      return { ok: true, result: {} };
    });

    const ok = await chatStore.withdrawQueuedMessage(CONV_ID, q1);
    expect(ok).toBe(false);
    expect(chatStore.withdrawError).toBe('AI 已开始处理，无法撤回');
    await flushMicrotasks();

    expect(historyCalls).toBe(1);
    expect(chatStore.getQueuedMessages(CONV_ID).map((m) => m.id)).toEqual([29]);
    for (const id of [26, 27, 28]) {
      const row = chatStore.getMessages(CONV_ID).find((m) => m.id === id)!;
      expect(row.queueState).toBe('DISPATCHED');
      expect(row.canWithdraw).toBe(false);
      expect(row.canPromote).toBe(false);
    }
    expect(chatStore.getMessages(CONV_ID).find((m) => m.id === 29)?.execDeviceOffline).toBe(true);
  });

  it('Bug C: terminal turn (TOPIC_TURN_STREAM done / finishConv / msg_created) reconciles stuck non-offline QUEUED pills via coalesced loadHistory while ignoring offline-only & cancelled turns', async () => {
    const q1 = makeQueued({ id: 26, convId: CONV_ID, convSeq: 1 });
    const q2 = makeQueued({ id: 27, convId: CONV_ID, convSeq: 2 });
    const q3 = makeQueued({ id: 28, convId: CONV_ID, convSeq: 3 });
    const qOff = makeQueued({ id: 29, convId: CONV_ID, convSeq: 4, execDeviceOffline: true });
    chatStore.setConvMessagesBatch([{ convId: CONV_ID, list: [q1, q2, q3, qOff] }]);

    let historyCalls = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.history') {
        historyCalls += 1;
        return {
          ok: true,
          result: {
            items: [
              { id: 26, conv_id: CONV_ID, conv_seq: 1, sender_type: 'human', body_text: 'B12B_Q26', queue_state: 'QUEUED', exec_device_offline: false, created_ms: q1.createdAtMs },
              { id: 27, conv_id: CONV_ID, conv_seq: 2, sender_type: 'human', body_text: 'B12B_Q27', queue_state: 'QUEUED', exec_device_offline: false, created_ms: q2.createdAtMs },
              { id: 28, conv_id: CONV_ID, conv_seq: 3, sender_type: 'human', body_text: 'B12B_Q28', queue_state: 'QUEUED', exec_device_offline: false, created_ms: q3.createdAtMs },
              { id: 29, conv_id: CONV_ID, conv_seq: 4, sender_type: 'human', body_text: 'B12B_Q29', queue_state: 'QUEUED', exec_device_offline: true, created_ms: qOff.createdAtMs },
              { id: 30, conv_id: CONV_ID, conv_seq: 5, sender_type: 'bot', sender_bot_id: 77, body_text: 'Done!', status: 'done', created_ms: qOff.createdAtMs + 1000 },
            ],
            queued: [],
            has_more: false,
          },
        };
      }
      return { ok: true, result: {} };
    });

    // 1) Cancelled turn MUST NOT trigger queue reconcile
    streamStore.ensureStreamingStateForMsg(CONV_ID, 30, 10, 77, 5);
    streamStore.finishConv(CONV_ID, { cancelled: true });
    await flushMicrotasks();
    expect(historyCalls).toBe(0);
    expect(chatStore.getQueuedMessages(CONV_ID).map((m) => m.id)).toEqual([26, 27, 28, 29]);

    // 2) TOPIC_TURN_STREAM done (even with TOPIC_MSG blocked) triggers coalesced loadHistory reconcile!
    streamStore.ensureStreamingStateForMsg(CONV_ID, 30, 10, 77, 5);
    streamStore.ingestStreamDelta({ event: 'turn_snapshot', reason: 'terminal', kind: 'done', conv_id: CONV_ID, msg_id: 30, turn_id: 10, bot_id: 77 });
    // Immediate back-to-back msg_created terminal push coalesces (0 duplicate history calls)
    chatStore.ingestMessagePush({ event: 'msg_created', id: 30, conv_id: CONV_ID, conv_seq: 5, sender_type: 'bot', sender_bot_id: 77, body_text: 'Done!', status: 'done' });
    await flushMicrotasks();

    expect(historyCalls).toBe(1);
    expect(chatStore.getQueuedMessages(CONV_ID).map((m) => m.id)).toEqual([29]);

    // 3) Offline-only queued pill: subsequent terminal turn after cooldown triggers ZERO history calls and preserves qOff 100%
    vi.advanceTimersByTime(2000);
    streamStore.ensureStreamingStateForMsg(CONV_ID, 31, 11, 77, 6);
    streamStore.finishConv(CONV_ID, { finalMsgId: 31, turnId: 11, msgStatus: 'done' });
    await flushMicrotasks();
    expect(historyCalls).toBe(1);
    expect(chatStore.getQueuedMessages(CONV_ID).map((m) => m.id)).toEqual([29]);
  });
});

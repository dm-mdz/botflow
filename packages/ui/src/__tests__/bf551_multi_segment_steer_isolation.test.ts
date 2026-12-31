import { cleanup, render } from '@testing-library/svelte';
import { afterEach, describe, expect, it } from 'vitest';
import { chatStore } from '../bindings/chat.svelte';
import { normalizeChatMessage } from '../bindings/chat_normalizers';
import { resolveHistorySettlingAssistant } from '../bindings/chat_history';
import { upsertOrderedMessage } from '../bindings/chat_stream_merge';
import { streamStore, type TurnStreamState } from '../bindings/stream.svelte';
import { applyTurnSnapshotToState } from '../bindings/stream_event_apply';
import { buildConvTimeline } from '../components/chat/chat_timeline_merge';
import VirtualMessageList from '../components/chat/VirtualMessageList.svelte';

function assertUniqueKeys(timeline: readonly { key: string }[], label: string): void {
  const keys = timeline.map((x) => x.key);
  expect(new Set(keys).size, `duplicate key in ${label}: ${JSON.stringify(keys)}`).toBe(keys.length);
  for (const k of keys) {
    expect(k.trim().length, `empty key in ${label}`).toBeGreaterThan(0);
  }
}

function makeLiveStream(overrides: Partial<TurnStreamState> = {}): TurnStreamState {
  return {
    convId: 5510,
    turnId: 777,
    botId: 12,
    activeMsgId: 502,
    active: true,
    optimistic: false,
    plan: [],
    finalMsgId: 0,
    phase: 'streaming',
    phaseLabel: '',
    startedAtMs: 1000,
    finishedAtMs: 0,
    elapsedMs: 0,
    ttftMs: 0,
    tps: 0,
    cacheHitRate: 0,
    lastHeartbeatMs: 1000,
    aborted: false,
    cancelled: false,
    errorCode: '',
    errorMessage: '',
    contextUsed: 12000,
    contextSize: 200000,
    contextRatio: 0.06,
    inputTokens: 8000,
    outputTokens: 4000,
    cachedInputTokens: 0,
    costUsd: 0.02,
    ...overrides,
  };
}

describe('BF-551 & BF-623 S-1: Multi-segment steer natural isolation by precreated msg_id', () => {
  afterEach(() => {
    cleanup();
    for (const cid of [5510, 5511, 5512]) {
      streamStore.clearConv(cid);
    }
    chatStore.messagesByConv = {};
    chatStore.queuedByConv = {};
  });

  it('applySegmentResetToState clears plan/timing and binds next_msg_id while preserving context metrics', () => {
    const state = makeLiveStream({
      activeMsgId: 501,
      plan: [{ id: 'p-1', title: 'step 1', status: 'done' }],
      contextUsed: 32000,
      contextSize: 200000,
      contextRatio: 0.16,
    });

    const { next: updated } = applyTurnSnapshotToState(
      state,
      { event: 'turn_snapshot', reason: 'segment_reset', turn_id: state.turnId, flushed_msg_id: 501, next_msg_id: 502 },
      2000,
    );

    expect(updated.active).toBe(true);
    expect(updated.activeMsgId).toBe(502);
    expect(updated.plan).toEqual([]);
    expect(updated.startedAtMs).toBe(2000);
    expect(updated.contextUsed).toBe(32000);
    expect(updated.contextSize).toBe(200000);
    expect(updated.contextRatio).toBe(0.16);
  });

  it('isolates M1(id=501) and live M2(id=502) naturally by permanent msg_id with zero duplicate bubbles or key collisions', async () => {
    const convId = 5511;
    const botId = 12;
    const turnId = 777;

    const u1 = normalizeChatMessage({
      id: 401,
      conv_id: convId,
      conv_seq: 1,
      sender_type: 'human',
      body_text: '第一个问题',
      fed_turn_id: turnId,
      queue_state: 'DISPATCHED',
    });
    const u2 = normalizeChatMessage({
      id: 402,
      conv_id: convId,
      conv_seq: 2,
      sender_type: 'human',
      body_text: '立即插队第二个问题',
      fed_turn_id: turnId,
      card_json: '{"steered":true}',
      queue_state: 'DISPATCHED',
    });
    expect(u2.steered).toBe(true);

    // Step 1: Precreated M1 (id=501) streams segment 1
    chatStore.upsertMessage(u1);
    streamStore.ingestStreamDelta({
      conv_id: convId,
      msg_id: 501,
      conv_seq: 3,
      turn_id: turnId,
      bot_id: botId,
      kind: 'delta',
      delta: '第一段完整回复',
    });
    const frame1 = buildConvTimeline(chatStore.getMessages(convId), streamStore.get(convId));
    assertUniqueKeys(frame1, 'step1-m1-streaming');
    expect(frame1.find((m) => m.id === 501)?.key).toBe('msg:501');

    const view = render(VirtualMessageList, { items: frame1 });

    // Step 2: U2 arrives, M1 finishes as segment=true, M2 (id=502) precreates & streams segment 2
    chatStore.upsertMessage(u2);
    streamStore.ingestStreamDelta({
      conv_id: convId,
      turn_id: turnId,
      bot_id: botId,
      kind: 'turn_segment_reset',
      msg_id: 501,
      next_msg_id: 502,
    });
    streamStore.ingestStreamDelta({
      conv_id: convId,
      msg_id: 502,
      conv_seq: 4,
      turn_id: turnId,
      bot_id: botId,
      kind: 'delta',
      delta: '第二段完整回复',
    });

    const frame2 = buildConvTimeline(chatStore.getMessages(convId), streamStore.get(convId));
    assertUniqueKeys(frame2, 'step2-m1-done-m2-streaming');
    const assistants2 = frame2.filter((m) => m.senderRole === 'assistant');
    expect(assistants2).toHaveLength(2);
    expect(assistants2[0]).toMatchObject({ id: 501, key: 'msg:501', content: '第一段完整回复', streaming: false, isSegment: true });
    expect(assistants2[1]).toMatchObject({ id: 502, key: 'msg:502', content: '第二段完整回复', streaming: true });
    expect(resolveHistorySettlingAssistant(chatStore.getMessages(convId), streamStore.get(convId))).toBeUndefined();
    await view.rerender({ items: frame2 });

    // Step 3: Upsert M1 without card_json still preserves isSegment=true
    const upserted = upsertOrderedMessage(
      chatStore.getMessages(convId),
      normalizeChatMessage({ id: 501, conv_id: convId, conv_seq: 3, sender_type: 'bot', body_text: '第一段完整回复', turn_id: turnId }),
    );
    expect(upserted.merged.isSegment).toBe(true);

    // Step 4: M2 finishes in-place with permanent key msg:502
    streamStore.ingestStreamDelta({
      conv_id: convId,
      msg_id: 502,
      conv_seq: 4,
      turn_id: turnId,
      bot_id: botId,
      kind: 'done',
      elapsed_ms: 1500,
    });
    const frame3 = buildConvTimeline(chatStore.getMessages(convId), streamStore.get(convId));
    assertUniqueKeys(frame3, 'step3-m2-done');
    const assistants3 = frame3.filter((m) => m.senderRole === 'assistant');
    expect(assistants3).toHaveLength(2);
    expect(assistants3[0]?.key).toBe('msg:501');
    expect(assistants3[1]).toMatchObject({ id: 502, key: 'msg:502', streaming: false, content: '第二段完整回复' });
    await view.rerender({ items: frame3 });
  });
});

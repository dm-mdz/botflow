import { afterEach, describe, expect, it } from 'vitest';
import { mockRpcTransport } from '../../__tests__/test_harness';
import type { RpcTransportRequest } from '../../rpc/client';
import { chatStore } from '../chat.svelte';
import { resolveHistorySettlingAssistant } from '../chat_history';
import { mergeHistoryWithLiveStreamingInList } from '../chat_stream_merge';
import type { ChatMessage } from '../chat_types';
import { streamStore } from '../stream.svelte';
import { applyTurnSnapshotToState } from '../stream_event_apply';
import { createFreshTurnStreamState } from '../stream_turn_helpers';

function parseParams(req: RpcTransportRequest): Record<string, unknown> {
  if (!req.bodyBytes || req.bodyBytes.byteLength === 0) return {};
  try {
    const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as {
      params?: Record<string, unknown>;
    };
    return parsed.params ?? {};
  } catch {
    return {};
  }
}

describe('BF-638 P0-1 & P0-2: Hot/Cold stream separation & strict turn_uid settlement', () => {
  afterEach(() => {
    mockRpcTransport(null);
    for (const cid of [63801, 63802, 63803]) {
      streamStore.clearConv(cid);
    }
    chatStore.messagesByConv = {};
  });

  it('P0-2: hydrateConvTelemetry & ingestTurnMetric write strictly to telemetryByConv without spawning inactive byConv ghosts', () => {
    const convId = 63801;
    streamStore.hydrateConvTelemetry(convId, {
      turn_id: 10,
      turn_uid: 'turn_cold_10',
      bot_id: 5,
      used_tokens: 12_000,
      context_window: 200_000,
      context_source: 'authoritative',
      context_known: true,
    });

    expect(streamStore.getHot(convId)).toBeNull();
    expect(convId in streamStore.byConv).toBe(false);
    expect(streamStore.getTelemetry(convId)?.contextUsed).toBe(12_000);
    expect(streamStore.getContextRatio(convId)).toBeCloseTo(0.06, 4);

    streamStore.ingestTurnMetric({
      conv_id: convId,
      turn_id: 11,
      bot_id: 5,
      used_tokens: 24_000,
      context_window: 200_000,
    });
    expect(streamStore.getHot(convId)).toBeNull();
    expect(streamStore.getTelemetry(convId)?.contextUsed).toBe(24_000);
  });

  it('P0-2: applyTurnSnapshotToState allocates fresh TurnStreamState on new turn_uid (no turnId=0 reuse hack)', () => {
    const existing = createFreshTurnStreamState({
      convId: 63802,
      turnId: 0,
      turnUid: 'turn_A',
      botId: 5,
      active: true,
      phase: 'connecting',
      now: 1000,
    });
    const next = applyTurnSnapshotToState(
      existing,
      { conv_id: 63802, turn_id: 0, turn_uid: 'turn_B', bot_id: 5, event: 'turn_snapshot', reason: 'phase', phase: 'thinking' },
      2000,
    ).next;
    expect(next.turnUid).toBe('turn_B');
    expect(next.startedAtMs).toBe(2000);
  });

  it('P0-1: resolveHistorySettlingAssistant rejects pre-sync history wildcards and settles only on exact turn_uid non-segment terminal msg', () => {
    const activeTurn = createFreshTurnStreamState({
      convId: 63802,
      turnId: 0,
      turnUid: 'turn_live',
      botId: 5,
      active: true,
      phase: 'streaming',
      now: 1000,
    });
    const oldAssistant: ChatMessage = {
      id: 50,
      convId: 63802,
      convSeq: 2,
      senderRole: 'assistant',
      senderName: 'Bot',
      content: 'old reply',
      turnId: 10,
      turnUid: 'turn_old',
      queueState: 'SENT',
      msgStatus: 'done',
      status: 'SENT',
      createdAtMs: 500,
    };
    expect(resolveHistorySettlingAssistant([oldAssistant], activeTurn)).toBeUndefined();

    const segMsg: ChatMessage = {
      ...oldAssistant,
      id: 51,
      convSeq: 3,
      turnUid: 'turn_live',
      isSegment: true,
    };
    expect(resolveHistorySettlingAssistant([segMsg], activeTurn)).toBeUndefined();

    const finalMsg: ChatMessage = {
      ...oldAssistant,
      id: 52,
      convSeq: 4,
      turnUid: 'turn_live',
      isSegment: false,
    };
    expect(resolveHistorySettlingAssistant([oldAssistant, segMsg, finalMsg], activeTurn)?.id).toBe(52);
  });

  it('P0-1: mergeHistoryWithLiveStreamingInList rejects turnId<=0 wildcard across mismatched turnUid', () => {
    const livePlaceholder: ChatMessage = {
      id: 0,
      convId: 63802,
      convSeq: 0,
      clientMsgId: 'active-stream-63802',
      senderRole: 'assistant',
      senderName: 'Bot',
      content: 'live B',
      turnId: 0,
      turnUid: 'turn_B',
      queueState: 'SENT',
      msgStatus: 'streaming',
      status: 'SENT',
      createdAtMs: 2000,
    };
    const otherStreaming: ChatMessage = {
      id: 99,
      convId: 63802,
      convSeq: 5,
      senderRole: 'assistant',
      senderName: 'Bot',
      content: 'other A',
      turnId: 0,
      turnUid: 'turn_A',
      queueState: 'SENT',
      msgStatus: 'streaming',
      status: 'SENT',
      createdAtMs: 1000,
    };
    const merged = mergeHistoryWithLiveStreamingInList([livePlaceholder], [otherStreaming], {
      active: true,
      turnId: 0,
      turnUid: 'turn_B',
    });
    // Must NOT merge live B into other A when turnUid mismatches!
    expect(merged.find((m) => m.id === 99)?.content).toBe('other A');
  });

  it('P0-2: stopActiveTurn sends turn_uid + bot_uid on agent.turn.cancel (5380)', async () => {
    const convId = 63803;
    streamStore.ingestStreamDelta({
      conv_id: convId,
      turn_id: 88,
      turn_uid: 'turn_cancel_88',
      bot_id: 12,
      kind: 'phase',
      phase: 'thinking',
    });
    let cancelParams: Record<string, unknown> = {};
    mockRpcTransport(async (req) => {
      if (req.method === 'agent.turn.cancel') {
        cancelParams = parseParams(req);
      }
      return { ok: true, result: { ok: true } };
    });

    await chatStore.stopActiveTurn(convId, 12, 'bot_uid_12');
    expect(cancelParams.turn_uid).toBe('turn_cancel_88');
    expect(cancelParams.bot_uid).toBe('bot_uid_12');
    expect(cancelParams.turn_id).toBe(88);
  });
});

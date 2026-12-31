import { cleanup, render } from '@testing-library/svelte';
import { afterEach, describe, expect, it } from 'vitest';
import { ensureStreamingMessageInList, finalizeStreamingMsgInList, makeOptimisticStreamClientId, mergeHistoryWithLiveStreamingInList, upsertMessageAbsorbingPlaceholdersInList } from '../bindings/chat_stream_merge';
import type { ChatMessage } from '../bindings/chat_types';
import { applyStreamEvent, applyTurnSnapshotToState } from '../bindings/stream_event_apply';
import { createFreshTurnStreamState, getStreamMessageSink, registerStreamMessageSink, type StreamMessageSink } from '../bindings/stream_turn_helpers';
import type { TurnStreamState } from '../bindings/stream_types';
import { buildConvTimeline, toTimelineMsg } from '../components/chat/chat_timeline_merge';
import TurnProcessPanel from '../components/chat/TurnProcessPanel.svelte';

afterEach(() => {
  cleanup();
});

function makeUserMsg(convId: number, id: number, convSeq: number): ChatMessage {
  return {
    id,
    convId,
    convSeq,
    senderRole: 'user',
    senderName: 'Me',
    content: 'hi',
    queueState: 'SENT',
    msgStatus: 'done',
    status: 'SENT',
    createdAtMs: 1_700_000_000_000,
  };
}

function makeStreamingAssistant(
  convId: number,
  id: number,
  convSeq: number,
  opts?: { botId?: number; turnId?: number; content?: string },
): ChatMessage {
  return {
    id,
    convId,
    convSeq,
    senderRole: 'assistant',
    senderBotId: opts?.botId ?? 505,
    senderName: 'BotAlpha',
    content: opts?.content ?? '',
    queueState: 'SENT',
    msgStatus: 'streaming',
    status: 'SENT',
    ...(opts?.turnId ? { turnId: opts.turnId } : {}),
    createdAtMs: 1_700_000_001_000,
  };
}

describe('Stream phase visibility across local & passive observer turns (Desktop)', () => {
  it('passive observer kind:phase with msg_id=0 & turn_id=0 emits ensure_streaming and renders TurnProcessPanel shimmer', () => {
    const convId = 606;
    const now = 1_700_000_002_000;
    const initial = createFreshTurnStreamState({
      convId,
      turnId: 0,
      botId: 505,
      active: true,
      phase: 'connecting',
      now,
    });

    const prevSink = getStreamMessageSink();
    const ensuredCalls: unknown[] = [];
    registerStreamMessageSink({ ...(prevSink as StreamMessageSink), ensureStreamingMessage: (o) => ensuredCalls.push(o) });
    const res = applyTurnSnapshotToState(
      initial,
      {
        event: 'turn_snapshot',
        reason: 'phase',
        conv_id: convId,
        bot_id: 505,
        turn_id: 0,
        msg_id: 0,
        conv_seq: 1, // remote conv_seq must NOT collide with local user msg at convSeq=1
        phase: 'connecting',
        started_at_ms: now - 2000,
      },
      now,
    );
    if (prevSink) registerStreamMessageSink(prevSink);

    expect(res.next.active).toBe(true);
    expect(res.next.optimistic).toBe(false);
    expect(res.next.phase).toBe('connecting');
    expect(ensuredCalls[0]).toMatchObject({ convId, msgId: 0, convSeq: 1, turnId: 0, botId: 505 });

    const userMsg = makeUserMsg(convId, 10, 1);
    const listAfterEnsure = ensureStreamingMessageInList([userMsg], {
      convId,
      msgId: 0,
      convSeq: 1,
      turnId: 0,
      botId: 505,
      senderName: 'BotAlpha',
      now,
    });
    expect(listAfterEnsure).toHaveLength(2);
    expect(listAfterEnsure[0]?.id).toBe(10);
    expect(listAfterEnsure[0]?.senderRole).toBe('user');
    expect(listAfterEnsure[1]?.id).toBe(0);
    expect(listAfterEnsure[1]?.convSeq).toBe(0);
    expect(listAfterEnsure[1]?.clientMsgId).toBe(makeOptimisticStreamClientId(convId));

    const timeline = buildConvTimeline(listAfterEnsure, res.next);
    expect(timeline).toHaveLength(2);
    const row = timeline[1]!;
    expect(row.streaming).toBe(true);
    expect(row.phase).toBe('connecting');

    const panel = render(TurnProcessPanel, {
      status: 'streaming',
      phase: row.phase ?? '',
      phaseLabel: row.phaseLabel ?? '',
      hasContent: false,
      startedAt: row.startedAt,
      convId,
    });
    const indicator = panel.getByTestId('turn-phase-indicator');
    expect(indicator.textContent).toContain('正在连接引擎…');
    expect(indicator.className).toContain('bf-proc-shimmer');
  });

  it('attaches passive observer phase & label onto persisted streaming assistant row with zero double bubbles', () => {
    const convId = 606;
    const now = 1_700_000_005_000;
    const stream: TurnStreamState = {
      ...createFreshTurnStreamState({
        convId,
        turnId: 0,
        botId: 505,
        active: true,
        phase: 'waking',
        now: now - 3000,
      }),
      activeMsgId: 0,
      optimistic: false,
      phase: 'waking',
      phaseLabel: '正在唤醒引擎…',
    };
    const persisted = [
      makeUserMsg(convId, 10, 1),
      makeStreamingAssistant(convId, 20, 2, { botId: 505, turnId: 88 }),
    ];

    const projected = toTimelineMsg(persisted[1]!, stream);
    expect(projected.streaming).toBe(true);
    expect(projected.phase).toBe('waking');
    expect(projected.phaseLabel).toBe('正在唤醒引擎…');
    expect(projected.startedAt).toBe(now - 3000);

    // Ensuring placeholder when persisted streaming row exists reuses it (no duplicate)
    const ensured = ensureStreamingMessageInList(persisted, {
      convId,
      msgId: 0,
      convSeq: 0,
      turnId: 0,
      botId: 505,
      now,
    });
    expect(ensured).toHaveLength(2);
    expect(ensured.filter((m) => m.senderRole === 'assistant')).toHaveLength(1);

    const timeline = buildConvTimeline(ensured, stream);
    expect(timeline.filter((r) => r.streaming)).toHaveLength(1);
    expect(timeline[1]?.phase).toBe('waking');
    expect(timeline[1]?.phaseLabel).toBe('正在唤醒引擎…');
  });

  it('buildConvTimeline synthesizes streaming phase row even when optimistic=false', () => {
    const convId = 707;
    const now = 1_700_000_010_000;
    const stream: TurnStreamState = {
      ...createFreshTurnStreamState({
        convId,
        turnId: 0,
        botId: 505,
        active: true,
        phase: 'thinking',
        now,
      }),
      optimistic: false,
    };

    const timeline = buildConvTimeline([makeUserMsg(convId, 1, 1)], stream);
    expect(timeline).toHaveLength(2);
    expect(timeline[1]?.streaming).toBe(true);
    expect(timeline[1]?.phase).toBe('thinking');
  });

  it('absorbs opt-stream placeholder cleanly when real persisted streaming row arrives and preserves across history reload', () => {
    const convId = 808;
    const now = 1_700_000_020_000;
    const withPlaceholder = ensureStreamingMessageInList([makeUserMsg(convId, 1, 1)], {
      convId,
      msgId: 0,
      convSeq: 0,
      turnId: 0,
      botId: 505,
      now,
    });
    expect(withPlaceholder).toHaveLength(2);

    // Mid-stream history reload before precreated row arrives keeps placeholder alive
    const afterMidReload = mergeHistoryWithLiveStreamingInList(
      withPlaceholder,
      [makeUserMsg(convId, 1, 1)],
      { active: true, optimistic: false, turnId: 0, activeMsgId: 0 },
    );
    expect(afterMidReload).toHaveLength(2);
    expect(afterMidReload[1]?.msgStatus).toBe('streaming');

    // Persisted streaming row arrives -> absorbs placeholder with zero double bubbles
    const absorbed = upsertMessageAbsorbingPlaceholdersInList(
      afterMidReload,
      makeStreamingAssistant(convId, 55, 2, { botId: 505 }),
    );
    expect(absorbed).toHaveLength(2);
    expect(absorbed[1]?.id).toBe(55);
    expect(absorbed[1]?.msgStatus).toBe('streaming');

    // Terminal done/cancelled with msgId=0 & turnId=0 clears streaming status cleanly
    const finalized = finalizeStreamingMsgInList(absorbed, {
      convId,
      msgId: 0,
      turnId: 0,
      botId: 505,
      msgStatus: 'done',
      finishedAtMs: now + 4000,
      elapsedMs: 4000,
    });
    expect(finalized).toHaveLength(2);
    expect(finalized[1]?.msgStatus).toBe('done');

    // Empty unpersisted placeholder dropped on cancelled
    const cancelledEmpty = finalizeStreamingMsgInList(withPlaceholder, {
      convId,
      msgId: 0,
      turnId: 0,
      botId: 505,
      msgStatus: 'aborted',
      cancelled: true,
    });
    expect(cancelledEmpty).toHaveLength(1);
    expect(cancelledEmpty[0]?.senderRole).toBe('user');
  });

  it('empty-chunk thinking and empty-step tool events still emit ensure_streaming when msgId=0 & turnId=0', () => {
    const convId = 909;
    const now = 1_700_000_030_000;
    const base = createFreshTurnStreamState({
      convId,
      turnId: 0,
      botId: 505,
      active: true,
      phase: 'connecting',
      now,
    });
    const prevSink = getStreamMessageSink();
    const ensuredCalls: unknown[] = [];
    registerStreamMessageSink({ ...(prevSink as StreamMessageSink), ensureStreamingMessage: (o) => ensuredCalls.push(o) });
    const thinkRes = applyStreamEvent(
      base,
      { event: 'turn_delta', delta_kind: 'thinking', conv_id: convId, bot_id: 505, turn_id: 0, msg_id: 0, text: '' },
      now + 100,
    )!;
    expect(thinkRes.next.phase).toBe('thinking');
    expect(ensuredCalls).toHaveLength(1);

    const toolRes = applyStreamEvent(
      thinkRes.next,
      { event: 'turn_delta', delta_kind: 'tool_start', conv_id: convId, bot_id: 505, turn_id: 0, msg_id: 0 },
      now + 200,
    )!;
    if (prevSink) registerStreamMessageSink(prevSink);
    expect(toolRes.next.active).toBe(true);
    expect(ensuredCalls).toHaveLength(2);
  });
});

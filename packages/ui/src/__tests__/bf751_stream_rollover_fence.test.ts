import { describe, expect, it, vi } from 'vitest';
import {
  createStreamRolloverFence,
  reconcileEmptyResumeSnapshot,
  reduceStreamRolloverEvent,
  STREAM_RESUME_COOLDOWN_MS,
  StreamResumeSingleflight,
} from '@botflow/core/state/chat';
import { applyTurnSnapshotToState } from '../bindings/stream_event_apply';

describe('BF-751 Stream Rollover Fence & 5929 Singleflight (GV-ROLLOVER-01..05)', () => {
  it('GV-ROLLOVER-01: singleflight deduplicates concurrent 5929 and enforces 5s cooldown unless epoch bumped', async () => {
    const sf = new StreamResumeSingleflight(STREAM_RESUME_COOLDOWN_MS);
    expect(STREAM_RESUME_COOLDOWN_MS).toBe(5_000);

    let resolveFetch!: (n: number) => void;
    const fetcher = vi.fn(
      () =>
        new Promise<number>((resolve) => {
          resolveFetch = resolve;
        }),
    );

    const p1 = sf.run(101, 10_000, false, fetcher, () => 10_050);
    const p2 = sf.run(101, 10_010, false, fetcher, () => 10_050);
    expect(p1).toBe(p2);
    expect(fetcher).toHaveBeenCalledTimes(1);

    resolveFetch(1);
    expect(await p1).toBe(1);

    // Within 5000ms cooldown -> blocked
    expect(sf.canDispatch(101, 14_999, false)).toEqual({ allowed: false, reason: 'cooldown_active' });
    expect(await sf.run(101, 14_999, false, fetcher)).toBe(0);
    expect(fetcher).toHaveBeenCalledTimes(1);

    // Explicit epoch bump bypasses cooldown
    fetcher.mockResolvedValueOnce(2);
    expect(await sf.run(101, 12_000, true, fetcher, () => 12_010)).toBe(2);
    expect(fetcher).toHaveBeenCalledTimes(2);

    // After 5000ms cooldown -> allowed
    fetcher.mockResolvedValueOnce(1);
    expect(await sf.run(101, 17_050, false, fetcher, () => 17_060)).toBe(1);
    expect(fetcher).toHaveBeenCalledTimes(3);
  });

  it('GV-ROLLOVER-02..04: monotonic rollover freezes flushed msgId and drops stale card_json.segment=true resurrections', () => {
    let fence = createStreamRolloverFence(42);

    // Normal segment 0 delta accepted
    let res = reduceStreamRolloverEvent(fence, {
      convId: 42,
      turnId: 10,
      msgId: 500,
      segmentSeq: 0,
      isCardSegment: false,
      isSegmentReset: false,
      isTerminal: false,
    });
    expect(res.action.type).toBe('accept_delta');
    fence = res.nextFence;

    // GV-ROLLOVER-02: segment_reset flushes msgId=500 and advances segmentSeq
    res = reduceStreamRolloverEvent(fence, {
      convId: 42,
      turnId: 10,
      msgId: 500,
      flushedMsgId: 500,
      nextActiveMsgId: 501,
      segmentSeq: 0,
      isCardSegment: false,
      isSegmentReset: true,
      isTerminal: false,
    });
    expect(res.action.type).toBe('finalize_segment_rollover');
    expect(res.action.clearedMsgIds).toEqual([500]);
    expect(res.action.nextActiveMsgId).toBe(501);
    fence = res.nextFence;

    // GV-ROLLOVER-03: late event for flushed msgId=500 dropped
    res = reduceStreamRolloverEvent(fence, {
      convId: 42,
      turnId: 10,
      msgId: 500,
      segmentSeq: 1,
      isCardSegment: false,
      isSegmentReset: false,
      isTerminal: false,
    });
    expect(res.action.type).toBe('drop_stale_segment');

    // GV-ROLLOVER-04: card_json.segment=true false progress blocked in core rollover reducer & canonical segment_reset advances activeMsgId
    const segBlock = reduceStreamRolloverEvent(fence, {
      convId: 42,
      turnId: 10,
      msgId: 502,
      segmentSeq: 1,
      isCardSegment: true,
      isSegmentReset: false,
      isTerminal: false,
    });
    expect(segBlock.action.type).toBe('drop_stale_segment');
    expect(segBlock.action.clearedMsgIds).toEqual([502]);
    const snapReset = applyTurnSnapshotToState(
      undefined,
      { conv_id: 42, turn_id: 10, event: 'turn_snapshot', reason: 'segment_reset', flushed_msg_id: 500, next_msg_id: 501 },
      50_000,
    ).next;
    expect(snapReset.activeMsgId).toBe(501);
  });

  it('GV-ROLLOVER-05: empty 5929 active_streams flushes all lingering streaming bubble IDs', () => {
    const baseFence = createStreamRolloverFence(88);
    const reconciled = reconcileEmptyResumeSnapshot(baseFence, [701, 702], 50_000);
    expect(reconciled.action.clearedMsgIds).toEqual([701, 702]);
    expect(reconciled.nextFence.flushedMsgIds.has(701)).toBe(true);
    expect(reconciled.nextFence.flushedMsgIds.has(702)).toBe(true);

    const late = reduceStreamRolloverEvent(reconciled.nextFence, {
      convId: 88,
      turnId: 12,
      msgId: 701,
      segmentSeq: 0,
      isCardSegment: false,
      isSegmentReset: false,
      isTerminal: false,
    });
    expect(late.action.type).toBe('drop_stale_segment');

    const emptyRes = reconcileEmptyResumeSnapshot(reconciled.nextFence, [], 51_000);
    expect(emptyRes.action.clearedMsgIds).toEqual([]);
  });
});

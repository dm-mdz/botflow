export const STREAM_RESUME_COOLDOWN_MS = 5_000;
const MAX_FLUSHED_MSG_IDS = 256;

export interface StreamRolloverFenceState {
  readonly convId: number;
  readonly highWaterTurnId: number;
  readonly highWaterSegmentSeq: number;
  readonly flushedMsgIds: ReadonlySet<number>;
  readonly lastResumeAtMs: number;
}

export interface StreamResumeGateResult {
  readonly allowed: boolean;
  readonly reason: 'ok' | 'inflight_dedup' | 'cooldown_active' | 'invalid_conv';
}

export interface StreamRolloverAction {
  readonly type:
    | 'accept_delta'
    | 'drop_stale_segment'
    | 'finalize_segment_rollover'
    | 'reconcile_resume_snapshot';
  readonly clearedMsgIds: readonly number[];
  readonly nextActiveMsgId?: number;
}

export interface StreamRolloverPayload {
  readonly convId: number;
  readonly turnId: number;
  readonly msgId: number;
  readonly segmentSeq: number;
  readonly hasSegmentSeq?: boolean;
  readonly isCardSegment: boolean;
  readonly isSegmentReset: boolean;
  readonly isTerminal: boolean;
  readonly flushedMsgId?: number;
  readonly nextActiveMsgId?: number;
}

export function createStreamRolloverFence(convId: number): StreamRolloverFenceState {
  return {
    convId,
    highWaterTurnId: 0,
    highWaterSegmentSeq: 0,
    flushedMsgIds: new Set<number>(),
    lastResumeAtMs: 0,
  };
}

function appendFlushedId(prev: ReadonlySet<number>, msgId: number): ReadonlySet<number> {
  if (!Number.isFinite(msgId) || msgId <= 0) return prev;
  if (prev.has(msgId)) return prev;
  const next = new Set<number>(prev);
  next.add(msgId);
  while (next.size > MAX_FLUSHED_MSG_IDS) {
    const oldest = next.values().next().value;
    if (oldest === undefined) break;
    next.delete(oldest);
  }
  return next;
}

/**
 * BF-751 per-conversation singleflight + 5s cooldown guard for 5929 chat.stream.resume.
 */
export class StreamResumeSingleflight {
  private readonly inflight = new Map<number, Promise<number>>();
  private readonly lastDoneAtMs = new Map<number, number>();
  private readonly cooldownMs: number;

  constructor(cooldownMs = STREAM_RESUME_COOLDOWN_MS) {
    this.cooldownMs = cooldownMs;
  }

  canDispatch(convId: number, nowMs: number, forceEpochBump = false): StreamResumeGateResult {
    if (!Number.isFinite(convId) || convId <= 0) {
      return { allowed: false, reason: 'invalid_conv' };
    }
    if (this.inflight.has(convId)) {
      return { allowed: false, reason: 'inflight_dedup' };
    }
    if (!forceEpochBump) {
      const last = this.lastDoneAtMs.get(convId);
      if (last !== undefined && nowMs - last < this.cooldownMs) {
        return { allowed: false, reason: 'cooldown_active' };
      }
    }
    return { allowed: true, reason: 'ok' };
  }

  run(
    convId: number,
    nowMs: number,
    forceEpochBump: boolean,
    fetcher: () => Promise<number>,
    nowProvider: () => number = () => nowMs,
  ): Promise<number> {
    if (!Number.isFinite(convId) || convId <= 0) {
      return Promise.resolve(0);
    }
    const existing = this.inflight.get(convId);
    if (existing) return existing;
    const gate = this.canDispatch(convId, nowMs, forceEpochBump);
    if (!gate.allowed) return Promise.resolve(0);

    let rawTask: Promise<number>;
    try {
      rawTask = Promise.resolve(fetcher());
    } catch (err) {
      rawTask = Promise.reject(err);
    }
    const task = rawTask.finally(() => {
      if (this.inflight.get(convId) === task) {
        this.inflight.delete(convId);
      }
      this.lastDoneAtMs.set(convId, Math.max(nowMs, nowProvider()));
    });
    this.inflight.set(convId, task);
    return task;
  }

  resetConv(convId: number): void {
    this.inflight.delete(convId);
    this.lastDoneAtMs.delete(convId);
  }

  clearAll(): void {
    this.inflight.clear();
    this.lastDoneAtMs.clear();
  }
}

/**
 * BF-751 pure monotonic rollover fence reducer (GV-ROLLOVER-01..05).
 */
export function reduceStreamRolloverEvent(
  fence: StreamRolloverFenceState,
  payload: StreamRolloverPayload,
): { nextFence: StreamRolloverFenceState; action: StreamRolloverAction } {
  const turnId = Number.isFinite(payload.turnId) && payload.turnId > 0 ? payload.turnId : 0;
  const segSeq = Number.isFinite(payload.segmentSeq) && payload.segmentSeq >= 0 ? payload.segmentSeq : 0;
  const msgId = Number.isFinite(payload.msgId) && payload.msgId > 0 ? payload.msgId : 0;

  if (payload.isSegmentReset) {
    const flushedId =
      payload.flushedMsgId && payload.flushedMsgId > 0 ? payload.flushedMsgId : msgId;
    const nextFlushed = appendFlushedId(fence.flushedMsgIds, flushedId);
    const nextTurn = Math.max(fence.highWaterTurnId, turnId);
    const nextSeg =
      turnId > fence.highWaterTurnId
        ? Math.max(1, segSeq + 1)
        : Math.max(fence.highWaterSegmentSeq + 1, segSeq + 1);
    const cleared = flushedId > 0 ? [flushedId] : [];
    return {
      nextFence: {
        ...fence,
        highWaterTurnId: nextTurn,
        highWaterSegmentSeq: nextSeg,
        flushedMsgIds: nextFlushed,
      },
      action: {
        type: 'finalize_segment_rollover',
        clearedMsgIds: cleared,
        ...(payload.nextActiveMsgId && payload.nextActiveMsgId > 0
          ? { nextActiveMsgId: payload.nextActiveMsgId }
          : {}),
      },
    };
  }

  // Block stale flushed msgIds and stale card_json.segment=true resurrections
  if (msgId > 0 && fence.flushedMsgIds.has(msgId)) {
    return {
      nextFence: fence,
      action: { type: 'drop_stale_segment', clearedMsgIds: [] },
    };
  }
  if (turnId > 0 && fence.highWaterTurnId > 0 && turnId < fence.highWaterTurnId) {
    return {
      nextFence: fence,
      action: { type: 'drop_stale_segment', clearedMsgIds: [] },
    };
  }
  if (
    payload.hasSegmentSeq !== false &&
    turnId > 0 &&
    turnId === fence.highWaterTurnId &&
    segSeq < fence.highWaterSegmentSeq
  ) {
    return {
      nextFence: fence,
      action: { type: 'drop_stale_segment', clearedMsgIds: [] },
    };
  }
  if (payload.isCardSegment && !payload.isTerminal) {
    const nextFlushed = appendFlushedId(fence.flushedMsgIds, msgId);
    return {
      nextFence: {
        ...fence,
        highWaterTurnId: Math.max(fence.highWaterTurnId, turnId),
        flushedMsgIds: nextFlushed,
      },
      action: {
        type: 'drop_stale_segment',
        clearedMsgIds: msgId > 0 ? [msgId] : [],
      },
    };
  }

  const nextTurn = Math.max(fence.highWaterTurnId, turnId);
  const nextSeg =
    turnId > fence.highWaterTurnId
      ? segSeq
      : Math.max(fence.highWaterSegmentSeq, segSeq);
  const nextFlushed = payload.isTerminal
    ? appendFlushedId(fence.flushedMsgIds, msgId)
    : fence.flushedMsgIds;

  return {
    nextFence: {
      ...fence,
      highWaterTurnId: nextTurn,
      highWaterSegmentSeq: nextSeg,
      flushedMsgIds: nextFlushed,
    },
    action: {
      type: 'accept_delta',
      clearedMsgIds: payload.isTerminal && msgId > 0 ? [msgId] : [],
    },
  };
}

/**
 * Reconciles a 5929 chat.stream.resume response with empty active_streams:
 * flushes all lingering streaming bubble IDs so nothing spins forever.
 */
export function reconcileEmptyResumeSnapshot(
  fence: StreamRolloverFenceState,
  pendingStreamingMsgIds: readonly number[],
  nowMs: number,
): { nextFence: StreamRolloverFenceState; action: StreamRolloverAction } {
  let nextFlushed = fence.flushedMsgIds;
  const cleared: number[] = [];
  for (const id of pendingStreamingMsgIds) {
    if (Number.isFinite(id) && id > 0) {
      nextFlushed = appendFlushedId(nextFlushed, id);
      cleared.push(id);
    }
  }
  return {
    nextFence: {
      ...fence,
      flushedMsgIds: nextFlushed,
      lastResumeAtMs: nowMs,
    },
    action: {
      type: 'reconcile_resume_snapshot',
      clearedMsgIds: cleared,
    },
  };
}

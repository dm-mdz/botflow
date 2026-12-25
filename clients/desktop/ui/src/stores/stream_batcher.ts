import { reportActiveWorkStall } from '../lib/frame-jank-observer';

export interface PendingStreamEvent {
  kind: 'text' | 'thinking';
  chunk: string;
  blockSeq?: number;
  tsMs: number;
}

export interface PendingConvDelta {
  convId: number;
  turnId: number;
  turnUid: string;
  botId: number;
  msgId: number;
  msgUid: string;
  convSeq: number;
  textAppend: string;
  thinkingAppend: string;
  lastPayload: Record<string, unknown>;
  lastNowMs: number;
  events: PendingStreamEvent[];
}

export interface StreamBatcherOptions {
  hiddenIntervalMs?: number;
  /** Flush the first chunk after idle immediately (0ms leading-edge), then batch subsequent burst chunks on rAF. */
  leadingEdge?: boolean;
  /** Restrict 0ms leading-edge flush to specific chunk kinds (e.g. ['thinking'] to keep text single-rAF per BF-623). */
  leadingEdgeKinds?: readonly ('text' | 'thinking')[];
  leadingCooldownMs?: number;
}

/**
 * BF-623 (S-3) / P1-B: Single-clock foreground `requestAnimationFrame` delta batcher
 * with optional 0ms leading-edge first-chunk flush after idle.
 * Eliminates the old 40ms `setTimeout` + `rAF` double-clock nesting; falls back to an
 * 80ms timer only when `document.hidden` is true (or in headless environments lacking rAF).
 */
export class StreamDeltaBatcher {
  private buckets = new Map<number, PendingConvDelta>();
  private lastFlushAtByConv = new Map<number, number>();
  private rafId: number | null = null;
  private timerId: ReturnType<typeof setTimeout> | null = null;
  private documentHidden = false;
  private readonly hiddenIntervalMs: number;
  private readonly leadingEdgeKinds: ReadonlySet<'text' | 'thinking'>;
  private readonly leadingCooldownMs: number;

  constructor(
    private readonly onFlush: (convId: number, batch: PendingConvDelta) => void,
    opts?: StreamBatcherOptions,
  ) {
    this.hiddenIntervalMs = Math.max(16, opts?.hiddenIntervalMs ?? 80);
    this.leadingEdgeKinds = new Set(
      opts?.leadingEdgeKinds ?? (opts?.leadingEdge === true ? ['text', 'thinking'] : []),
    );
    this.leadingCooldownMs = Math.max(1, opts?.leadingCooldownMs ?? 16);
  }

  enqueue(
    convId: number,
    kind: 'text' | 'thinking',
    chunk: string,
    payload: Record<string, unknown>,
    nowMs = Date.now(),
    blockSeq?: number,
  ): void {
    const turnId = Number(payload.turn_id ?? payload.turnId ?? 0);
    const turnUid = String(payload.turn_uid ?? payload.turnUid ?? '').trim();
    const botId = Number(payload.bot_id ?? payload.botId ?? 0);
    const msgId = Number(payload.msg_id ?? payload.msgId ?? 0);
    const msgUid = String(payload.msg_uid ?? payload.msgUid ?? '').trim();
    const convSeq = Number(payload.conv_seq ?? payload.convSeq ?? 0);
    const existing = this.buckets.get(convId);

    // Flush immediately on turnUid / turnId / msgUid / msgId boundary so separate turns/segments never mix.
    if (
      existing &&
      ((existing.turnUid && turnUid && existing.turnUid !== turnUid) ||
        (existing.msgUid && msgUid && existing.msgUid !== msgUid) ||
        (existing.turnId > 0 && turnId > 0 && existing.turnId !== turnId) ||
        (existing.msgId > 0 && msgId > 0 && existing.msgId !== msgId))
    ) {
      this.flushConvNow(convId);
    }

    let bucket = this.buckets.get(convId);
    if (!bucket) {
      bucket = {
        convId,
        turnId,
        turnUid,
        botId,
        msgId,
        msgUid,
        convSeq,
        textAppend: '',
        thinkingAppend: '',
        lastPayload: payload,
        lastNowMs: nowMs,
        events: [],
      };
      this.buckets.set(convId, bucket);
    } else {
      if (turnId > 0) bucket.turnId = turnId;
      if (turnUid) bucket.turnUid = turnUid;
      if (botId > 0) bucket.botId = botId;
      if (msgId > 0) bucket.msgId = msgId;
      if (msgUid) bucket.msgUid = msgUid;
      if (convSeq > 0) bucket.convSeq = convSeq;
      bucket.lastPayload = payload;
      bucket.lastNowMs = nowMs;
    }

    if (kind === 'text') {
      bucket.textAppend += chunk;
    } else {
      bucket.thinkingAppend += chunk;
    }
    bucket.events.push({ kind, chunk, ...(blockSeq !== undefined ? { blockSeq } : {}), tsMs: nowMs });

    if (this.leadingEdgeKinds.has(kind) && !existing) {
      const lastFlushAt = this.lastFlushAtByConv.get(convId);
      if (lastFlushAt === undefined || nowMs - lastFlushAt >= this.leadingCooldownMs) {
        this.flushConvNow(convId);
        return;
      }
    }

    this.scheduleFlush();
  }

  private isScheduled(): boolean {
    return this.rafId !== null || this.timerId !== null;
  }

  private cancelSchedule(): void {
    if (this.rafId !== null && typeof cancelAnimationFrame === 'function') {
      cancelAnimationFrame(this.rafId);
    }
    this.rafId = null;
    if (this.timerId !== null) {
      clearTimeout(this.timerId);
    }
    this.timerId = null;
  }

  setDocumentHidden(hidden: boolean): void {
    if (this.documentHidden === hidden) return;
    this.documentHidden = hidden;
    if (hidden) {
      this.cancelSchedule();
      return;
    }
    if (this.buckets.size > 0) {
      this.flushAll();
    }
  }

  private scheduleFlush(): void {
    if (this.isScheduled()) return;
    const isHidden = this.documentHidden || (typeof document !== 'undefined' && document.hidden);
    if (isHidden) return;

    if (typeof requestAnimationFrame === 'function') {
      this.rafId = requestAnimationFrame(() => {
        this.rafId = null;
        this.flushAll();
      });
      return;
    }
    this.timerId = setTimeout(() => {
      this.timerId = null;
      this.flushAll();
    }, this.hiddenIntervalMs);
  }

  flushConvNow(convId: number): boolean {
    const bucket = this.buckets.get(convId);
    if (!bucket) return false;
    this.buckets.delete(convId);
    this.lastFlushAtByConv.set(convId, bucket.lastNowMs || Date.now());
    if (this.buckets.size === 0) {
      this.cancelSchedule();
    }
    const t0 = typeof performance !== 'undefined' ? performance.now() : Date.now();
    this.onFlush(convId, bucket);
    reportActiveWorkStall('stream_flush', (typeof performance !== 'undefined' ? performance.now() : Date.now()) - t0);
    return true;
  }

  flushAll(): void {
    this.cancelSchedule();
    if (this.buckets.size === 0) return;
    const entries = Array.from(this.buckets.entries());
    this.buckets.clear();
    const t0 = typeof performance !== 'undefined' ? performance.now() : Date.now();
    for (const [convId, bucket] of entries) {
      this.lastFlushAtByConv.set(convId, bucket.lastNowMs || Date.now());
      this.onFlush(convId, bucket);
    }
    reportActiveWorkStall('stream_flush', (typeof performance !== 'undefined' ? performance.now() : Date.now()) - t0);
  }

  hasPending(convId?: number): boolean {
    return convId !== undefined ? this.buckets.has(convId) : this.buckets.size > 0;
  }

  clearConv(convId: number): void {
    this.buckets.delete(convId);
    this.lastFlushAtByConv.delete(convId);
    if (this.buckets.size === 0) {
      this.cancelSchedule();
    }
  }

  resetLeadingEdge(convId: number): void {
    this.lastFlushAtByConv.delete(convId);
  }

  dispose(): void {
    this.cancelSchedule();
    this.buckets.clear();
    this.lastFlushAtByConv.clear();
  }
}

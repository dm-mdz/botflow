import { clientDiagRing } from './client-diag-ring';

export const CLOCK_SMOOTH_THRESHOLD_MS = 2_000;
export const CLOCK_MIN_VALID_EPOCH_MS = 1_000_000_000_000;

let hostClockOffsetMs = 0;
let hostClockCalibrated = false;

function parsePositiveMs(raw: unknown): number {
  if (raw === null || raw === undefined || raw === '') return 0;
  const n = Number(raw);
  return Number.isFinite(n) && n > 0 ? Math.trunc(n) : 0;
}

function parseValidEpochMs(raw: unknown): number {
  const n = parsePositiveMs(raw);
  return n >= CLOCK_MIN_VALID_EPOCH_MS ? n : 0;
}

/**
 * Connected-host clock domain ONLY (`chat.snapshot`, `5929` top-level, `TOPIC_BOT`).
 * NEVER feed per-stream execution-host `server_now_ms` here!
 */
export function observeHostServerClock(serverNowMs: unknown, localNowMs = Date.now()): boolean {
  const srv = parseValidEpochMs(serverNowMs);
  if (srv <= 0) return false;
  const sampleOffset = Math.round(srv - localNowMs);
  if (!hostClockCalibrated) {
    hostClockOffsetMs = sampleOffset;
    hostClockCalibrated = true;
    clientDiagRing.record(
      'CLI_STRM',
      6,
      'CLK_SYNC',
      { ms: sampleOffset, stale_ms: 0 },
      { coalesceKey: 'host', nowMs: localNowMs },
    );
    return true;
  }
  const delta = Math.abs(sampleOffset - hostClockOffsetMs);
  if (delta >= CLOCK_SMOOTH_THRESHOLD_MS) {
    hostClockOffsetMs = sampleOffset;
    clientDiagRing.record(
      'CLI_STRM',
      6,
      'CLK_SYNC',
      { ms: sampleOffset, stale_ms: delta },
      { coalesceKey: 'host', nowMs: localNowMs },
    );
  } else {
    hostClockOffsetMs = Math.round(hostClockOffsetMs * 0.75 + sampleOffset * 0.25);
  }
  return true;
}

export function getHostClockOffsetMs(): number {
  return hostClockOffsetMs;
}

export function isHostClockCalibrated(): boolean {
  return hostClockCalibrated;
}

export function resetHostServerClock(): void {
  hostClockOffsetMs = 0;
  hostClockCalibrated = false;
}

export function convertHostTimestampToLocalMs(hostTsMs: unknown): number {
  const ts = parseValidEpochMs(hostTsMs);
  if (ts <= 0) return 0;
  return hostClockCalibrated ? Math.round(ts - hostClockOffsetMs) : ts;
}

export interface StreamAnchorResolveInput {
  turnStartedMs?: unknown;
  itemServerNowMs?: unknown;
  elapsedMs?: unknown;
  existingAnchorMs?: number;
  existingAuthoritative?: boolean;
  sameTurn?: boolean;
  localNowMs?: number;
}

export interface StreamAnchorResolveResult {
  startedAtMs: number;
  hasAuthoritativeStart: boolean;
}

/**
 * Per-stream co-origin clock domain converter (P0-1 strict dual-domain isolation).
 * Converts execution-host `(turn_started_ms, server_now_ms)` directly into a client
 * local wall-clock anchor without touching global `hostClockOffsetMs`.
 */
export function resolveStreamLocalAnchorStartMs(
  input: StreamAnchorResolveInput,
): StreamAnchorResolveResult {
  const now = input.localNowMs ?? Date.now();
  const ts = parsePositiveMs(input.turnStartedMs);
  const itemSrvNow = parseValidEpochMs(input.itemServerNowMs);
  const elapsed = parsePositiveMs(input.elapsedMs);
  const prev = input.existingAnchorMs && input.existingAnchorMs > 0 ? input.existingAnchorMs : 0;
  const sameTurn = Boolean(input.sameTurn);
  const prevAuth = sameTurn && Boolean(input.existingAuthoritative);

  let rawAnchor: number;
  let isAuthoritative: boolean;

  if (ts > 0 && itemSrvNow >= CLOCK_MIN_VALID_EPOCH_MS) {
    rawAnchor = now - Math.max(0, itemSrvNow - ts);
    isAuthoritative = true;
  } else if (ts > 0 && hostClockCalibrated) {
    rawAnchor = Math.round(ts - hostClockOffsetMs);
    isAuthoritative = true;
  } else if (itemSrvNow === 0 && elapsed > 0) {
    rawAnchor = now - elapsed;
    isAuthoritative = true;
  } else {
    rawAnchor = sameTurn && prev > 0 ? prev : ts > 0 ? ts : now;
    isAuthoritative = false;
  }

  if (isAuthoritative) {
    if (!prevAuth || !sameTurn || prev <= 0 || Math.abs(rawAnchor - prev) >= CLOCK_SMOOTH_THRESHOLD_MS) {
      return { startedAtMs: rawAnchor, hasAuthoritativeStart: true };
    }
    return {
      startedAtMs: Math.round(prev * 0.75 + rawAnchor * 0.25),
      hasAuthoritativeStart: true,
    };
  }
  return { startedAtMs: rawAnchor, hasAuthoritativeStart: prevAuth };
}

/**
 * Renders monotonic elapsed duration against a client-local anchor timestamp:
 * prevents minor jitter (<2s) from stepping backwards while honoring >=2s hard realignments.
 */
export function computeMonotonicElapsedMs(
  startedAtMs: number | undefined,
  nowMs: number,
  prevDisplayedMs = 0,
): number {
  if (!startedAtMs || startedAtMs <= 0) return Math.max(0, prevDisplayedMs);
  const raw = Math.max(0, nowMs - startedAtMs);
  if (prevDisplayedMs > 0 && raw < prevDisplayedMs && prevDisplayedMs - raw < CLOCK_SMOOTH_THRESHOLD_MS) {
    return prevDisplayedMs;
  }
  return raw;
}

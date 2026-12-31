import { clientDiagRing } from './client_diag_ring';

export const CLOCK_SMOOTH_THRESHOLD_MS = 2_000;
export const CLOCK_MIN_VALID_EPOCH_MS = 1_000_000_000_000;
let hostClockOffsetMs = 0;
let hostClockCalibrated = false;

const parsePosMs = (raw: unknown): number => {
  const n = raw === null || raw === undefined || raw === '' ? 0 : Number(raw);
  return Number.isFinite(n) && n > 0 ? Math.trunc(n) : 0;
};
const parseEpochMs = (raw: unknown): number => {
  const n = parsePosMs(raw);
  return n >= CLOCK_MIN_VALID_EPOCH_MS ? n : 0;
};

/** Connected-host clock domain ONLY (6401/chat.snapshot/5929 top-level/TOPIC_BOT). */
export function observeHostServerClock(serverNowMs: unknown, localNowMs = Date.now()): boolean {
  const srv = parseEpochMs(serverNowMs);
  if (srv <= 0) return false;
  const sampleOffset = Math.round(srv - localNowMs);
  const delta = hostClockCalibrated ? Math.abs(sampleOffset - hostClockOffsetMs) : 0;
  if (!hostClockCalibrated || delta >= CLOCK_SMOOTH_THRESHOLD_MS) {
    hostClockOffsetMs = sampleOffset;
    hostClockCalibrated = true;
    clientDiagRing.record('CLI_STRM', 6, 'CLK_SYNC', { ms: sampleOffset, stale_ms: delta }, { coalesceKey: 'host', nowMs: localNowMs });
  } else hostClockOffsetMs = Math.round(hostClockOffsetMs * 0.75 + sampleOffset * 0.25);
  return true;
}

export const getHostClockOffsetMs = (): number => hostClockOffsetMs;
export const isHostClockCalibrated = (): boolean => hostClockCalibrated;
export function resetHostServerClock(): void {
  hostClockOffsetMs = 0;
  hostClockCalibrated = false;
}
export const convertHostTimestampToLocalMs = (hostTsMs: unknown): number => {
  const ts = parseEpochMs(hostTsMs);
  return ts <= 0 ? 0 : hostClockCalibrated ? Math.round(ts - hostClockOffsetMs) : ts;
};

export interface StreamAnchorResolveInput {
  turnStartedMs?: unknown; itemServerNowMs?: unknown; elapsedMs?: unknown;
  existingAnchorMs?: number; existingAuthoritative?: boolean; sameTurn?: boolean; localNowMs?: number;
}
export interface StreamAnchorResolveResult { startedAtMs: number; hasAuthoritativeStart: boolean }

export function resolveStreamLocalAnchorStartMs(input: StreamAnchorResolveInput): StreamAnchorResolveResult {
  const now = input.localNowMs ?? Date.now();
  const ts = parsePosMs(input.turnStartedMs);
  const itemSrvNow = parseEpochMs(input.itemServerNowMs);
  const elapsed = parsePosMs(input.elapsedMs);
  const prev = input.existingAnchorMs && input.existingAnchorMs > 0 ? input.existingAnchorMs : 0;
  const sameTurn = Boolean(input.sameTurn);
  const rawAnchor = ts > 0 && itemSrvNow >= CLOCK_MIN_VALID_EPOCH_MS ? now - Math.max(0, itemSrvNow - ts)
    : ts > 0 && hostClockCalibrated ? Math.round(ts - hostClockOffsetMs)
    : itemSrvNow === 0 && elapsed > 0 ? now - elapsed : sameTurn && prev > 0 ? prev : ts > 0 ? ts : now;
  const isAuth = (ts > 0 && (itemSrvNow >= CLOCK_MIN_VALID_EPOCH_MS || hostClockCalibrated)) || (itemSrvNow === 0 && elapsed > 0);
  if (!isAuth) return { startedAtMs: rawAnchor, hasAuthoritativeStart: sameTurn && Boolean(input.existingAuthoritative) };
  const smooth = sameTurn && Boolean(input.existingAuthoritative) && prev > 0 && Math.abs(rawAnchor - prev) < CLOCK_SMOOTH_THRESHOLD_MS;
  return { startedAtMs: smooth ? Math.round(prev * 0.75 + rawAnchor * 0.25) : rawAnchor, hasAuthoritativeStart: true };
}

export function computeMonotonicElapsedMs(startedAtMs: number | undefined, nowMs: number, prevDisplayedMs = 0): number {
  if (!startedAtMs || startedAtMs <= 0) return Math.max(0, prevDisplayedMs);
  const raw = Math.max(0, nowMs - startedAtMs);
  return prevDisplayedMs > 0 && raw < prevDisplayedMs && prevDisplayedMs - raw < CLOCK_SMOOTH_THRESHOLD_MS ? prevDisplayedMs : raw;
}

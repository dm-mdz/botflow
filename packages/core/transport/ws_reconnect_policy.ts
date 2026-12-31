/**
 * Pure L0 WebSocket reconnect, foreground-resume, and dm.hello push-cursor policy (BF-833).
 * Zero DOM / Svelte / WebSocket global references; deterministic and unit-testable.
 */
export const WS_RECONNECT_STEPS_MS = [500, 1_500, 4_000, 10_000, 15_000] as const;
export const WS_RECONNECT_JITTER_RATIO = 0.2;
export const WS_STUCK_HANDSHAKE_MS = 2_500;
export const WS_REPLAY_RING_CAP = 2_048;
export const WS_READY_STATE = { CONNECTING: 0, OPEN: 1, CLOSING: 2, CLOSED: 3 } as const;

export interface WsPushCursorState {
  readonly bootId: string;
  readonly lastPushSeq: number;
}

export interface WsHelloAckInfo {
  readonly bootId: string;
  readonly serverPushSeq: number | null;
  readonly needSnapshot: boolean;
  readonly replayed: number;
}

export type WsHelloCursorDecision =
  | { readonly kind: 'seed'; readonly nextState: WsPushCursorState; readonly bootChanged: false }
  | { readonly kind: 'replay'; readonly nextState: WsPushCursorState; readonly bootChanged: boolean }
  | {
      readonly kind: 'need_snapshot';
      readonly bootChanged: boolean;
      readonly targetBootId: string;
      readonly targetServerPushSeq: number | null;
    };

export type ForegroundWsAction = 'connect_now' | 'force_recreate' | 'probe_now' | 'noop';

export interface ForegroundWsProbeInput {
  readonly readyState: number | null;
  readonly helloAuthed: boolean;
  readonly handshakeStartedAtMs: number;
  readonly nowMs: number;
  readonly resumedFromBg: boolean;
  readonly forceProbe: boolean;
  readonly stuckHandshakeMs?: number;
}

export function createInitialWsPushCursor(): WsPushCursorState {
  return { bootId: '', lastPushSeq: 0 };
}

/** 5-step exponential backoff with +/-20% jitter (injectable rng for tests). */
export function computeReconnectDelayMs(attempt: number, rng: () => number = Math.random): number {
  const safeAttempt = Number.isFinite(attempt) && attempt > 0 ? Math.trunc(attempt) : 0;
  const base = WS_RECONNECT_STEPS_MS[Math.min(safeAttempt, WS_RECONNECT_STEPS_MS.length - 1)]!;
  const rawSample = rng();
  const clamped = Number.isFinite(rawSample) ? Math.min(1, Math.max(0, rawSample)) : 0.5;
  const factor = 1 + (clamped * 2 - 1) * WS_RECONNECT_JITTER_RATIO;
  return Math.max(100, Math.round(base * factor));
}

export function normalizeFinitePushSeq(raw: unknown): number | null {
  if (typeof raw !== 'number' && typeof raw !== 'string') return null;
  const n = typeof raw === 'number' ? raw : raw.trim() === '' ? Number.NaN : Number(raw);
  return Number.isFinite(n) && n > 0 ? Math.trunc(n) : null;
}

export function normalizeCursorForHello(seq: number): number {
  return Number.isFinite(seq) && seq >= 0 ? Math.trunc(seq) : 0;
}

export function buildWsHelloCursorParams(
  cursor: WsPushCursorState,
): { boot_id?: string; last_push_seq: number } {
  const bootId = typeof cursor.bootId === 'string' ? cursor.bootId.trim() : '';
  return { ...(bootId ? { boot_id: bootId } : {}), last_push_seq: normalizeCursorForHello(cursor.lastPushSeq) };
}

export function parseWsHelloAck(result: Record<string, unknown> | undefined): WsHelloAckInfo {
  const bootId = typeof result?.boot_id === 'string' ? result.boot_id.trim() : '';
  const serverPushSeq = normalizeFinitePushSeq(result?.server_push_seq);
  const needSnapshot = result?.need_snapshot === true;
  const rawReplayed = typeof result?.replayed === 'number' ? result.replayed : Number(result?.replayed ?? 0);
  const replayed = Number.isFinite(rawReplayed) && rawReplayed > 0 ? Math.trunc(rawReplayed) : 0;
  return { bootId, serverPushSeq, needSnapshot, replayed };
}

/**
 * Locked BF-833 dm.hello cursor state machine (BE+FE lockstep):
 * - Cold first hello (!bootId, !needSnapshot, replayed === 0): seed bootId + serverPushSeq (or 0).
 * - need_snapshot === true: hold cursor until snapshot recovery succeeds via resolvePostRecoveryCursor.
 * - Same-boot replay (incl. cursor-0 with 1..2048 pending): advance strictly post-apply per frame.
 */
export function decideWsHelloCursorAction(
  prev: WsPushCursorState,
  ack: WsHelloAckInfo,
): WsHelloCursorDecision {
  const bootChanged = Boolean(prev.bootId && ack.bootId && prev.bootId !== ack.bootId);
  if (ack.needSnapshot) {
    return {
      kind: 'need_snapshot',
      bootChanged,
      targetBootId: ack.bootId || prev.bootId,
      targetServerPushSeq: ack.serverPushSeq,
    };
  }
  if (!prev.bootId && ack.replayed === 0) {
    return {
      kind: 'seed',
      nextState: { bootId: ack.bootId, lastPushSeq: ack.serverPushSeq ?? 0 },
      bootChanged: false,
    };
  }
  return {
    kind: 'replay',
    nextState: {
      bootId: ack.bootId || prev.bootId,
      lastPushSeq: bootChanged ? 0 : normalizeCursorForHello(prev.lastPushSeq),
    },
    bootChanged,
  };
}

/** Advances cursor strictly after a push frame handler completes without throwing. */
export function advancePushCursorAfterApply(
  prev: WsPushCursorState,
  appliedSeq: unknown,
): WsPushCursorState {
  const nextSeq = normalizeFinitePushSeq(appliedSeq);
  return nextSeq === null || nextSeq <= prev.lastPushSeq
    ? prev
    : { bootId: prev.bootId, lastPushSeq: nextSeq };
}

/**
 * Commits cursor strictly after snapshot/reconcile recovery succeeds.
 * - On recovery failure OR non-finite/non-positive serverPushSeq: preserves previous finite cursor.
 * - Same-boot recovery (bootId omitted or equal to prev.bootId) without forceReset: monotonic max(prev, next).
 * - Boot change (prev.bootId && nextBootId && nextBootId !== prev.bootId) or explicit future-cursor forceReset:
 *   commits the authoritative serverPushSeq for the new epoch.
 */
export function resolvePostRecoveryCursor(
  prev: WsPushCursorState,
  opts: {
    readonly ok: boolean;
    readonly bootId?: string;
    readonly serverPushSeq?: unknown;
    readonly forceReset?: boolean;
  },
): WsPushCursorState {
  if (!opts.ok) return prev;
  const trimmedBoot = typeof opts.bootId === 'string' ? opts.bootId.trim() : '';
  const nextBootId = trimmedBoot || prev.bootId;
  const bootChanged = Boolean(prev.bootId && trimmedBoot && trimmedBoot !== prev.bootId);
  const nextSeq = normalizeFinitePushSeq(opts.serverPushSeq);
  if (nextSeq === null) {
    if (bootChanged) return { bootId: nextBootId, lastPushSeq: 0 };
    return nextBootId === prev.bootId ? prev : { bootId: nextBootId, lastPushSeq: prev.lastPushSeq };
  }
  const prevSeq = normalizeCursorForHello(prev.lastPushSeq);
  const committedSeq = bootChanged || opts.forceReset === true ? nextSeq : Math.max(prevSeq, nextSeq);
  return { bootId: nextBootId, lastPushSeq: committedSeq };
}

/** Foreground resume WS liveness & stuck-CONNECTING/unauthed-OPEN evaluator. */
export function evaluateForegroundWsAction(input: ForegroundWsProbeInput): ForegroundWsAction {
  const { readyState, helloAuthed, handshakeStartedAtMs, nowMs, resumedFromBg, forceProbe } = input;
  const stuckMs = input.stuckHandshakeMs ?? WS_STUCK_HANDSHAKE_MS;
  if (readyState === null || readyState === WS_READY_STATE.CLOSED || readyState === WS_READY_STATE.CLOSING) {
    return 'connect_now';
  }
  if (readyState === WS_READY_STATE.CONNECTING || (readyState === WS_READY_STATE.OPEN && !helloAuthed)) {
    const elapsed = handshakeStartedAtMs > 0 ? nowMs - handshakeStartedAtMs : 0;
    return resumedFromBg || elapsed >= stuckMs ? 'force_recreate' : 'noop';
  }
  return readyState === WS_READY_STATE.OPEN && helloAuthed && forceProbe ? 'probe_now' : 'noop';
}

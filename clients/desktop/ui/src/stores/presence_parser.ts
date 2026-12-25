import { convertHostTimestampToLocalMs, observeHostServerClock } from '../lib/server-clock';

export type BotPresenceState =
  | 'IDLE'
  | 'QUEUED'
  | 'STARTING'
  | 'THINKING'
  | 'TOOL_CALLING'
  | 'WAITING_USER'
  | 'STREAMING'
  | 'CANCELLING'
  | 'PAUSED'
  | 'ERROR'
  | 'OFFLINE';

const PRESENCE_STATE_BY_CODE: Readonly<Record<number, BotPresenceState>> = {
  0: 'IDLE',
  1: 'QUEUED',
  2: 'STARTING',
  3: 'STREAMING',
  4: 'CANCELLING',
  5: 'THINKING',
  6: 'TOOL_CALLING',
  7: 'WAITING_USER',
  8: 'PAUSED',
  9: 'ERROR',
  10: 'OFFLINE',
};

const VALID_PRESENCE_STATES = new Set<BotPresenceState>([
  'IDLE',
  'QUEUED',
  'STARTING',
  'THINKING',
  'TOOL_CALLING',
  'WAITING_USER',
  'STREAMING',
  'CANCELLING',
  'PAUSED',
  'ERROR',
  'OFFLINE',
]);

export function normalizeStateToken(raw: unknown): BotPresenceState | null {
  if (typeof raw === 'number' && Number.isInteger(raw)) {
    return PRESENCE_STATE_BY_CODE[raw] ?? null;
  }
  if (typeof raw === 'string') {
    const trimmed = raw.trim();
    if (!trimmed) return null;
    if (/^\d+$/.test(trimmed)) {
      return PRESENCE_STATE_BY_CODE[Number(trimmed)] ?? null;
    }
    const upper = trimmed.toUpperCase();
    if (upper === 'WAITING_APPROVAL') return 'WAITING_USER';
    if (VALID_PRESENCE_STATES.has(upper as BotPresenceState)) {
      return upper as BotPresenceState;
    }
  }
  return null;
}

export function normalizePresenceState(
  rawState: unknown,
  rawStateName?: unknown,
): BotPresenceState {
  return normalizeStateToken(rawStateName) ?? normalizeStateToken(rawState) ?? 'IDLE';
}

export interface BotPresenceEntry {
  botId: number;
  state: BotPresenceState;
  bootEpoch: number;
  presenceSeq: number;
  activeTurnId: number | null;
  activeConvId: number | null;
  turnUid?: string;
  execDeviceId: string;
  canStop: boolean;
  leaseExpireMs: number;
  waitKind?: string;
  waitRefId?: string;
  errorSummary?: string;
  lastCompletedAtMs?: number;
  turnStartedLocalMs?: number;
  localCleared?: boolean;
}

export type BotNotBusyListener = (
  botId: number,
  prevConvId: number | null,
  nextState: BotPresenceState,
  wasBusy: boolean,
) => void;

export type BotHeartbeatListener = (
  botId: number,
  activeConvId: number | null,
  activeTurnId: number | null,
  state: BotPresenceState,
) => void;

/**
 * Phase-1 local helper covering all 7 busy presence codes (1..7: QUEUED..WAITING_USER).
 * Phase-2 swaps to generated `isBotPresenceBusy` from `src/gen/wire.gen.ts`.
 */
export function isBotPresenceBusy(state: BotPresenceState | number | string): boolean {
  const norm = typeof state === 'string' && VALID_PRESENCE_STATES.has(state as BotPresenceState)
    ? (state as BotPresenceState)
    : normalizePresenceState(state, typeof state === 'string' ? state : undefined);
  return (
    norm === 'QUEUED' ||
    norm === 'STARTING' ||
    norm === 'STREAMING' ||
    norm === 'CANCELLING' ||
    norm === 'THINKING' ||
    norm === 'TOOL_CALLING' ||
    norm === 'WAITING_USER'
  );
}

export function comparePresenceVersion(
  incEpoch: number,
  incSeq: number,
  curEpoch: number,
  curSeq: number,
): -1 | 0 | 1 {
  if (incEpoch > 0 && curEpoch > 0 && incEpoch !== curEpoch) {
    return incEpoch > curEpoch ? 1 : -1;
  }
  if (incEpoch > 0 && curEpoch === 0) {
    return 1;
  }
  if (incSeq !== curSeq) {
    return incSeq > curSeq ? 1 : -1;
  }
  return 0;
}

export function isBusyPresenceState(state: BotPresenceState): boolean {
  return (
    state === 'QUEUED' ||
    state === 'STARTING' ||
    state === 'THINKING' ||
    state === 'TOOL_CALLING' ||
    state === 'STREAMING' ||
    state === 'CANCELLING'
  );
}

export function isStoppablePresenceState(state: BotPresenceState): boolean {
  return (
    state === 'STARTING' ||
    state === 'THINKING' ||
    state === 'TOOL_CALLING' ||
    state === 'WAITING_USER' ||
    state === 'STREAMING'
  );
}

export function isRetainingContextState(state: BotPresenceState): boolean {
  return isBusyPresenceState(state) || state === 'WAITING_USER';
}

function cleanOptStr(raw: unknown): string | undefined {
  if (typeof raw !== 'string') return undefined;
  const s = raw.trim();
  return s || undefined;
}

export function parseRawPresenceEntry(
  raw: BotPresenceEntry | Record<string, unknown>,
  fallback?: BotPresenceEntry,
): BotPresenceEntry | null {
  const rec = raw as Record<string, unknown>;
  const botId = Number(rec.botId ?? rec.bot_id ?? 0);
  const seq = Number(rec.presenceSeq ?? rec.presence_seq ?? 0);
  if (!botId || !Number.isFinite(seq)) return null;
  // BF-674 S8: Drop noisy presence frames carrying neither state nor state_name (e.g. Linux-Host state=null).
  const hasRawState =
    (rec.state !== null && rec.state !== undefined && String(rec.state).trim() !== '') ||
    (rec.state_name !== null && rec.state_name !== undefined && String(rec.state_name).trim() !== '') ||
    (rec.stateName !== null && rec.stateName !== undefined && String(rec.stateName).trim() !== '');
  if (!hasRawState) return null;
  observeHostServerClock(rec.server_now_ms ?? rec.serverNowMs);

  const rawEpoch = Number(rec.bootEpoch ?? rec.boot_epoch ?? 0);
  const bootEpoch =
    Number.isFinite(rawEpoch) && rawEpoch > 0 ? Math.trunc(rawEpoch) : 0;
  const state = normalizePresenceState(rec.state, rec.state_name ?? rec.stateName);
  const retainCtx = isRetainingContextState(state);
  const busy = isBusyPresenceState(state);
  const rawTurn = rec.activeTurnId ?? rec.active_turn_id ?? rec.turn_id;
  const rawConv = rec.activeConvId ?? rec.active_conv_id ?? rec.conv_id;
  const turnUid = retainCtx
    ? cleanOptStr(rec.turnUid ?? rec.turn_uid ?? rec.active_turn_uid) ?? fallback?.turnUid
    : undefined;
  const parsedTurnStartLocal = retainCtx
    ? convertHostTimestampToLocalMs(rec.turn_started_ms ?? rec.turnStartedMs)
    : 0;
  const turnStartedLocalMs = retainCtx
    ? (parsedTurnStartLocal > 0 ? parsedTurnStartLocal : (fallback?.turnStartedLocalMs ?? 0))
    : 0;
  const rawExecDev = cleanOptStr(rec.execDeviceId ?? rec.exec_device_id);
  const rawCanStop = rec.canStop ?? rec.can_stop;
  const rawLease = rec.leaseExpireMs ?? rec.lease_expire_ms;
  const rawLastDone = rec.lastCompletedAtMs ?? rec.last_completed_at_ms;
  const parsedLastDone =
    rawLastDone != null &&
    rawLastDone !== '' &&
    Number.isFinite(Number(rawLastDone)) &&
    Number(rawLastDone) > 0
      ? Math.trunc(Number(rawLastDone))
      : 0;
  const prevLastDone =
    fallback?.lastCompletedAtMs && fallback.lastCompletedAtMs > 0 ? fallback.lastCompletedAtMs : 0;
  const lastCompletedAtMs = Math.max(parsedLastDone, prevLastDone);
  const waitKind =
    state === 'WAITING_USER'
      ? cleanOptStr(rec.waitKind ?? rec.wait_kind)
      : undefined;
  const waitRefId =
    state === 'WAITING_USER'
      ? cleanOptStr(rec.waitRefId ?? rec.wait_ref_id)
      : undefined;
  const errorSummary =
    state === 'ERROR'
      ? cleanOptStr(rec.errorSummary ?? rec.error_summary)
      : undefined;

  return {
    botId,
    state,
    bootEpoch,
    presenceSeq: seq,
    activeTurnId: retainCtx
      ? rawTurn != null && Number(rawTurn) > 0
        ? Number(rawTurn)
        : (fallback?.activeTurnId ?? null)
      : null,
    activeConvId: retainCtx
      ? rawConv != null && Number(rawConv) > 0
        ? Number(rawConv)
        : (fallback?.activeConvId ?? null)
      : null,
    ...(turnUid ? { turnUid } : {}),
    execDeviceId: rawExecDev ?? (retainCtx ? (fallback?.execDeviceId ?? '') : ''),
    canStop:
      isStoppablePresenceState(state) &&
      (typeof rawCanStop === 'boolean' ? rawCanStop : true),
    leaseExpireMs: busy ? Number(rawLease ?? 0) : 0,
    ...(waitKind ? { waitKind } : {}),
    ...(waitRefId ? { waitRefId } : {}),
    ...(errorSummary ? { errorSummary } : {}),
    ...(lastCompletedAtMs > 0 ? { lastCompletedAtMs } : {}),
    ...(turnStartedLocalMs > 0 ? { turnStartedLocalMs } : {}),
    localCleared: false,
  };
}

export function hasPresenceSemanticChange(
  prev: BotPresenceEntry | undefined,
  next: BotPresenceEntry,
): boolean {
  if (!prev) return true;
  return (
    prev.state !== next.state ||
    prev.activeTurnId !== next.activeTurnId ||
    prev.activeConvId !== next.activeConvId ||
    (prev.turnUid ?? '') !== (next.turnUid ?? '') ||
    prev.execDeviceId !== next.execDeviceId ||
    prev.canStop !== next.canStop ||
    (prev.waitKind ?? '') !== (next.waitKind ?? '') ||
    (prev.waitRefId ?? '') !== (next.waitRefId ?? '') ||
    (prev.errorSummary ?? '') !== (next.errorSummary ?? '') ||
    (prev.lastCompletedAtMs ?? 0) !== (next.lastCompletedAtMs ?? 0) ||
    Boolean(prev.localCleared) !== Boolean(next.localCleared) ||
    (prev.presenceSeq > 0) !== (next.presenceSeq > 0)
  );
}

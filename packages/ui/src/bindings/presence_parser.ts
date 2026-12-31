import { convertHostTimestampToLocalMs, observeHostServerClock } from '../lib/server_clock';

export type BotPresenceState =
  | 'IDLE' | 'QUEUED' | 'STARTING' | 'THINKING' | 'TOOL_CALLING'
  | 'WAITING_USER' | 'STREAMING' | 'CANCELLING' | 'PAUSED' | 'ERROR' | 'OFFLINE';

const STATES_BY_CODE: readonly BotPresenceState[] = [
  'IDLE', 'QUEUED', 'STARTING', 'STREAMING', 'CANCELLING',
  'THINKING', 'TOOL_CALLING', 'WAITING_USER', 'PAUSED', 'ERROR', 'OFFLINE',
];
const VALID_STATES = new Set<BotPresenceState>(STATES_BY_CODE);
const BUSY_STATES = new Set<BotPresenceState>(['QUEUED', 'STARTING', 'THINKING', 'TOOL_CALLING', 'STREAMING', 'CANCELLING']);
const STOPPABLE_STATES = new Set<BotPresenceState>(['STARTING', 'THINKING', 'TOOL_CALLING', 'WAITING_USER', 'STREAMING']);

export interface BotPresenceEntry {
  botId: number; state: BotPresenceState; bootEpoch: number; presenceSeq: number;
  activeTurnId: number | null; activeConvId: number | null; turnUid?: string; execDeviceId: string;
  canStop: boolean; leaseExpireMs: number; waitKind?: string; waitRefId?: string;
  errorSummary?: string; lastCompletedAtMs?: number; turnStartedLocalMs?: number; localCleared?: boolean;
}

export type BotNotBusyListener = (botId: number, prevConvId: number | null, nextState: BotPresenceState, wasBusy: boolean) => void;
export type BotHeartbeatListener = (botId: number, activeConvId: number | null, activeTurnId: number | null, state: BotPresenceState) => void;

export function normalizeStateToken(raw: unknown): BotPresenceState | null {
  if (typeof raw === 'number' && Number.isInteger(raw)) return STATES_BY_CODE[raw] ?? null;
  if (typeof raw !== 'string') return null;
  const t = raw.trim();
  if (!t) return null;
  if (/^\d+$/.test(t)) return STATES_BY_CODE[Number(t)] ?? null;
  const up = t.toUpperCase();
  return up === 'WAITING_APPROVAL' ? 'WAITING_USER' : VALID_STATES.has(up as BotPresenceState) ? (up as BotPresenceState) : null;
}

export const normalizePresenceState = (rawState: unknown, rawStateName?: unknown): BotPresenceState =>
  normalizeStateToken(rawStateName) ?? normalizeStateToken(rawState) ?? 'IDLE';

export const isBusyPresenceState = (state: BotPresenceState): boolean => BUSY_STATES.has(state);
export const isStoppablePresenceState = (state: BotPresenceState): boolean => STOPPABLE_STATES.has(state);
export const isRetainingContextState = (state: BotPresenceState): boolean => BUSY_STATES.has(state) || state === 'WAITING_USER';

export function isBotPresenceBusy(state: BotPresenceState | number | string): boolean {
  const norm = typeof state === 'string' && VALID_STATES.has(state as BotPresenceState)
    ? (state as BotPresenceState)
    : normalizePresenceState(state, typeof state === 'string' ? state : undefined);
  return isRetainingContextState(norm);
}

export function comparePresenceVersion(incEpoch: number, incSeq: number, curEpoch: number, curSeq: number): -1 | 0 | 1 {
  if (incEpoch > 0 && curEpoch > 0 && incEpoch !== curEpoch) return incEpoch > curEpoch ? 1 : -1;
  if (incEpoch > 0 && curEpoch === 0) return 1;
  return incSeq !== curSeq ? (incSeq > curSeq ? 1 : -1) : 0;
}

const optStr = (raw: unknown): string | undefined => (typeof raw === 'string' && raw.trim() ? raw.trim() : undefined);
const posInt = (raw: unknown): number => (raw != null && raw !== '' && Number.isFinite(Number(raw)) && Number(raw) > 0 ? Math.trunc(Number(raw)) : 0);

export function parseRawPresenceEntry(raw: BotPresenceEntry | Record<string, unknown>, fallback?: BotPresenceEntry): BotPresenceEntry | null {
  const r = raw as Record<string, unknown>;
  const botId = Number(r.bot_id ?? r.botId ?? 0);
  const seq = Number(r.presence_seq ?? r.presenceSeq ?? 0);
  const rawState = r.state;
  const rawStateName = r.state_name ?? r.stateName;
  if (!botId || !Number.isFinite(seq) || (!optStr(rawStateName) && (rawState == null || String(rawState).trim() === ''))) return null;
  observeHostServerClock(r.server_now_ms ?? r.serverNowMs);

  const state = normalizePresenceState(rawState, rawStateName);
  const retain = isRetainingContextState(state);
  const turnUid = retain ? (optStr(r.turn_uid ?? r.turnUid ?? r.active_turn_uid) ?? fallback?.turnUid) : undefined;
  const localStart = retain ? convertHostTimestampToLocalMs(r.turn_started_ms ?? r.turnStartedMs) : 0;
  const turnStartedLocalMs = retain ? (localStart > 0 ? localStart : (fallback?.turnStartedLocalMs ?? 0)) : 0;
  const lastCompletedAtMs = Math.max(posInt(r.last_completed_at_ms ?? r.lastCompletedAtMs), posInt(fallback?.lastCompletedAtMs));
  const rawCanStop = r.can_stop ?? r.canStop;
  const activeTurn = posInt(r.active_turn_id ?? r.activeTurnId ?? r.turn_id);
  const activeConv = posInt(r.active_conv_id ?? r.activeConvId ?? r.conv_id);
  const waitKind = state === 'WAITING_USER' ? optStr(r.wait_kind ?? r.waitKind) : undefined;
  const waitRefId = state === 'WAITING_USER' ? optStr(r.wait_ref_id ?? r.waitRefId) : undefined;
  const errorSummary = state === 'ERROR' ? optStr(r.error_summary ?? r.errorSummary) : undefined;
  return {
    botId, state, bootEpoch: posInt(r.boot_epoch ?? r.bootEpoch), presenceSeq: seq,
    activeTurnId: retain ? (activeTurn || fallback?.activeTurnId || null) : null,
    activeConvId: retain ? (activeConv || fallback?.activeConvId || null) : null,
    execDeviceId: optStr(r.exec_device_id ?? r.execDeviceId) ?? (retain ? (fallback?.execDeviceId ?? '') : ''),
    canStop: isStoppablePresenceState(state) && (typeof rawCanStop === 'boolean' ? rawCanStop : true),
    leaseExpireMs: isBusyPresenceState(state) ? Number(r.lease_expire_ms ?? r.leaseExpireMs ?? 0) : 0,
    ...(turnUid ? { turnUid } : {}), ...(waitKind ? { waitKind } : {}), ...(waitRefId ? { waitRefId } : {}),
    ...(errorSummary ? { errorSummary } : {}), ...(lastCompletedAtMs > 0 ? { lastCompletedAtMs } : {}),
    ...(turnStartedLocalMs > 0 ? { turnStartedLocalMs } : {}), localCleared: false,
  };
}

export function hasPresenceSemanticChange(prev: BotPresenceEntry | undefined, next: BotPresenceEntry): boolean {
  if (!prev) return true;
  return prev.state !== next.state || prev.activeTurnId !== next.activeTurnId || prev.activeConvId !== next.activeConvId
    || (prev.turnUid ?? '') !== (next.turnUid ?? '') || prev.execDeviceId !== next.execDeviceId || prev.canStop !== next.canStop
    || (prev.waitKind ?? '') !== (next.waitKind ?? '') || (prev.waitRefId ?? '') !== (next.waitRefId ?? '')
    || (prev.errorSummary ?? '') !== (next.errorSummary ?? '') || (prev.lastCompletedAtMs ?? 0) !== (next.lastCompletedAtMs ?? 0)
    || Boolean(prev.localCleared) !== Boolean(next.localCleared) || (prev.presenceSeq > 0) !== (next.presenceSeq > 0);
}

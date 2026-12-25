import { clientDiagRing, extractDiagErr } from '../lib/client-diag-ring';
import { observeHostServerClock } from '../lib/server-clock';
import { rpcClient } from '../rpc/client';
import {
  deriveBackgroundStreamPhase,
  isActiveStartStreamKind,
  isSegmentResetStreamKind,
  isStreamHeartbeatPayload,
  isTerminalStreamKind,
} from './stream_metrics';
import { buildFinishedConvState } from './stream_transitions';
import type { ConvTelemetryCache, StreamPhase, TurnStreamState } from './stream_types';

export interface StreamVisibilityTracker {
  tracked: boolean;
  visibleConvIds: ReadonlySet<number>;
}

export type CoarseActiveBotPhase = 'THINKING' | 'TOOL_CALLING' | 'STREAMING';

export const BUSY_SELF_HEAL_PRESENCE_STATES = new Set([
  'STARTING',
  'THINKING',
  'TOOL_CALLING',
  'STREAMING',
]);

export function deriveCoarseBotPhase(stream: {
  phase?: string;
  optimistic?: boolean;
}): CoarseActiveBotPhase {
  const ph = (stream.phase ?? '').trim().toLowerCase();
  if (ph === 'tool_calling') return 'TOOL_CALLING';
  return stream.optimistic ||
    ph === 'sending' ||
    ph === 'thinking' ||
    ph === 'working_silent' ||
    ph === 'connecting' ||
    ph === 'waking' ||
    ph === 'session' ||
    ph === 'configuring' ||
    ph === 'ready'
    ? 'THINKING'
    : 'STREAMING';
}

export interface ActiveBotStreamIndex {
  phaseMap: Record<number, CoarseActiveBotPhase>;
  convIdByBot: Map<number, number>;
}

/**
 * P1-FE-1 / P1-FE-1B: Computes both an O(1)-readable coarse phase map and a non-reactive
 * botId -> active convId index so Sidebar / HomeOverview / BotDynamicTab never scan
 * Object.values(streamStore.byConv) on every reactive stream delta.
 */
export function computeActiveBotStreamIndex(
  byConv: Record<number, TurnStreamState>,
): ActiveBotStreamIndex {
  const chosen = new Map<
    number,
    { convId: number; optimistic: boolean; phase: CoarseActiveBotPhase }
  >();
  for (const st of Object.values(byConv)) {
    if (!st.active || !st.botId || st.botId <= 0) continue;
    const prev = chosen.get(st.botId);
    const isOpt = Boolean(st.optimistic);
    if (prev && !prev.optimistic && isOpt) continue;
    chosen.set(st.botId, { convId: st.convId, optimistic: isOpt, phase: deriveCoarseBotPhase(st) });
  }
  const phaseMap: Record<number, CoarseActiveBotPhase> = {};
  const convIdByBot = new Map<number, number>();
  for (const [botId, info] of chosen.entries()) {
    phaseMap[botId] = info.phase;
    convIdByBot.set(botId, info.convId);
  }
  return { phaseMap, convIdByBot };
}

export function computeActiveBotPhaseMap(
  byConv: Record<number, TurnStreamState>,
): Record<number, CoarseActiveBotPhase> {
  return computeActiveBotStreamIndex(byConv).phaseMap;
}

export function areCoarseBotPhaseMapsEqual(
  a: Record<number, CoarseActiveBotPhase>,
  b: Record<number, CoarseActiveBotPhase>,
): boolean {
  const keysA = Object.keys(a);
  const keysB = Object.keys(b);
  if (keysA.length !== keysB.length) return false;
  for (const k of keysA) {
    if (a[Number(k)] !== b[Number(k)]) return false;
  }
  return true;
}

export function isPresenceBusyForSelfHeal(state: string | null | undefined): boolean {
  return Boolean(state && BUSY_SELF_HEAL_PRESENCE_STATES.has(state));
}

export function tryAcquireThrottledConvWindow(
  lastAtMap: Map<number, number>,
  convId: number,
  now: number,
  cooldownMs: number,
): boolean {
  if (!convId || convId <= 0) return false;
  const prev = lastAtMap.get(convId) ?? 0;
  if (now - prev < cooldownMs) return false;
  lastAtMap.set(convId, now);
  return true;
}

export function mergeDeferredHiddenIntoByConv(
  byConv: Record<number, TurnStreamState>,
  deferredHiddenByConv: Map<number, TurnStreamState>,
): Record<number, TurnStreamState> | null {
  if (deferredHiddenByConv.size === 0) return null;
  const merged: Record<number, TurnStreamState> = { ...byConv };
  for (const [cid, st] of deferredHiddenByConv.entries()) {
    merged[cid] = st;
  }
  deferredHiddenByConv.clear();
  return merged;
}

export function buildHydratedStreamState(cur: TurnStreamState | undefined): TurnStreamState | null {
  if (!cur || (!cur.needsHydrate && !cur.lightweightOnly && !cur.backgroundDeferred)) return null;
  return { ...cur, needsHydrate: false, lightweightOnly: false, backgroundDeferred: false };
}

export const CONNECTING_GRACE_MS = 5_000;

export function isInConnectingGraceWindow(
  stream: TurnStreamState | null | undefined,
  botBusy: boolean,
  now = Date.now(),
): boolean {
  if (!stream || !stream.active) return false;
  const startedAtMs = stream.startedAtMs ?? 0;
  const withinWindow =
    startedAtMs > 0
      ? now >= startedAtMs && now - startedAtMs < CONNECTING_GRACE_MS
      : true;
  if (!withinWindow) return false;
  return stream.optimistic === true || botBusy;
}

export function buildInactiveResumeFallbackState(
  cur: TurnStreamState | undefined,
  opts?: { now?: number; botBusy?: boolean },
): TurnStreamState | null {
  if (!cur) return null;
  const now = opts?.now ?? Date.now();
  const botBusy = opts?.botBusy === true;
  if (isInConnectingGraceWindow(cur, botBusy, now)) {
    const startedAtMs = cur.startedAtMs ?? 0;
    clientDiagRing.record(
      'CLI_STRM',
      6,
      'GRACE_HOLD',
      {
        conv: cur.convId,
        ...(cur.botId > 0 ? { bot: cur.botId } : {}),
        ms: startedAtMs > 0 ? Math.max(0, now - startedAtMs) : 0,
        reason: cur.optimistic ? 'opt' : 'busy',
      },
      { coalesceKey: `conv:${cur.convId}`, nowMs: now },
    );
    return null;
  }
  if (cur.lightweightOnly || cur.backgroundDeferred) {
    return {
      ...cur,
      active: false,
      lightweightOnly: false,
      backgroundDeferred: false,
      needsHydrate: true,
    };
  }
  if (cur.active && !botBusy) {
    return {
      ...cur,
      active: false,
      lightweightOnly: false,
      backgroundDeferred: false,
      finishedAtMs: now,
    };
  }
  return null;
}

export function createStreamVisibilityTracker(): StreamVisibilityTracker {
  return { tracked: false, visibleConvIds: new Set<number>() };
}

export function updateVisibleConvIds(
  tracker: StreamVisibilityTracker,
  nextIds: ReadonlySet<number>,
  tracked: boolean,
): number[] {
  const normalized = new Set<number>();
  for (const id of nextIds) {
    if (id > 0) normalized.add(id);
  }
  if (tracker.tracked === tracked && tracker.visibleConvIds.size === normalized.size) {
    let equal = true;
    for (const id of normalized) {
      if (!tracker.visibleConvIds.has(id)) {
        equal = false;
        break;
      }
    }
    if (equal) return [];
  }
  const departed: number[] = [];
  for (const prevId of tracker.visibleConvIds) {
    if (!normalized.has(prevId)) departed.push(prevId);
  }
  tracker.tracked = tracked;
  tracker.visibleConvIds = normalized;
  return departed;
}

export function isVisibleStreamConv(
  tracker: StreamVisibilityTracker,
  convId: number,
  routedConvId: number,
): boolean {
  if (!convId || convId <= 0) return false;
  if (tracker.tracked) return tracker.visibleConvIds.has(convId);
  return routedConvId <= 0 || convId === routedConvId;
}

export function isBackgroundStreamConvFor(
  tracker: StreamVisibilityTracker,
  convId: number,
  routedConvId: number,
): boolean {
  if (!convId || convId <= 0) return false;
  return !isVisibleStreamConv(tracker, convId, routedConvId);
}

export function listVisibleConvIdsForResume(
  tracker: StreamVisibilityTracker,
  routedConvId: number,
): number[] {
  if (tracker.tracked) return Array.from(tracker.visibleConvIds);
  return routedConvId > 0 ? [routedConvId] : [];
}

export function shouldHydrateStreamOnEnter(state: TurnStreamState | null | undefined): boolean {
  if (!state) return false;
  return Boolean(state.lightweightOnly || state.needsHydrate || state.backgroundDeferred);
}

/**
 * BF-630 / #23308: Builds a lightweight background active status entry without accumulating
 * message body/thinking/blocks. Returns null when the status is already identical
 * (zero reactive store fanout on steady-state high-frequency chunks).
 */
export function buildBackgroundStreamState(
  existing: TurnStreamState | undefined,
  convId: number,
  payload: Record<string, unknown>,
  phase: StreamPhase,
  now: number,
  coldTelemetry?: ConvTelemetryCache,
): TurnStreamState | null {
  const turnId = Number(payload.turn_id ?? payload.turnId ?? 0);
  const turnUid = String(payload.turn_uid ?? payload.turnUid ?? '').trim();
  const botId = Number(payload.bot_id ?? payload.botId ?? 0);
  const resolvedBotId = botId > 0 ? botId : (existing?.botId ?? coldTelemetry?.botId ?? 0);
  const resolvedTurnId = turnId > 0 ? turnId : (existing?.turnId ?? 0);
  const resolvedTurnUid = turnUid || (existing?.turnUid ?? '');

  if (
    existing &&
    existing.active &&
    existing.lightweightOnly === true &&
    existing.needsHydrate === true &&
    existing.backgroundDeferred === true &&
    !existing.optimistic &&
    existing.phase === phase &&
    existing.botId === resolvedBotId &&
    existing.turnId === resolvedTurnId &&
    (existing.turnUid ?? '') === resolvedTurnUid
  ) {
    existing.lastHeartbeatMs = now;
    return null;
  }

  const ctxSeed = existing ?? coldTelemetry;
  return {
    turnId: resolvedTurnId,
    turnUid: resolvedTurnUid,
    convId,
    botId: resolvedBotId,
    activeMsgId: existing?.activeMsgId ?? 0,
    activeMsgUid: existing?.activeMsgUid ?? '',
    activeConvSeq: existing?.activeConvSeq ?? 0,
    active: true,
    optimistic: false,
    backgroundDeferred: true,
    lightweightOnly: true,
    needsHydrate: true,
    authoritativeTerminal: false,
    phase,
    phaseLabel: typeof payload.phase_label === 'string' ? payload.phase_label : (existing?.phaseLabel ?? ''),
    startedAtMs: existing?.active && existing.startedAtMs ? existing.startedAtMs : now,
    lastHeartbeatMs: now,
    elapsedMs: existing?.active ? (existing.elapsedMs ?? 0) : 0,
    aborted: false,
    cancelled: false,
    errorCode: '',
    errorMessage: '',
    finalMsgId: 0,
    plan: [],
    contextUsed: ctxSeed?.contextUsed ?? 0,
    contextSize: ctxSeed?.contextSize ?? 0,
    contextRatio: ctxSeed?.contextRatio ?? 0,
    contextSource: ctxSeed?.contextSource,
    contextKnown: ctxSeed?.contextKnown,
    contextModel: ctxSeed?.contextModel,
    ttftMs: ctxSeed?.ttftMs ?? 0,
    tps: ctxSeed?.tps ?? 0,
    cacheHitRate: ctxSeed?.cacheHitRate ?? 0,
    inputTokens: ctxSeed?.inputTokens ?? 0,
    outputTokens: ctxSeed?.outputTokens ?? 0,
    cachedInputTokens: ctxSeed?.cachedInputTokens ?? 0,
    costUsd: ctxSeed?.costUsd ?? 0,
  };
}

export type BackgroundStreamTransition =
  | { action: 'ignore' }
  | { action: 'heartbeat'; next: TurnStreamState | null }
  | { action: 'terminal'; botId: number; finished: TurnStreamState | null }
  | { action: 'update'; next: TurnStreamState | null; active: boolean };

export function computeBackgroundStreamTransition(
  existing: TurnStreamState | undefined,
  convId: number,
  payload: Record<string, unknown>,
  now: number,
  coldTelemetry?: ConvTelemetryCache,
): BackgroundStreamTransition {
  const kind = String(payload.kind ?? 'text');
  if (kind === 'session_handoff') return { action: 'ignore' };
  if (isStreamHeartbeatPayload(payload)) {
    if (existing?.active) {
      existing.lastHeartbeatMs = now;
      if (existing.lightweightOnly && existing.needsHydrate) {
        return { action: 'heartbeat', next: null };
      }
      return {
        action: 'heartbeat',
        next: { ...existing, lightweightOnly: true, needsHydrate: true, backgroundDeferred: true, lastHeartbeatMs: now },
      };
    }
    const seeded = buildBackgroundStreamState(existing, convId, payload, 'thinking', now, coldTelemetry);
    return { action: 'heartbeat', next: seeded };
  }
  if (isTerminalStreamKind(kind, payload)) {
    const botId = Number(payload.bot_id ?? payload.botId ?? existing?.botId ?? 0);
    let finished: TurnStreamState | null = null;
    if (existing) {
      finished = buildFinishedConvState(
        existing,
        { cancelled: kind === 'cancelled' || kind === 'aborted' },
        now,
      );
      finished.authoritativeTerminal = true;
      finished.lightweightOnly = false;
      finished.backgroundDeferred = false;
      finished.needsHydrate = true;
    } else {
      const base = buildBackgroundStreamState(undefined, convId, payload, '', now, coldTelemetry);
      if (base) {
        finished = buildFinishedConvState(base, { cancelled: kind === 'cancelled' || kind === 'aborted' }, now);
        finished.authoritativeTerminal = true;
        finished.lightweightOnly = false;
        finished.backgroundDeferred = false;
        finished.needsHydrate = true;
      }
    }
    return { action: 'terminal', botId, finished };
  }
  if (!isActiveStartStreamKind(kind) && !isSegmentResetStreamKind(kind)) {
    return { action: 'ignore' };
  }
  const next = buildBackgroundStreamState(
    existing,
    convId,
    payload,
    deriveBackgroundStreamPhase(kind, payload),
    now,
    coldTelemetry,
  );
  return { action: 'update', next, active: Boolean(next || existing?.active) };
}

export async function runSingleFlightStreamResume(
  inFlightMap: Map<number, Promise<number>>,
  convId: number | undefined,
  onHydrate: (streams: readonly Record<string, unknown>[]) => number,
  onInactiveTarget: (targetId: number) => void,
  dedup = true,
): Promise<number> {
  const targetId = convId && convId > 0 ? convId : 0;
  if (dedup && targetId > 0) {
    const existing = inFlightMap.get(targetId);
    if (existing) return existing;
  }
  let tracked: Promise<number> | null = null;
  tracked = (async (): Promise<number> => {
    const t0 = Date.now();
    try {
      const params = targetId > 0 ? { conv_id: targetId } : {};
      const res = await rpcClient.call<{
        active?: boolean;
        server_now_ms?: number;
        active_stream?: Record<string, unknown> | null;
        active_streams?: Record<string, unknown>[];
      }>('chat.stream.resume', params);
      observeHostServerClock(res.server_now_ms);
      let count = 0;
      if (Array.isArray(res.active_streams)) {
        count = onHydrate(res.active_streams);
      } else if (res.active !== false && res.active_stream && typeof res.active_stream === 'object') {
        count = onHydrate([res.active_stream]);
      } else if (targetId > 0 && res.active === false) {
        onInactiveTarget(targetId);
      }
      return count;
    } catch (err) {
      const { rc, err_name } = extractDiagErr(err, 'RESUME_ERR');
      clientDiagRing.record('CLI_STRM', 3, 'RESUME_FAIL', {
        conv: targetId,
        ms: Date.now() - t0,
        rc,
        err_name,
      });
    } finally {
      if (targetId > 0 && inFlightMap.get(targetId) === tracked) {
        inFlightMap.delete(targetId);
      }
    }
    return 0;
  })();
  if (targetId > 0) inFlightMap.set(targetId, tracked);
  return tracked;
}

export function triggerThrottledSnapshotPresenceSync(
  onPresences: (presences: Record<string, unknown>[]) => void,
): void {
  void rpcClient.call<Record<string, unknown>>('chat.snapshot', {}).then((snap) => {
    observeHostServerClock(snap?.server_now_ms ?? snap?.serverNowMs);
    if (Array.isArray(snap?.presences) && snap.presences.length > 0) {
      onPresences(snap.presences as Record<string, unknown>[]);
    }
  }).catch(() => {});
}

export interface StreamStoreTransientContext {
  watchdogTimers: Map<number, ReturnType<typeof setTimeout>>;
  optimisticTimers: Map<number, ReturnType<typeof setTimeout>>;
  heartbeatResumeAt: Map<number, number>;
  staleResyncAt: Map<number, number>;
  busySelfHealAt: Map<number, number>;
  inFlightResumeByConv: Map<number, Promise<number>>;
  deferredHiddenByConv: Map<number, TurnStreamState>;
  activeConvIdByBot: Map<number, number>;
  batcher: { dispose?: () => void; clearConv: (convId: number) => void };
}

export function clearStreamStoreTransientMaps(ctx: StreamStoreTransientContext): void {
  for (const timer of ctx.watchdogTimers.values()) clearTimeout(timer);
  ctx.watchdogTimers.clear();
  for (const timer of ctx.optimisticTimers.values()) clearTimeout(timer);
  ctx.optimisticTimers.clear();
  ctx.heartbeatResumeAt.clear();
  ctx.staleResyncAt.clear();
  ctx.busySelfHealAt.clear();
  ctx.inFlightResumeByConv.clear();
  ctx.deferredHiddenByConv.clear();
  ctx.activeConvIdByBot.clear();
  ctx.batcher.dispose?.();
}

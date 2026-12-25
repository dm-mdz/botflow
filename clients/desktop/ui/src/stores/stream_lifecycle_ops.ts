import { clientDiagRing } from '../lib/client-diag-ring';
import { isControlOnlyHost } from '../rpc/host_bridge';
import type { MessageLifecycleStatus } from './chat_types';
import type { BotPresenceState } from './presence_parser';
import { findActiveConvIdsForBotHeartbeat, reconcileInactiveBotStreams } from './stream_metrics';
import { getStreamMessageSink } from './stream_sink';
import {
  buildColdTelemetryState, buildCompactedStreamStates, buildFinishedConvState,
  buildHeartbeatTimeoutState, buildModelChangedState, buildTurnMetricUpdates,
  snapshotHotToColdTelemetry,
} from './stream_transitions';
import {
  computeBackgroundStreamTransition,
  shouldHydrateStreamOnEnter,
  tryAcquireThrottledConvWindow,
} from './stream_visibility';
import type { ConvTelemetryCache, TurnStreamState } from './stream_types';

export const CROSS_NODE_RESUME_COOLDOWN_MS = 2_000;

export interface CrossNodeUidLookup {
  hasConvId: (convId: number) => boolean;
  resolveConvIdByUid: (convUid: string) => number;
  getConvUid: (convId: number) => string;
  hasBotId: (botId: number) => boolean;
  resolveBotIdByUid: (botUid: string) => number;
  getBotUid: (botId: number) => string;
  getConvPrimaryBotId: (convId: number) => number;
  isBotBusy: (botId: number) => boolean;
}

const DEFAULT_UID_LOOKUP: CrossNodeUidLookup = {
  hasConvId: () => false,
  resolveConvIdByUid: () => 0,
  getConvUid: () => '',
  hasBotId: () => false,
  resolveBotIdByUid: () => 0,
  getBotUid: () => '',
  getConvPrimaryBotId: () => 0,
  isBotBusy: () => false,
};

let crossNodeUidLookup: CrossNodeUidLookup = DEFAULT_UID_LOOKUP;

export function setCrossNodeUidLookup(lookup: Partial<CrossNodeUidLookup> | null): void {
  crossNodeUidLookup = lookup ? { ...DEFAULT_UID_LOOKUP, ...lookup } : DEFAULT_UID_LOOKUP;
}

export function resolveConvIdByUidFallback(
  convId: number,
  convUid: string,
  byConv?: Record<number, TurnStreamState>,
): number {
  const cleanUid = convUid.trim();
  if (convId > 0 && (!cleanUid || crossNodeUidLookup.hasConvId(convId) || Boolean(byConv?.[convId]))) {
    return convId;
  }
  if (cleanUid) {
    const byLookup = crossNodeUidLookup.resolveConvIdByUid(cleanUid);
    if (byLookup > 0) return byLookup;
  }
  return convId > 0 ? convId : 0;
}

export function resolveBotIdByUidFallback(botId: number, botUid: string): number {
  const cleanUid = botUid.trim();
  if (botId > 0 && (!cleanUid || crossNodeUidLookup.hasBotId(botId))) return botId;
  if (cleanUid) {
    const byLookup = crossNodeUidLookup.resolveBotIdByUid(cleanUid);
    if (byLookup > 0) return byLookup;
  }
  return botId > 0 ? botId : 0;
}

export function resolveStreamConvIdOp(
  payload: Record<string, unknown>,
  byConv?: Record<number, TurnStreamState>,
): number {
  const rawConvId = Number(payload.conv_id ?? payload.convId ?? 0);
  const convUid = String(payload.conv_uid ?? payload.convUid ?? '').trim();
  return resolveConvIdByUidFallback(Number.isFinite(rawConvId) ? rawConvId : 0, convUid, byConv);
}

function recordCrossNodeResume(
  convId: number,
  botId: number,
  trigger: 'foreground' | 'presence_busy',
  resumed: number,
): void {
  clientDiagRing.record('CLI_STRM', 6, 'CROSS_NODE_RESUME', {
    conv: convId,
    bot: botId,
    reason: trigger,
    count: resumed,
    control_only: isControlOnlyHost(),
  });
}

export function handleForegroundResumeOp(
  host: StreamLifecycleHost,
  visibleIds: readonly number[],
  throttleMap: Map<number, number>,
): void {
  if (visibleIds.length === 0) return;
  const controlOnly = isControlOnlyHost();
  const byConv = host.getByConv();
  const now = Date.now();
  for (const cid of visibleIds) {
    if (cid <= 0) continue;
    const cur = byConv[cid];
    const botId = cur?.botId || crossNodeUidLookup.getConvPrimaryBotId(cid);
    const needResume =
      controlOnly ||
      shouldHydrateStreamOnEnter(cur) ||
      (!cur?.active && botId > 0 && crossNodeUidLookup.isBotBusy(botId));
    if (!needResume) continue;
    if (!tryAcquireThrottledConvWindow(throttleMap, cid, now, CROSS_NODE_RESUME_COOLDOWN_MS)) continue;
    void host
      .resumeActiveStreams(cid)
      .then((resumed) => {
        if (controlOnly || resumed > 0) recordCrossNodeResume(cid, botId, 'foreground', resumed);
      })
      .catch(() => undefined);
  }
}

export function onBotHeartbeatOp(
  host: StreamLifecycleHost,
  botId: number,
  activeConvId: number | null,
  activeTurnId: number | null,
  throttleMap: Map<number, number>,
): void {
  const byConv = host.getByConv();
  const now = Date.now();
  for (const cid of findActiveConvIdsForBotHeartbeat(byConv, botId, activeConvId, activeTurnId)) {
    const cur = byConv[cid];
    if (!cur) continue;
    cur.lastHeartbeatMs = now;
    host.armWatchdog(cid);
  }
  const targetCid = activeConvId && activeConvId > 0 ? activeConvId : 0;
  if (targetCid <= 0 || !isControlOnlyHost() || !host.isVisibleConv(targetCid) || byConv[targetCid]?.active) return;
  if (!tryAcquireThrottledConvWindow(throttleMap, targetCid, now, CROSS_NODE_RESUME_COOLDOWN_MS)) return;
  void host
    .resumeActiveStreams(targetCid)
    .then((resumed) => {
      recordCrossNodeResume(targetCid, botId, 'presence_busy', resumed);
    })
    .catch(() => undefined);
}

export interface FinishConvOptions {
  cancelled?: boolean;
  elapsedMs?: number;
  finalMsgId?: number;
  turnId?: number;
  turnUid?: string;
  abortReason?: string;
  isSegment?: boolean;
  msgStatus?: MessageLifecycleStatus;
}

export interface StreamLifecycleHost {
  getByConv: () => Record<number, TurnStreamState>;
  getTelemetryByConv: () => Record<number, ConvTelemetryCache>;
  getDocumentHidden: () => boolean;
  deferredHiddenByConv: Map<number, TurnStreamState>;
  isVisibleConv: (convId: number) => boolean;
  commitByConv: (next: Record<number, TurnStreamState>) => void;
  setTelemetryByConv: (next: Record<number, ConvTelemetryCache>) => void;
  clearBatcherConv: (convId: number) => void;
  flushBatcherConv: (convId: number) => void;
  resetBatcherLeadingEdge: (convId: number) => void;
  clearConvTimers: (convId: number) => void;
  armWatchdog: (convId: number) => void;
  resumeActiveStreams: (convId: number) => Promise<number>;
  clearBotLocalBusy: (botId: number, convId: number) => void;
  onTickMinuteClock: () => void;
  clearTransientConvState: (convId: number) => void;
}

export function applyBackgroundStreamStatusOp(
  host: StreamLifecycleHost, convId: number, payload: Record<string, unknown>,
): void {
  const byConv = host.getByConv();
  const hidden = host.getDocumentHidden();
  const existing = hidden ? (host.deferredHiddenByConv.get(convId) ?? byConv[convId]) : byConv[convId];
  const tr = computeBackgroundStreamTransition(existing, convId, payload, Date.now(), host.getTelemetryByConv()[convId]);
  if (tr.action === 'ignore') return;
  const writeBg = (next: TurnStreamState): void => {
    if (hidden) host.deferredHiddenByConv.set(convId, next);
    else host.commitByConv({ ...host.getByConv(), [convId]: next });
  };
  if (tr.action === 'heartbeat') {
    if (tr.next) writeBg(tr.next);
    host.armWatchdog(convId);
    return;
  }
  if (tr.action === 'terminal') {
    host.clearBatcherConv(convId);
    host.clearConvTimers(convId);
    if (tr.botId > 0) host.clearBotLocalBusy(tr.botId, convId);
    if (tr.finished) writeBg(tr.finished);
    return;
  }
  if (tr.next) writeBg(tr.next);
  if (tr.active) host.armWatchdog(convId);
}

export function finalizeWatchdogTimeoutOp(
  host: StreamLifecycleHost, convId: number, cur: TurnStreamState,
): void {
  const now = Date.now();
  const timedOut = buildHeartbeatTimeoutState(cur, now);
  host.commitByConv({ ...host.getByConv(), [convId]: timedOut });
  const prevTel = host.getTelemetryByConv();
  host.setTelemetryByConv({ ...prevTel, [convId]: snapshotHotToColdTelemetry(timedOut, prevTel[convId], now) });
  getStreamMessageSink()?.finalizeStreamingMsg(convId, {
    msgId: timedOut.activeMsgId ?? 0, turnId: timedOut.turnId,
    ...(timedOut.turnUid ? { turnUid: timedOut.turnUid } : {}), botId: timedOut.botId,
    msgStatus: 'error', finishedAtMs: now, elapsedMs: timedOut.elapsedMs,
    errorCode: timedOut.errorCode, errorMessage: timedOut.errorMessage,
  });
  if (cur.botId > 0) host.clearBotLocalBusy(cur.botId, convId);
}

export async function handleWatchdogExpiryOp(host: StreamLifecycleHost, convId: number): Promise<void> {
  const cur = host.getByConv()[convId];
  if (!cur || !cur.active) return;
  const prevHb = cur.lastHeartbeatMs ?? 0;
  // BF-643-N6: Reconcile-first watchdog — query server before aborting a long THINKING/TOOL_CALLING turn.
  const resumed = await host.resumeActiveStreams(convId);
  const latest = host.getByConv()[convId];
  if (!latest || !latest.active) return;
  if (resumed > 0 || (latest.lastHeartbeatMs ?? 0) > prevHb) {
    host.armWatchdog(convId);
    return;
  }
  finalizeWatchdogTimeoutOp(host, convId, latest);
}

export function ingestTurnMetricOp(host: StreamLifecycleHost, payload: Record<string, unknown>): void {
  const convId = Number(payload.conv_id ?? payload.convId ?? 0);
  if (!convId) return;
  const byConv = host.getByConv();
  const tel = host.getTelemetryByConv();
  // BF-638 P0-2: ALWAYS write to cold telemetryByConv; NEVER spawn an inactive ghost in byConv!
  const { nextCold, nextHot } = buildTurnMetricUpdates(convId, payload, tel[convId], byConv[convId], Date.now());
  host.setTelemetryByConv({ ...tel, [convId]: nextCold });
  if (nextHot && !(host.getDocumentHidden() && !host.isVisibleConv(convId))) {
    host.commitByConv({ ...byConv, [convId]: nextHot });
  }
}

export function applyCompactionResetOp(host: StreamLifecycleHost, convId: number, afterTokens = 0): void {
  if (!convId || convId <= 0) return;
  const byConv = host.getByConv();
  const tel = host.getTelemetryByConv();
  const { nextCold, nextHot } = buildCompactedStreamStates(convId, tel[convId], byConv[convId], afterTokens, Date.now());
  host.setTelemetryByConv({ ...tel, [convId]: nextCold });
  if (nextHot) host.commitByConv({ ...byConv, [convId]: nextHot });
}

export function hydrateConvTelemetryOp(
  host: StreamLifecycleHost, convId: number, telemetry: Record<string, unknown> | null | undefined,
): void {
  if (!convId || convId <= 0 || !telemetry || typeof telemetry !== 'object') return;
  const tel = host.getTelemetryByConv();
  const nextCold = buildColdTelemetryState(convId, tel[convId], host.getByConv()[convId], telemetry, Date.now());
  if (nextCold) host.setTelemetryByConv({ ...tel, [convId]: nextCold });
}

export function applyModelChangedOp(
  host: StreamLifecycleHost, convId: number, nextModel: string | null | undefined,
): void {
  if (!convId || convId <= 0) return;
  const tel = host.getTelemetryByConv();
  const nextCold = buildModelChangedState(tel[convId], nextModel);
  if (nextCold) host.setTelemetryByConv({ ...tel, [convId]: nextCold });
  const byConv = host.getByConv();
  const nextHot = buildModelChangedState(byConv[convId], nextModel);
  if (nextHot) host.commitByConv({ ...byConv, [convId]: nextHot });
}

export function finishConvOp(host: StreamLifecycleHost, convId: number, opts?: FinishConvOptions): void {
  if (opts?.isSegment === true) return;
  host.flushBatcherConv(convId);
  host.resetBatcherLeadingEdge(convId);
  const byConv = host.getByConv();
  const cur = byConv[convId];
  if (cur && opts?.turnUid && cur.turnUid && cur.turnUid !== opts.turnUid.trim()) return;
  if (cur && !opts?.turnUid && opts?.turnId && opts.turnId > 0 && cur.turnId > 0 && cur.turnId !== opts.turnId) return;
  host.clearConvTimers(convId);
  if (!cur) return;
  if (!cur.active && !opts?.cancelled && !opts?.finalMsgId && !opts?.msgStatus) return;
  const now = Date.now();
  const finished = buildFinishedConvState(cur, opts, now);
  host.commitByConv({ ...byConv, [convId]: finished });
  const tel = host.getTelemetryByConv();
  host.setTelemetryByConv({ ...tel, [convId]: snapshotHotToColdTelemetry(finished, tel[convId], now) });
  const resolvedMsgStatus: MessageLifecycleStatus =
    opts?.msgStatus && opts.msgStatus !== 'streaming'
      ? opts.msgStatus
      : opts?.cancelled
        ? 'aborted'
        : 'done';
  getStreamMessageSink()?.finalizeStreamingMsg(convId, {
    msgId: opts?.finalMsgId ?? cur.activeMsgId ?? 0, turnId: cur.turnId || (opts?.turnId ?? 0),
    ...(finished.turnUid ? { turnUid: finished.turnUid } : {}), botId: cur.botId,
    msgStatus: resolvedMsgStatus, finishedAtMs: finished.finishedAtMs,
    elapsedMs: finished.elapsedMs, cancelled: opts?.cancelled,
    ...(opts?.abortReason ? { abortReason: opts.abortReason } : {}),
  });
  if (!opts?.cancelled) host.onTickMinuteClock();
}

export function reconcileBotNotBusyOp(
  host: StreamLifecycleHost, botId: number, prevConvId: number | null,
  nextState: BotPresenceState, wasBusy: boolean,
): void {
  const res = reconcileInactiveBotStreams(
    host.getByConv(), botId, prevConvId, nextState, wasBusy, Date.now(), host.clearConvTimers,
  );
  if (!res) return;
  host.commitByConv(res.nextMap);
  const sink = getStreamMessageSink();
  for (const item of res.settledConvs) {
    sink?.finalizeStreamingMsg(item.convId, {
      msgId: item.state.activeMsgId ?? 0, turnId: item.state.turnId, botId: item.state.botId,
      msgStatus: nextState === 'ERROR' ? 'error' : 'done',
      finishedAtMs: item.state.finishedAtMs, elapsedMs: item.state.elapsedMs,
    });
  }
}

export function clearConvOp(host: StreamLifecycleHost, convId: number): void {
  host.clearBatcherConv(convId);
  host.clearConvTimers(convId);
  host.clearTransientConvState(convId);
  getStreamMessageSink()?.removeOptimisticPlaceholder(convId);
  const byConv = host.getByConv();
  if (convId in byConv) {
    const next = { ...byConv };
    delete next[convId];
    host.commitByConv(next);
  }
  const tel = host.getTelemetryByConv();
  if (convId in tel) {
    const nextTel = { ...tel };
    delete nextTel[convId];
    host.setTelemetryByConv(nextTel);
  }
}

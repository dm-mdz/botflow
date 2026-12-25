import { clientDiagRing } from '../lib/client-diag-ring';
import { safeContextRatio } from '../lib/format';
import { rpcClient } from '../rpc/client';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { minuteClock } from './minute_clock.svelte';
import { presenceStore, type BotPresenceState } from './presence.svelte';
import { routerStore } from './router.svelte';
import { StreamDeltaBatcher, type PendingConvDelta } from './stream_batcher';
import { applyBatchedEventsToState, applyImmediatePayloadToState } from './stream_event_apply';
import {
  applyBackgroundStreamStatusOp, applyCompactionResetOp, applyModelChangedOp, clearConvOp,
  finalizeWatchdogTimeoutOp, finishConvOp, handleForegroundResumeOp, handleWatchdogExpiryOp,
  hydrateConvTelemetryOp, ingestTurnMetricOp, onBotHeartbeatOp, reconcileBotNotBusyOp,
  resolveStreamConvIdOp, type FinishConvOptions, type StreamLifecycleHost,
} from './stream_lifecycle_ops';
import {
  createFreshTurnStreamState, extractPayloadBlockSeq,
  isActiveStartStreamKind, isNonAuthoritativeSameTurnLiveEvent, isSegmentResetStreamKind,
  isStaleStreamTurn, isStreamHeartbeatPayload, isTerminalStreamKind, resolveOrCreateTurnStreamState,
} from './stream_metrics';
import { dispatchImmediateActionToSink, getStreamMessageSink } from './stream_sink';
import {
  buildBoundActiveMsgState, buildClearedOptimisticState, buildEnsuredMsgStreamState,
  buildOptimisticEscalationState, buildOptimisticPatchState, buildUnboundDeletedMsgState,
  extractBatchableStreamChunk, mergeResumeSnapshotItems, projectColdTelemetryAsStreamState,
  snapshotHotToColdTelemetry,
} from './stream_transitions';
import {
  areCoarseBotPhaseMapsEqual, buildHydratedStreamState, buildInactiveResumeFallbackState,
  clearStreamStoreTransientMaps, computeActiveBotStreamIndex, createStreamVisibilityTracker,
  isBackgroundStreamConvFor, isPresenceBusyForSelfHeal, isVisibleStreamConv,
  listVisibleConvIdsForResume, mergeDeferredHiddenIntoByConv, runSingleFlightStreamResume,
  shouldHydrateStreamOnEnter, triggerThrottledSnapshotPresenceSync, tryAcquireThrottledConvWindow,
  updateVisibleConvIds, type CoarseActiveBotPhase,
} from './stream_visibility';
import type {
  ContextSource, ConvTelemetryCache, StreamPhase, StreamPlanItem,
  StreamTimelineBlock, StreamToolStep, TurnStreamState,
} from './stream_types';

export type {
  ContextSource, ConvTelemetryCache, StreamPhase, StreamPlanItem,
  StreamTimelineBlock, StreamToolStep, TurnStreamState,
};

export const STREAM_HEARTBEAT_TIMEOUT_MS = 120_000;
export const OPTIMISTIC_WAIT_ESCALATION_MS = 800;
export const HEARTBEAT_RESUME_COOLDOWN_MS = 3_000;
export const CANCELLING_SAFETY_TIMEOUT_MS = 5_000;

class StreamStore {
  byConv = $state<Record<number, TurnStreamState>>({});
  activeBotPhase = $state<Record<number, CoarseActiveBotPhase>>({});
  telemetryByConv = $state<Record<number, ConvTelemetryCache>>({});
  private unsubStream: (() => void) | null = null;
  private unsubMetric: (() => void) | null = null;
  private unsubWsOpen: (() => void) | null = null;
  private watchdogTimers = new Map<number, ReturnType<typeof setTimeout>>();
  private optimisticTimers = new Map<number, ReturnType<typeof setTimeout>>();
  private cancellingTimers = new Map<number, ReturnType<typeof setTimeout>>();
  private heartbeatResumeAt = new Map<number, number>();
  private staleResyncAt = new Map<number, number>();
  private busySelfHealAt = new Map<number, number>();
  private inFlightResumeByConv = new Map<number, Promise<number>>();
  private deferredHiddenByConv = new Map<number, TurnStreamState>();
  private activeConvIdByBot = new Map<number, number>();
  private documentHidden = $state(false);
  private readonly postSendProbe = new PostSendProbeScheduler();
  private visibility = createStreamVisibilityTracker();
  private batcher = new StreamDeltaBatcher((convId, batch) => this.applyBatchedDelta(convId, batch), {
    leadingEdge: true, leadingCooldownMs: 16,
  });
  private readonly lifecycleHost: StreamLifecycleHost = {
    getByConv: () => this.byConv, getTelemetryByConv: () => this.telemetryByConv,
    getDocumentHidden: () => this.documentHidden, deferredHiddenByConv: this.deferredHiddenByConv,
    isVisibleConv: (cid) => this.isVisibleConv(cid), commitByConv: (next) => this.commitByConv(next),
    setTelemetryByConv: (next) => { this.telemetryByConv = next; },
    clearBatcherConv: (cid) => this.batcher.clearConv(cid),
    flushBatcherConv: (cid) => this.batcher.flushConvNow(cid),
    resetBatcherLeadingEdge: (cid) => this.batcher.resetLeadingEdge(cid),
    clearConvTimers: (cid) => this.clearConvTimers(cid), armWatchdog: (cid) => this.armWatchdog(cid),
    resumeActiveStreams: (cid) => this.resumeActiveStreams(cid),
    clearBotLocalBusy: (botId, cid) => presenceStore.clearLocalBusy(botId, cid),
    onTickMinuteClock: () => minuteClock.tickNow(),
    clearTransientConvState: (cid) => {
      this.heartbeatResumeAt.delete(cid);
      this.staleResyncAt.delete(cid);
      this.busySelfHealAt.delete(cid);
      this.deferredHiddenByConv.delete(cid);
    },
  };

  constructor() {
    presenceStore.onBotNotBusy((botId, prevConvId, nextState, wasBusy) => {
      this.reconcileBotNotBusy(botId, prevConvId, nextState, wasBusy);
    });
    presenceStore.onBotHeartbeat((botId, activeConvId, activeTurnId) => {
      this.refreshWatchdogForBot(botId, activeConvId, activeTurnId);
    });
  }

  init(): void {
    if (!this.unsubStream) this.unsubStream = pushRouter.onTopic(TOPICS.TOPIC_TURN_STREAM, (p) => this.enqueueStreamDelta(p));
    if (!this.unsubMetric) this.unsubMetric = pushRouter.onTopic(TOPICS.TOPIC_TURN_METRIC, (p) => this.ingestTurnMetric(p));
    if (!this.unsubWsOpen) {
      this.unsubWsOpen = rpcClient.onWsOpen(() => {
        if (this.documentHidden) return;
        void (routerStore.activePane === 'home'
          ? this.resumeActiveStreams(undefined, { backgroundOnly: true })
          : this.resumeVisibleActiveStreams());
      });
    }
  }

  private clearTimerIn(map: Map<number, ReturnType<typeof setTimeout>>, convId: number): void {
    const timer = map.get(convId);
    if (timer !== undefined) { clearTimeout(timer); map.delete(convId); }
  }
  private clearWatchdog(convId: number): void { this.clearTimerIn(this.watchdogTimers, convId); }
  private clearOptimisticTimer(convId: number): void { this.clearTimerIn(this.optimisticTimers, convId); }
  private clearCancellingTimer(convId: number): void { this.clearTimerIn(this.cancellingTimers, convId); }
  private clearConvTimers(convId: number): void {
    this.clearOptimisticTimer(convId);
    this.clearWatchdog(convId);
    this.clearCancellingTimer(convId);
    this.postSendProbe.cancel(convId);
  }

  get visibleConvIds(): ReadonlySet<number> { return this.visibility.visibleConvIds; }
  setVisibleConvIds(ids: ReadonlySet<number>, tracked = true): void {
    for (const prevId of updateVisibleConvIds(this.visibility, ids, tracked)) this.batcher.clearConv(prevId);
  }
  setVisibleConv(convId: number, tracked = true): void {
    this.setVisibleConvIds(convId > 0 ? new Set([convId]) : new Set(), tracked);
  }
  clearVisibleConvOverride(): void { this.setVisibleConvIds(new Set(), false); }
  get isDocumentHidden(): boolean { return this.documentHidden; }
  isVisibleConv(convId: number): boolean { return !this.documentHidden && isVisibleStreamConv(this.visibility, convId, routerStore.convId); }
  isBackgroundStreamConv(convId: number): boolean { return isBackgroundStreamConvFor(this.visibility, convId, routerStore.convId); }
  isBackgroundDeferred(convId: number): boolean { return shouldHydrateStreamOnEnter(this.byConv[convId]); }

  private syncActiveBotPhase(): void {
    const { phaseMap, convIdByBot } = computeActiveBotStreamIndex(this.byConv);
    this.activeConvIdByBot = convIdByBot;
    if (!areCoarseBotPhaseMapsEqual(this.activeBotPhase, phaseMap)) this.activeBotPhase = phaseMap;
  }

  getActiveConvIdForBot(botId: number): number { return this.activeConvIdByBot.get(botId) ?? 0; }
  private commitByConv(next: Record<number, TurnStreamState>): void { this.byConv = next; this.syncActiveBotPhase(); }

  setDocumentHidden(hidden: boolean): void {
    if (this.documentHidden === hidden) return;
    this.documentHidden = hidden;
    this.batcher.setDocumentHidden(hidden);
    if (hidden) {
      for (const timer of this.watchdogTimers.values()) clearTimeout(timer);
      this.watchdogTimers.clear();
      this.postSendProbe.cancelAll();
      return;
    }
    const merged = mergeDeferredHiddenIntoByConv(this.byConv, this.deferredHiddenByConv);
    if (merged) this.commitByConv(merged);
    const visibleIds = listVisibleConvIdsForResume(this.visibility, routerStore.convId);
    handleForegroundResumeOp(this.lifecycleHost, visibleIds, this.busySelfHealAt);
  }

  requestVisibleBusySelfHealResume(convId: number): boolean {
    if (!this.isVisibleConv(convId) || this.byConv[convId]?.active) return false;
    if (!tryAcquireThrottledConvWindow(this.busySelfHealAt, convId, Date.now(), HEARTBEAT_RESUME_COOLDOWN_MS)) return false;
    void this.resumeActiveStreams(convId, { dedup: true });
    return true;
  }

  markHydrated(convId: number): void {
    this.deferredHiddenByConv.delete(convId);
    const next = buildHydratedStreamState(this.byConv[convId]);
    if (next) this.commitByConv({ ...this.byConv, [convId]: next });
  }

  private triggerThrottledPresenceAndStreamResync(convId: number): void {
    if (this.isBackgroundStreamConv(convId)) return;
    if (!tryAcquireThrottledConvWindow(this.staleResyncAt, convId, Date.now(), HEARTBEAT_RESUME_COOLDOWN_MS)) return;
    void this.resumeActiveStreams(convId);
    triggerThrottledSnapshotPresenceSync((presences) => presenceStore.applySnapshotPresence(presences));
  }

  beginOptimisticSend(
    convId: number, opts?: { botId?: number; baselineMsgId?: number; baselineConvSeq?: number },
  ): boolean {
    if (!convId || convId <= 0) return false;
    const existing = this.byConv[convId];
    if (existing?.active) return false;
    const now = Date.now();
    this.clearOptimisticTimer(convId);
    this.batcher.resetLeadingEdge(convId);
    const botId = opts?.botId && opts.botId > 0 ? opts.botId : (existing?.botId ?? this.telemetryByConv[convId]?.botId ?? 0);
    const next = createFreshTurnStreamState({
      convId, turnId: 0, turnUid: '', botId, active: true, optimistic: true,
      baselineMsgId: opts?.baselineMsgId ?? 0, baselineConvSeq: opts?.baselineConvSeq ?? 0,
      phase: 'sending', now, existing, coldTelemetry: this.telemetryByConv[convId], resetMetrics: true,
    });
    this.commitByConv({ ...this.byConv, [convId]: next });
    this.armWatchdog(convId);
    const timer = setTimeout(() => {
      this.optimisticTimers.delete(convId);
      const escalated = buildOptimisticEscalationState(this.byConv[convId]);
      if (escalated) this.commitByConv({ ...this.byConv, [convId]: escalated });
    }, OPTIMISTIC_WAIT_ESCALATION_MS);
    this.optimisticTimers.set(convId, timer);
    return true;
  }

  updateOptimisticSend(
    convId: number,
    patch: { turnId?: number; turnUid?: string; msgId?: number; msgUid?: string; baselineMsgId?: number; baselineConvSeq?: number },
  ): void {
    const cur = this.byConv[convId];
    if (!cur || !cur.active || !cur.optimistic) return;
    this.commitByConv({ ...this.byConv, [convId]: buildOptimisticPatchState(cur, patch).next });
  }

  clearOptimistic(convId: number): void {
    this.clearOptimisticTimer(convId);
    this.postSendProbe.cancel(convId);
    getStreamMessageSink()?.removeOptimisticPlaceholder(convId);
    const cur = this.byConv[convId];
    if (!cur || !cur.optimistic) return;
    this.clearWatchdog(convId);
    this.commitByConv({ ...this.byConv, [convId]: buildClearedOptimisticState(cur) });
  }

  schedulePostSendProbe(convId: number, opts: PostSendProbeOptions = {}): void {
    if (!convId || convId <= 0) return;
    if (this.byConv[convId]?.active) this.armWatchdog(convId);
    this.postSendProbe.schedule(convId, opts, () => this.byConv[convId], () => this.resumeActiveStreams(convId, { dedup: true }));
  }

  bindActiveMsgId(convId: number, msgId: number, turnId = 0, convSeq = 0, msgUid = '', turnUid = ''): void {
    if (!convId || convId <= 0 || msgId <= 0) return;
    const next = buildBoundActiveMsgState(this.byConv[convId], msgId, turnId, convSeq, msgUid, turnUid);
    if (next) this.commitByConv({ ...this.byConv, [convId]: next });
  }

  unbindDeletedMsg(convId: number, msgId: number): void {
    if (!convId || convId <= 0 || msgId <= 0) return;
    const next = buildUnboundDeletedMsgState(this.byConv[convId], msgId);
    if (next) this.commitByConv({ ...this.byConv, [convId]: next });
  }

  ensureStreamingStateForMsg(
    convId: number, msgId: number, turnId = 0, botId = 0, convSeq = 0, msgUid = '', turnUid = '',
  ): void {
    if (!convId || convId <= 0 || msgId <= 0) return;
    const cur = this.ensureState(convId, turnId, botId, true, true, msgId, convSeq, turnUid, msgUid);
    this.commitByConv({ ...this.byConv, [convId]: buildEnsuredMsgStreamState(cur, msgId, convSeq, msgUid, turnUid) });
    this.armWatchdog(convId);
  }

  private armWatchdog(convId: number): void {
    this.clearWatchdog(convId);
    if (this.documentHidden) return;
    const timer = setTimeout(() => {
      this.watchdogTimers.delete(convId);
      const cur = this.byConv[convId];
      if (!cur || !cur.active) return;
      if (cur.botId > 0 && presenceStore.isBusy(cur.botId)) void handleWatchdogExpiryOp(this.lifecycleHost, convId);
      else finalizeWatchdogTimeoutOp(this.lifecycleHost, convId, cur);
    }, STREAM_HEARTBEAT_TIMEOUT_MS);
    this.watchdogTimers.set(convId, timer);
  }

  private ensureState(
    convId: number, turnId: number, botId: number, defaultActive = true,
    resetIfInactive = false, msgId = 0, convSeq = 0, turnUid = '', msgUid = '',
  ): TurnStreamState {
    return resolveOrCreateTurnStreamState({
      existing: this.byConv[convId], coldTelemetry: this.telemetryByConv[convId],
      convId, turnId, turnUid, botId, msgId, msgUid, convSeq, defaultActive, resetIfInactive, now: Date.now(),
    });
  }

  private isBotBusyForTurn(botId: number, existing: TurnStreamState | undefined, turnUid: string): boolean {
    const resolvedBotId = botId > 0 ? botId : (existing?.botId ?? 0);
    if (!resolvedBotId || !presenceStore.isBusy(resolvedBotId)) return false;
    const p = presenceStore.get(resolvedBotId);
    return !(turnUid && p.turnUid && p.turnUid !== turnUid);
  }

  private applyBatchedDelta(convId: number, batch: PendingConvDelta): void {
    const existing = this.byConv[convId];
    const botBusy = this.isBotBusyForTurn(batch.botId, existing, batch.turnUid);
    if (isStaleStreamTurn(existing, batch.turnId, false, batch.turnUid, { kind: 'delta', botBusyOnSameTurn: botBusy })) return;
    const cur = this.ensureState(convId, batch.turnId, batch.botId, true, true, batch.msgId, batch.convSeq, batch.turnUid, batch.msgUid);
    this.clearOptimisticTimer(convId);
    this.postSendProbe.cancel(convId);
    const next = applyBatchedEventsToState(cur, batch);
    this.armWatchdog(convId);
    this.commitByConv({ ...this.byConv, [convId]: next });
    getStreamMessageSink()?.applyStreamingDelta({
      convId, msgId: next.activeMsgId ?? batch.msgId, ...(next.activeMsgUid ? { msgUid: next.activeMsgUid } : {}),
      convSeq: next.activeConvSeq ?? batch.convSeq, turnId: next.turnId, ...(next.turnUid ? { turnUid: next.turnUid } : {}),
      botId: next.botId, events: batch.events, now: batch.lastNowMs,
    });
  }

  private touchStreamHeartbeat(convId: number, turnId = 0, turnUid = ''): boolean {
    if (!this.isVisibleConv(convId)) {
      applyBackgroundStreamStatusOp(this.lifecycleHost, convId, { conv_id: convId, turn_id: turnId, turn_uid: turnUid, kind: 'heartbeat' });
      return false;
    }
    const cur = this.byConv[convId];
    if (!cur || !cur.active) {
      const now = Date.now();
      if (now - (this.heartbeatResumeAt.get(convId) ?? 0) >= HEARTBEAT_RESUME_COOLDOWN_MS) {
        this.heartbeatResumeAt.set(convId, now);
        clientDiagRing.record('CLI_STRM', 4, 'HB_SELFHEAL', { conv: convId, stale_ms: cur?.lastHeartbeatMs ? Math.max(0, now - cur.lastHeartbeatMs) : 0 });
        void this.resumeActiveStreams(convId);
      }
      return false;
    }
    if ((turnUid && cur.turnUid && cur.turnUid !== turnUid) || (!turnUid && turnId > 0 && cur.turnId > 0 && cur.turnId !== turnId)) return false;
    cur.lastHeartbeatMs = Date.now();
    this.postSendProbe.cancel(convId);
    this.armWatchdog(convId);
    return true;
  }

  private refreshWatchdogForBot(botId: number, activeConvId: number | null, activeTurnId: number | null): void {
    onBotHeartbeatOp(this.lifecycleHost, botId, activeConvId, activeTurnId, this.busySelfHealAt);
  }

  private handleStreamDeltaPreamble(payload: Record<string, unknown>): number {
    const convId = resolveStreamConvIdOp(payload, this.byConv);
    if (!convId) return 0;
    if (this.isBackgroundStreamConv(convId)) { applyBackgroundStreamStatusOp(this.lifecycleHost, convId, payload); return 0; }
    if (isStreamHeartbeatPayload(payload)) {
      this.touchStreamHeartbeat(convId, Number(payload.turn_id ?? payload.turnId ?? 0), String(payload.turn_uid ?? payload.turnUid ?? '').trim());
      return 0;
    }
    return String(payload.kind ?? 'text') === 'session_handoff' ? 0 : convId;
  }

  enqueueStreamDelta(payload: Record<string, unknown>): void {
    const convId = this.handleStreamDeltaPreamble(payload);
    if (!convId) return;
    const batchable = extractBatchableStreamChunk(payload);
    if (batchable) {
      const existing = this.byConv[convId];
      const botBusy = this.isBotBusyForTurn(Number(payload.bot_id ?? payload.botId ?? 0), existing, batchable.turnUid);
      if (!botBusy && isNonAuthoritativeSameTurnLiveEvent(existing, batchable.turnUid, batchable.kind)) {
        this.triggerThrottledPresenceAndStreamResync(convId);
      }
      if (isStaleStreamTurn(existing, batchable.turnId, false, batchable.turnUid, { kind: batchable.kind, botBusyOnSameTurn: botBusy })) return;
      this.batcher.enqueue(convId, batchable.kind, batchable.chunk, payload, Date.now(), extractPayloadBlockSeq(payload));
      return;
    }
    this.batcher.flushConvNow(convId);
    this.applyImmediateDelta(payload);
  }

  ingestStreamDelta(payload: Record<string, unknown>): void {
    const convId = this.handleStreamDeltaPreamble(payload);
    if (!convId) return;
    this.batcher.flushConvNow(convId);
    this.applyImmediateDelta(payload);
  }

  private applyImmediateDelta(payload: Record<string, unknown>): void {
    const convId = resolveStreamConvIdOp(payload, this.byConv);
    if (!convId) return;
    const turnId = Number(payload.turn_id ?? payload.turnId ?? 0);
    const turnUid = String(payload.turn_uid ?? payload.turnUid ?? '').trim();
    const botId = Number(payload.bot_id ?? payload.botId ?? 0);
    const msgId = Number(payload.msg_id ?? payload.msgId ?? 0);
    const msgUid = String(payload.msg_uid ?? payload.msgUid ?? '').trim();
    const convSeq = Number(payload.conv_seq ?? payload.convSeq ?? 0);
    const kind = String(payload.kind ?? 'text');
    const isTerminal = isTerminalStreamKind(kind, payload);
    const allowTerminalSameTurn = isTerminal || kind === 'ACP_U_USAGE' || kind === 'compaction';
    const existing = this.byConv[convId];
    const botBusy = this.isBotBusyForTurn(botId, existing, turnUid);
    if (!botBusy && isNonAuthoritativeSameTurnLiveEvent(existing, turnUid, kind)) {
      this.triggerThrottledPresenceAndStreamResync(convId);
    }
    if (isStaleStreamTurn(existing, turnId, allowTerminalSameTurn, turnUid, { kind, botBusyOnSameTurn: botBusy })) return;
    this.postSendProbe.cancel(convId);

    const activeEvent = isActiveStartStreamKind(kind);
    const cur = this.ensureState(convId, turnId, botId, activeEvent || isSegmentResetStreamKind(kind), activeEvent, msgId, convSeq, turnUid, msgUid);
    const now = Date.now();
    const existingMsg = getStreamMessageSink()?.getStreamingMessage(convId, cur.activeMsgId, cur.turnId);
    const { next, clearOptimistic, chatAction } = applyImmediatePayloadToState(cur, payload, now, (existingMsg?.toolSteps?.length ?? 0) + 1);
    if (clearOptimistic) this.clearOptimisticTimer(convId);
    if (next.active) {
      this.armWatchdog(convId);
    } else {
      this.clearWatchdog(convId);
      this.telemetryByConv = { ...this.telemetryByConv, [convId]: snapshotHotToColdTelemetry(next, this.telemetryByConv[convId], now) };
      const clearBotId = next.botId || cur.botId;
      if (isTerminal && clearBotId > 0) presenceStore.clearLocalBusy(clearBotId, convId);
      if (!next.aborted && !next.cancelled && !next.errorMessage && next.finishedAtMs && next.finishedAtMs > 0) minuteClock.tickNow();
    }
    this.commitByConv({ ...this.byConv, [convId]: next });
    dispatchImmediateActionToSink(convId, chatAction, now);
  }

  hydrateResumeSnapshot(rawStreams: readonly Record<string, unknown>[], opts?: { backgroundOnly?: boolean }): number {
    if (!Array.isArray(rawStreams) || rawStreams.length === 0) return 0;
    const { nextMap, updated, activeConvIds, messages } = mergeResumeSnapshotItems(
      this.byConv, rawStreams, (cid) => this.batcher.flushConvNow(cid), this.telemetryByConv,
    );
    for (const cid of activeConvIds) {
      this.postSendProbe.cancel(cid);
      this.armWatchdog(cid);
      const st = nextMap[cid];
      if (st) {
        const bg = opts?.backgroundOnly ? true : this.isBackgroundStreamConv(cid);
        st.backgroundDeferred = bg; st.lightweightOnly = bg; st.needsHydrate = bg;
      }
      if (st?.active && st.botId > 0) {
        presenceStore.restoreBusyFromActiveStream(st.botId, cid, st.turnId, st.turnUid, st.phase);
      }
    }
    if (updated > 0) this.commitByConv(nextMap);
    const sink = getStreamMessageSink();
    for (const msg of messages) {
      if (!opts?.backgroundOnly && !this.isBackgroundStreamConv(msg.convId)) sink?.hydrateStreamingSnapshot(msg);
    }
    return updated;
  }

  async resumeVisibleActiveStreams(): Promise<number> {
    const ids = listVisibleConvIdsForResume(this.visibility, routerStore.convId);
    return ids.length === 0 ? 0 : (await Promise.all(ids.map((cid) => this.resumeActiveStreams(cid)))).reduce((s, n) => s + n, 0);
  }

  async resumeActiveStreams(convId?: number, opts?: { dedup?: boolean; backgroundOnly?: boolean }): Promise<number> {
    return runSingleFlightStreamResume(
      this.inFlightResumeByConv, convId, (streams) => this.hydrateResumeSnapshot(streams, opts),
      (targetId) => {
        const cur = this.byConv[targetId];
        const botBusy = Boolean(cur?.botId && isPresenceBusyForSelfHeal(presenceStore.get(cur.botId).state));
        const next = buildInactiveResumeFallbackState(cur, { now: Date.now(), botBusy });
        if (next) {
          if (!next.active) this.clearConvTimers(targetId);
          this.commitByConv({ ...this.byConv, [targetId]: next });
        }
      },
      opts?.dedup ?? true,
    );
  }

  flushPending(convId?: number): void { if (convId !== undefined) this.batcher.flushConvNow(convId); else this.batcher.flushAll(); }
  getSnapshot(convId: number): TurnStreamState | null { this.batcher.flushConvNow(convId); return this.get(convId); }
  ingestTurnMetric(payload: Record<string, unknown>): void { ingestTurnMetricOp(this.lifecycleHost, payload); }
  applyCompactionReset(convId: number, afterTokens = 0): void { applyCompactionResetOp(this.lifecycleHost, convId, afterTokens); }
  hydrateConvTelemetry(convId: number, telemetry: Record<string, unknown> | null | undefined): void { hydrateConvTelemetryOp(this.lifecycleHost, convId, telemetry); }
  onModelChanged(convId: number, nextModel: string | null | undefined): void { applyModelChangedOp(this.lifecycleHost, convId, nextModel); }

  markCancelling(convId: number): void {
    this.batcher.flushConvNow(convId);
    const cur = this.byConv[convId];
    if (!cur || !cur.active) return;
    this.commitByConv({ ...this.byConv, [convId]: { ...cur, phase: 'cancelling', phaseLabel: '正在停止当前生成…' } });
    this.clearCancellingTimer(convId);
    const timer = setTimeout(() => {
      this.cancellingTimers.delete(convId);
      const latest = this.byConv[convId];
      if (!latest?.active || latest.phase !== 'cancelling') return;
      if ((latest.turnId ?? 0) <= 0 || (latest.botId ?? 0) <= 0) {
        this.finishConv(convId, { cancelled: true });
        return;
      }
      void this.resumeActiveStreams(convId, { dedup: false }).finally(() => {
        const after = this.byConv[convId];
        if (after?.active && after.phase === 'cancelling') {
          this.finishConv(convId, { cancelled: true });
        }
      });
    }, CANCELLING_SAFETY_TIMEOUT_MS);
    this.cancellingTimers.set(convId, timer);
  }

  finishConv(convId: number, opts?: FinishConvOptions): void { finishConvOp(this.lifecycleHost, convId, opts); }
  reconcileBotNotBusy(botId: number, prevConvId: number | null, nextState: BotPresenceState, wasBusy: boolean): void {
    reconcileBotNotBusyOp(this.lifecycleHost, botId, prevConvId, nextState, wasBusy);
  }
  clearConv(convId: number): void { clearConvOp(this.lifecycleHost, convId); }

  resetForHostSwitch(): void {
    this.postSendProbe.cancelAll();
    for (const timer of this.cancellingTimers.values()) clearTimeout(timer);
    this.cancellingTimers.clear();
    clearStreamStoreTransientMaps({
      watchdogTimers: this.watchdogTimers, optimisticTimers: this.optimisticTimers,
      heartbeatResumeAt: this.heartbeatResumeAt, staleResyncAt: this.staleResyncAt,
      busySelfHealAt: this.busySelfHealAt, inFlightResumeByConv: this.inFlightResumeByConv,
      deferredHiddenByConv: this.deferredHiddenByConv, activeConvIdByBot: this.activeConvIdByBot, batcher: this.batcher,
    });
    this.byConv = {}; this.activeBotPhase = {}; this.telemetryByConv = {};
  }

  getHot(convId: number): TurnStreamState | null { return this.byConv[convId] ?? null; }
  getTelemetry(convId: number): ConvTelemetryCache | null { return this.telemetryByConv[convId] ?? null; }
  get(convId: number): TurnStreamState | null {
    return this.byConv[convId] ?? (this.telemetryByConv[convId] ? projectColdTelemetryAsStreamState(this.telemetryByConv[convId]!) : null);
  }
  getContextRatio(convId: number): number {
    const st = this.byConv[convId] ?? this.telemetryByConv[convId];
    return st ? safeContextRatio(st.contextUsed, st.contextSize) : 0;
  }
}

export const POST_SEND_PROBE_MS = 5_000;

export interface PostSendProbeOptions {
  turnId?: number;
  onFallbackReload?: () => Promise<unknown> | void;
  hasNewReply?: () => boolean;
}

export interface PostSendProbeJob {
  armedAtMs: number;
  shouldSkip: () => boolean;
  onProbe: () => Promise<void> | void;
}

export function isPostSendProbeSatisfied(
  cur: TurnStreamState | undefined,
  armedAtMs: number,
  hasNewReply?: () => boolean,
): boolean {
  if (hasNewReply?.()) return true;
  return Boolean(cur?.active && !cur.optimistic && (cur.lastHeartbeatMs ?? 0) >= armedAtMs);
}

export class PostSendProbeScheduler {
  private readonly timers = new Map<number, ReturnType<typeof setTimeout>>();
  private readonly delayMs: number;

  constructor(delayMs = POST_SEND_PROBE_MS) {
    this.delayMs = delayMs;
  }

  arm(convId: number, job: PostSendProbeJob): void {
    if (!convId || convId <= 0) return;
    this.cancel(convId);
    const timer = setTimeout(() => {
      if (this.timers.get(convId) !== timer) return;
      this.timers.delete(convId);
      if (job.shouldSkip()) return;
      void Promise.resolve(job.onProbe()).catch(() => undefined);
    }, this.delayMs);
    this.timers.set(convId, timer);
  }

  schedule(
    convId: number,
    opts: PostSendProbeOptions,
    getHot: () => TurnStreamState | undefined,
    resumeActive: () => Promise<number>,
  ): void {
    const armedAtMs = Date.now();
    const shouldSkip = (): boolean => isPostSendProbeSatisfied(getHot(), armedAtMs, opts.hasNewReply);
    this.arm(convId, {
      armedAtMs,
      shouldSkip,
      onProbe: async () => {
        const resumed = await resumeActive();
        if (resumed === 0 && !shouldSkip()) await opts.onFallbackReload?.();
      },
    });
  }

  cancel(convId: number): void {
    const timer = this.timers.get(convId);
    if (timer !== undefined) {
      clearTimeout(timer);
      this.timers.delete(convId);
    }
  }

  cancelAll(): void {
    for (const timer of this.timers.values()) clearTimeout(timer);
    this.timers.clear();
  }
}

export const streamStore = new StreamStore();

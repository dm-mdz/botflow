import { reconcileEmptyResumeSnapshot, STREAM_RESUME_COOLDOWN_MS, StreamResumeSingleflight, type StreamRolloverFenceState } from '@botflow/core/state/chat';
import { clientDiagRing } from '../lib/client_diag_ring';
import { safeContextRatio } from '../lib/format';
import { rpcClient } from '../rpc/client';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { minuteClock } from './minute_clock.svelte';
import { presenceStore, type BotPresenceState } from './presence.svelte';
import { routerStore } from './router.svelte';
import { StreamDeltaBatcher, type PendingConvDelta } from './stream_batcher';
import { applyStreamEvent, applyTurnSnapshotToState, isCardSegmentPayload, isStaleDeltaForState, reconcileInactiveBotStreamsInMap } from './stream_event_apply';
import { applyInlineTurnMetrics, computeActiveBotStreamIndex, createFreshTurnStreamState, evaluateRolloverFenceInMap, extractReplacedMsgId, getConvPrimaryBotId, getStreamMessageSink, isInConnectingGraceWindow, isPresenceBusyForSelfHeal, projectColdTelemetryAsStreamState, resolveConvIdByUidFallback, resolveSweepStatus, snapshotHotToColdTelemetry, tryAcquireThrottledConvWindow, type CoarseActiveBotPhase, type FinishConvOptions } from './stream_turn_helpers';
import type { ContextSource, ConvTelemetryCache, StreamPhase, StreamPlanItem, StreamTimelineBlock, StreamToolStep, TurnStreamState } from './stream_types';
export type { ContextSource, ConvTelemetryCache, StreamPhase, StreamPlanItem, StreamTimelineBlock, StreamToolStep, TurnStreamState };
export const STREAM_HEARTBEAT_TIMEOUT_MS = 120_000;
export const HEARTBEAT_RESUME_COOLDOWN_MS = 3_000;
export const POST_SEND_PROBE_MS = 5_000;
const GLOBAL_RESUME_KEY = Number.MAX_SAFE_INTEGER;
class StreamStore {
  byConv = $state<Record<number, TurnStreamState>>({});
  activeBotPhase = $state<Record<number, CoarseActiveBotPhase>>({});
  telemetryByConv = $state<Record<number, ConvTelemetryCache>>({});
  private documentHidden = $state(false);
  private inited = false;
  private visibleTracked = false;
  private visibleIds = new Set<number>();
  private activeConvIdByBot = new Map<number, number>();
  private optimisticTimers = new Map<number, ReturnType<typeof setTimeout>>();
  private cancellingTimers = new Map<number, ReturnType<typeof setTimeout>>();
  private busySelfHealAt = new Map<number, number>();
  private seqState = new Map<number, { seq: number; epoch: number }>();
  private rolloverFences = new Map<number, StreamRolloverFenceState>();
  private deferredHiddenByConv = new Map<number, TurnStreamState>();
  private pendingMetrics = new Map<number, ConvTelemetryCache>();
  private metricRafId: number | null = null;
  private lastVisibleMetricAt = new Map<number, number>();
  private resumeSf = new StreamResumeSingleflight(STREAM_RESUME_COOLDOWN_MS);
  private batcher = new StreamDeltaBatcher((cid, b) => this.flushBatch(cid, b), { leadingEdge: true, leadingCooldownMs: 16 });
  constructor() { presenceStore.onBotNotBusy((botId, prevConvId, nextState) => this.reconcileBotNotBusy(botId, prevConvId, nextState, true)); }
  init(): void {
    if (this.inited) return;
    this.inited = true;
    pushRouter.onTopic(TOPICS.TOPIC_TURN_STREAM, (p) => this.enqueueStreamDelta(p));
    pushRouter.onTopic(TOPICS.TOPIC_TURN_METRIC, (p) => this.enqueueTurnMetric(p));
    rpcClient.onWsOpen(() => { if (!this.documentHidden) void (routerStore.activePane === 'home' ? this.resumeActiveStreams(undefined, { bypassCooldown: true }) : this.resumeVisibleActiveStreams(undefined, true)); });
  }
  private cancelMetricRaf(): void {
    if (this.metricRafId !== null && typeof cancelAnimationFrame === 'function') cancelAnimationFrame(this.metricRafId);
    this.metricRafId = null;
  }
  flushPendingMetrics(onlyIds?: ReadonlySet<number>, force = false): void {
    if (!onlyIds) this.cancelMetricRaf();
    if ((!force && this.documentHidden) || this.pendingMetrics.size === 0) return;
    const now = Date.now();
    let nextTel: Record<number, ConvTelemetryCache> | null = null, nextHot: Record<number, TurnStreamState> | null = null;
    for (const [cid, c] of this.pendingMetrics) {
      if ((onlyIds && !onlyIds.has(cid)) || (!force && this.isBackgroundStreamConv(cid))) continue;
      this.pendingMetrics.delete(cid);
      this.lastVisibleMetricAt.set(cid, now);
      nextTel = { ...(nextTel ?? this.telemetryByConv), [cid]: c };
      if (this.byConv[cid]) {
        const { convId: _c, turnId: _t, turnUid: _u, botId: _b, updatedAtMs: _m, ...m } = c;
        nextHot = { ...(nextHot ?? this.byConv), [cid]: { ...this.byConv[cid]!, ...m } };
      }
    }
    if (nextTel) this.telemetryByConv = nextTel;
    if (nextHot) this.commit(nextHot);
  }
  private clearConvTimers(cid: number): void { [this.optimisticTimers, this.cancellingTimers].forEach((m) => (clearTimeout(m.get(cid)), m.delete(cid))); }
  private commit(next: Record<number, TurnStreamState>): void {
    this.byConv = next;
    const { phaseMap, convIdByBot } = computeActiveBotStreamIndex(next);
    this.activeConvIdByBot = convIdByBot;
    if (Object.keys(phaseMap).length !== Object.keys(this.activeBotPhase).length || Object.keys(phaseMap).some((k) => this.activeBotPhase[Number(k)] !== phaseMap[Number(k)])) this.activeBotPhase = phaseMap;
  }
  private patchConv(cid: number, patch: Partial<TurnStreamState>): void { if (this.byConv[cid]) this.commit({ ...this.byConv, [cid]: { ...this.byConv[cid]!, ...patch } }); }
  private resolveCid(p: Record<string, unknown>): number { return resolveConvIdByUidFallback(Number(p.conv_id ?? p.convId ?? 0), String(p.conv_uid ?? p.convUid ?? ''), this.byConv); }
  get visibleConvIds(): ReadonlySet<number> { return this.visibleIds; }
  get isDocumentHidden(): boolean { return this.documentHidden; }
  setVisibleConvIds(ids: ReadonlySet<number>, tracked = true): void {
    const next = new Set(Array.from(ids).filter((id) => id > 0));
    for (const prev of this.visibleIds) if (!next.has(prev)) this.batcher.clearConv(prev);
    this.visibleTracked = tracked;
    this.visibleIds = next;
    if (!this.documentHidden && this.pendingMetrics.size > 0) this.flushPendingMetrics(tracked ? next : undefined);
  }
  setVisibleConv(convId: number, tracked = true): void { this.setVisibleConvIds(convId > 0 ? new Set([convId]) : new Set(), tracked); }
  clearVisibleConvOverride(): void { this.setVisibleConvIds(new Set(), false); }
  isVisibleConv(convId: number): boolean { return !this.documentHidden && convId > 0 && (this.visibleTracked ? this.visibleIds.has(convId) : (routerStore.convId <= 0 || convId === routerStore.convId)); }
  isBackgroundStreamConv(convId: number): boolean { return convId > 0 && !this.isVisibleConv(convId); }
  isBackgroundDeferred(convId: number): boolean { return Boolean(this.byConv[convId]?.needsHydrate || this.byConv[convId]?.lightweightOnly || this.byConv[convId]?.backgroundDeferred); }
  getActiveConvIdForBot(botId: number): number { return this.activeConvIdByBot.get(botId) ?? 0; }
  setDocumentHidden(hidden: boolean): void {
    if (this.documentHidden === hidden) return;
    this.documentHidden = hidden;
    this.batcher.setDocumentHidden(hidden);
    if (hidden) return this.cancelMetricRaf();
    if (this.deferredHiddenByConv.size > 0) this.commit({ ...this.byConv, ...Object.fromEntries(this.deferredHiddenByConv.entries()) });
    this.deferredHiddenByConv.clear();
    this.flushPendingMetrics();
    const ids = this.visibleTracked ? Array.from(this.visibleIds) : (routerStore.convId > 0 ? [routerStore.convId] : []);
    if ((typeof window !== 'undefined' && (window as { bfHost?: { isControlOnly?: boolean } }).bfHost?.isControlOnly) || ids.some((id) => Boolean(this.byConv[id]?.active || this.byConv[id]?.needsHydrate))) void this.resumeVisibleActiveStreams('foreground');
  }
  requestVisibleBusySelfHealResume(convId: number): boolean {
    if (!this.isVisibleConv(convId) || this.byConv[convId]?.active || !tryAcquireThrottledConvWindow(this.busySelfHealAt, convId, Date.now(), HEARTBEAT_RESUME_COOLDOWN_MS)) return false;
    void this.resumeActiveStreams(convId, { dedup: true, bypassCooldown: true });
    return true;
  }
  markHydrated(convId: number): void { if (this.isBackgroundDeferred(convId)) this.patchConv(convId, { needsHydrate: false, lightweightOnly: false, backgroundDeferred: false }); }
  beginOptimisticSend(convId: number, opts?: { botId?: number; baselineMsgId?: number; baselineConvSeq?: number }): boolean {
    if (convId <= 0 || this.byConv[convId]?.active) return false;
    this.clearConvTimers(convId);
    this.batcher.resetLeadingEdge(convId);
    const now = Date.now(), fresh = createFreshTurnStreamState({ convId, turnId: 0, botId: opts?.botId ?? 0, active: true, phase: 'sending', now, existing: this.byConv[convId], coldTelemetry: this.telemetryByConv[convId], optimistic: true, baselineMsgId: opts?.baselineMsgId, baselineConvSeq: opts?.baselineConvSeq });
    this.commit({ ...this.byConv, [convId]: fresh });
    getStreamMessageSink()?.beginOptimisticPlaceholder(convId, fresh.botId, now);
    this.optimisticTimers.set(convId, setTimeout(() => {
      this.optimisticTimers.delete(convId);
      if (this.byConv[convId]?.active && this.byConv[convId]!.optimistic && this.byConv[convId]!.phase === 'sending') this.patchConv(convId, { phase: 'waking', phaseLabel: '正在等待主电脑/引擎响应…' });
    }, 800));
    return true;
  }
  updateOptimisticSend(convId: number, p: { turnId?: number; turnUid?: string; msgId?: number; msgUid?: string; baselineMsgId?: number; baselineConvSeq?: number }): void { if (this.byConv[convId]?.active && this.byConv[convId]!.optimistic) this.patchConv(convId, { turnId: p.turnId && this.byConv[convId]!.turnId === 0 ? p.turnId : this.byConv[convId]!.turnId, turnUid: p.turnUid && !this.byConv[convId]!.turnUid ? p.turnUid.trim() : this.byConv[convId]!.turnUid, activeMsgId: p.msgId || this.byConv[convId]!.activeMsgId, activeMsgUid: p.msgUid?.trim() || this.byConv[convId]!.activeMsgUid, baselineMsgId: Math.max(this.byConv[convId]!.baselineMsgId ?? 0, p.baselineMsgId ?? 0), baselineConvSeq: Math.max(this.byConv[convId]!.baselineConvSeq ?? 0, p.baselineConvSeq ?? 0) }); }
  clearOptimistic(convId: number): void {
    this.clearConvTimers(convId);
    getStreamMessageSink()?.removeOptimisticPlaceholder(convId);
    if (this.byConv[convId]?.optimistic) this.patchConv(convId, { active: false, optimistic: false, phase: '', phaseLabel: '', elapsedMs: 0 });
  }
  bindActiveMsgId(convId: number, msgId: number, turnId = 0, convSeq = 0, msgUid = '', turnUid = ''): void { if (convId > 0 && msgId > 0 && this.byConv[convId]?.active) this.patchConv(convId, { activeMsgId: msgId, activeMsgUid: msgUid || this.byConv[convId]!.activeMsgUid, activeConvSeq: convSeq || this.byConv[convId]!.activeConvSeq, turnId: turnId || this.byConv[convId]!.turnId, turnUid: turnUid || this.byConv[convId]!.turnUid }); }
  unbindDeletedMsg(convId: number, msgId: number): void { if (this.byConv[convId]?.activeMsgId === msgId) this.patchConv(convId, { activeMsgId: 0, activeMsgUid: '', activeConvSeq: 0 }); }
  ensureStreamingStateForMsg(convId: number, msgId: number, turnId = 0, botId = 0, convSeq = 0, msgUid = '', turnUid = ''): void { if (convId > 0 && msgId > 0) this.commit({ ...this.byConv, [convId]: applyTurnSnapshotToState(this.byConv[convId], { conv_id: convId, msg_id: msgId, msg_uid: msgUid, turn_id: turnId, turn_uid: turnUid, bot_id: botId, conv_seq: convSeq, reason: 'phase', phase: 'connecting' }, Date.now(), this.telemetryByConv[convId]).next }); }
  private flushBatch(convId: number, batch: PendingConvDelta): void {
    if (isStaleDeltaForState(this.byConv[convId], batch.lastPayload)) return;
    this.clearConvTimers(convId);
    const res = applyStreamEvent(this.byConv[convId], { ...batch.lastPayload, event: 'turn_delta', delta_kind: batch.events[batch.events.length - 1]?.kind ?? 'text', text: '' }, batch.lastNowMs, this.telemetryByConv[convId], true);
    if (!res) return;
    this.commit({ ...this.byConv, [convId]: res.next });
    getStreamMessageSink()?.applyStreamingDelta({ convId, msgId: res.next.activeMsgId ?? 0, ...(res.next.activeMsgUid ? { msgUid: res.next.activeMsgUid } : {}), convSeq: res.next.activeConvSeq ?? 0, turnId: res.next.turnId, ...(res.next.turnUid ? { turnUid: res.next.turnUid } : {}), botId: res.next.botId, events: batch.events, now: batch.lastNowMs });
  }
  private pushEvent(payload: Record<string, unknown>, allowBatch: boolean): void {
    const cid = this.resolveCid(payload);
    if (cid <= 0) return;
    const repId = extractReplacedMsgId(payload);
    if (repId > 0) { getStreamMessageSink()?.removeMessage(cid, repId); this.unbindDeletedMsg(cid, repId); }
    const [ev, dk, kind, reason] = [payload.event, payload.delta_kind, payload.kind, payload.reason].map((v) => String(v ?? '').trim().toLowerCase());
    const isSegReset = reason === 'segment_reset' || (!ev && (kind === 'turn_segment_reset' || kind === 'segment_reset')), isTerm = reason === 'terminal' || (!ev && ['done', 'error', 'cancelled', 'canceled', 'aborted'].includes(kind));
    if (reason !== 'heartbeat' && kind !== 'heartbeat' && evaluateRolloverFenceInMap(this.rolloverFences, cid, payload, this.byConv[cid]?.turnId ?? 0, isCardSegmentPayload(payload), isSegReset, isTerm)) return;
    const epoch = Number(payload.session_epoch ?? 0);
    if (epoch > 0 && this.seqState.get(cid)?.epoch !== epoch) this.seqState.set(cid, { seq: 0, epoch });
    const effDelta: 'text' | 'thinking' | '' = (ev === 'turn_delta' || !ev) && (dk === 'text' || dk === 'thinking') ? dk : (!ev && ['text', 'delta', 'thinking'].includes(kind) ? (kind === 'thinking' ? 'thinking' : 'text') : '');
    if (allowBatch && this.isBackgroundStreamConv(cid)) {
      const base = this.documentHidden ? (this.deferredHiddenByConv.get(cid) ?? this.byConv[cid]) : this.byConv[cid];
      if (effDelta && isStaleDeltaForState(base, payload)) return;
      const nextPhase = effDelta === 'thinking' ? 'thinking' : (effDelta === 'text' ? 'streaming' : undefined);
      if (!this.documentHidden && effDelta && base?.active && base.phase === nextPhase && base.backgroundDeferred && (!payload.turn_uid || base.turnUid === String(payload.turn_uid))) return;
      const r = applyStreamEvent(base, { ...payload, conv_id: cid, ...(effDelta ? { event: 'turn_delta', delta_kind: effDelta, text: '' } : {}) }, Date.now(), this.telemetryByConv[cid], true);
      if (!r) return;
      const bgState: TurnStreamState = { ...r.next, ...(nextPhase ? { phase: nextPhase } : {}), lightweightOnly: true, needsHydrate: true, backgroundDeferred: true };
      return this.documentHidden ? void this.deferredHiddenByConv.set(cid, bgState) : this.commit({ ...this.byConv, [cid]: bgState });
    }
    if (allowBatch && effDelta && !isStaleDeltaForState(this.byConv[cid], payload)) {
      const chunk = typeof payload.text === 'string' ? payload.text : (typeof payload.delta === 'string' ? payload.delta : '');
      if (chunk) return this.batcher.enqueue(cid, effDelta, chunk, { ...payload, conv_id: cid }, Date.now(), Number.isFinite(Number(payload.block_idx ?? payload.block_seq)) ? Number(payload.block_idx ?? payload.block_seq) : undefined);
    }
    this.batcher.flushConvNow(cid);
    const seq = Number(payload.seq ?? 0), cur = this.byConv[cid], now = Date.now();
    if (ev === 'turn_delta' && seq > 0 && cur?.active && (this.seqState.get(cid)?.seq ?? 0) >= seq && String(payload.turn_uid ?? '') === (cur.turnUid ?? '')) return;
    const res = applyStreamEvent(cur, { ...payload, conv_id: cid }, now, this.telemetryByConv[cid]);
    if (!res) return;
    if (res.clearOptimistic) this.clearConvTimers(cid);
    if (ev === 'turn_delta' && seq > 0) this.seqState.set(cid, { seq, epoch: epoch || (this.seqState.get(cid)?.epoch ?? 0) });
    else if (ev === 'turn_snapshot') this.seqState.delete(cid);
    if ((!res.next.active && res.next.authoritativeTerminal) || res.next.contextSource === 'compacted') this.telemetryByConv = { ...this.telemetryByConv, [cid]: snapshotHotToColdTelemetry(res.next, this.telemetryByConv[cid], now) };
    if (!res.next.active && res.next.authoritativeTerminal) {
      if (res.next.botId > 0) presenceStore.clearLocalBusy(res.next.botId, cid);
      minuteClock.tickNow(Math.max(now, res.next.finishedAtMs ?? 0));
    }
    this.commit({ ...this.byConv, [cid]: res.next });
    if (!res.next.active && res.next.authoritativeTerminal && !res.next.cancelled) getStreamMessageSink()?.onTurnFinishedWithPendingQueue?.(cid);
  }
  enqueueStreamDelta(payload: Record<string, unknown>): void { this.pushEvent(payload, true); }
  ingestStreamDelta(payload: Record<string, unknown>): void { this.pushEvent(payload, false); }
  hydrateResumeSnapshot(rawStreams: readonly Record<string, unknown>[], opts?: { backgroundOnly?: boolean }): number {
    let updated = 0;
    const now = Date.now(), nextMap = { ...this.byConv };
    for (const item of rawStreams) {
      const cid = item && typeof item === 'object' ? resolveConvIdByUidFallback(Number(item.conv_id ?? item.convId ?? 0), String(item.conv_uid ?? item.convUid ?? ''), nextMap) : 0, itemTid = cid > 0 ? Number(item.turn_id ?? item.turnId ?? 0) : 0;
      if (cid <= 0 || (itemTid > 0 && (nextMap[cid]?.turnId ?? 0) > 0 && itemTid < nextMap[cid]!.turnId)) continue;
      this.batcher.flushConvNow(cid);
      this.clearConvTimers(cid);
      const next = (nextMap[cid] = applyTurnSnapshotToState(nextMap[cid], { ...item, conv_id: cid, event: 'turn_snapshot', reason: 'resume' }, now, this.telemetryByConv[cid], opts?.backgroundOnly === true).next);
      if (next.active && next.botId > 0) presenceStore.restoreBusyFromActiveStream(next.botId, cid, next.turnId, next.turnUid ?? '', next.phase ?? 'streaming');
      updated += 1;
    }
    if (updated > 0) this.commit(nextMap);
    return updated;
  }
  async resumeVisibleActiveStreams(reason?: string, bypassCooldown = false): Promise<number> {
    let total = 0;
    for (const cid of this.visibleTracked ? Array.from(this.visibleIds) : (routerStore.convId > 0 ? [routerStore.convId] : [])) {
      const n = await (bypassCooldown ? this.resumeActiveStreams(cid, { bypassCooldown: true }) : this.resumeActiveStreams(cid));
      total += n;
      if (reason && typeof window !== 'undefined' && (window as { bfHost?: { isControlOnly?: boolean } }).bfHost?.isControlOnly) clientDiagRing.record('CLI_STRM', 6, 'CROSS_NODE_RESUME', { conv: cid, reason, count: n });
    }
    return total;
  }
  async resumeActiveStreams(convId?: number, opts?: { dedup?: boolean; backgroundOnly?: boolean; bypassCooldown?: boolean }): Promise<number> {
    const key = convId && convId > 0 ? convId : 0;
    return this.resumeSf.run(key > 0 ? key : GLOBAL_RESUME_KEY, Date.now(), key === 0 || opts?.bypassCooldown === true || opts?.dedup === false, async () => {
      const res = await rpcClient.call<Record<string, unknown>>('chat.stream.resume', key > 0 ? { conv_id: key } : {}).catch((err) => (clientDiagRing.record('CLI_STRM', 3, 'RESUME_FAIL', { conv: key, rc: Number((err as { code?: number })?.code ?? -1) }), null));
      const list = !res ? [] : Array.isArray(res.active_streams) ? (res.active_streams as Record<string, unknown>[]) : (res.active_stream && typeof res.active_stream === 'object' ? [res.active_stream as Record<string, unknown>] : (res.active === true ? [res] : []));
      if (list.length > 0) return this.hydrateResumeSnapshot(list, opts);
      if (key > 0 && this.rolloverFences.has(key)) this.rolloverFences.set(key, reconcileEmptyResumeSnapshot(this.rolloverFences.get(key)!, this.byConv[key]?.activeMsgId ? [this.byConv[key]!.activeMsgId!] : [], Date.now()).nextFence);
      const botBusy = (this.byConv[key]?.botId || (key > 0 ? getConvPrimaryBotId(key) : 0)) > 0 && isPresenceBusyForSelfHeal(presenceStore.get(this.byConv[key]?.botId || getConvPrimaryBotId(key)).state);
      if (res && key > 0 && this.byConv[key]?.active && !botBusy && !isInConnectingGraceWindow(this.byConv[key], botBusy, Date.now())) this.finishConv(key);
      return 0;
    }, () => Date.now());
  }
  flushPending(convId?: number): void {
    convId !== undefined ? this.batcher.flushConvNow(convId) : this.batcher.flushAll();
    this.flushPendingMetrics(convId !== undefined ? new Set([convId]) : undefined);
  }
  enqueueTurnMetric(payload: Record<string, unknown>): void { this.ingestTurnMetric(payload, { coalesceVisible: true }); }
  ingestTurnMetric(payload: Record<string, unknown>, opts?: { immediate?: boolean; coalesceVisible?: boolean }): void {
    const cid = this.resolveCid(payload);
    if (cid <= 0) return;
    const now = Date.now(), cold: ConvTelemetryCache = { ...(this.pendingMetrics.get(cid) ?? this.telemetryByConv[cid] ?? { convId: cid, turnId: Number(payload.turn_id ?? 0) || 0, turnUid: String(payload.turn_uid ?? ''), botId: Number(payload.bot_id ?? 0) || 0, contextUsed: 0, contextSize: 0, contextRatio: 0, ttftMs: 0, tps: 0, cacheHitRate: 0, updatedAtMs: now }), updatedAtMs: now };
    applyInlineTurnMetrics(cold, payload);
    this.pendingMetrics.set(cid, cold);
    if (!opts?.immediate && (this.documentHidden || this.isBackgroundStreamConv(cid))) return;
    if (opts?.coalesceVisible && typeof requestAnimationFrame === 'function' && (this.metricRafId !== null || now - (this.lastVisibleMetricAt.get(cid) ?? 0) < 16)) return void (this.metricRafId ??= requestAnimationFrame(() => this.flushPendingMetrics()));
    this.flushPendingMetrics(new Set([cid]), opts?.immediate === true);
  }
  applyCompactionReset(convId: number, afterTokens = 0): void {
    const s = Math.max(0, Number.isFinite(afterTokens) ? afterTokens : 0), fn = <T extends { contextSize: number }>(t: T) => ({ ...t, contextUsed: s, contextKnown: true, contextSource: 'compacted' as const, contextRatio: safeContextRatio(s, t.contextSize) });
    if (this.byConv[convId]) this.commit({ ...this.byConv, [convId]: fn(this.byConv[convId]!) });
    const base = this.telemetryByConv[convId] ?? this.pendingMetrics.get(convId) ?? { convId, turnId: this.byConv[convId]?.turnId ?? 0, turnUid: this.byConv[convId]?.turnUid ?? '', botId: this.byConv[convId]?.botId ?? 0, contextUsed: 0, contextSize: this.byConv[convId]?.contextSize ?? 0, contextRatio: 0, ttftMs: 0, tps: 0, cacheHitRate: 0, updatedAtMs: Date.now() };
    this.pendingMetrics.delete(convId);
    this.telemetryByConv = { ...this.telemetryByConv, [convId]: { ...fn(base), updatedAtMs: Date.now() } };
  }
  hydrateConvTelemetry(convId: number, telemetry: Record<string, unknown> | null | undefined): void {
    const inTid = Number(telemetry?.turn_id ?? telemetry?.turnId ?? 0), curTid = Math.max(this.byConv[convId]?.turnId ?? 0, this.getTelemetry(convId)?.turnId ?? 0);
    if (convId > 0 && telemetry && !this.byConv[convId]?.active && !(inTid > 0 && curTid > 0 && inTid < curTid)) this.ingestTurnMetric({ ...telemetry, conv_id: convId }, { immediate: true });
  }
  onModelChanged(convId: number, nextModel: string | null | undefined): void {
    const m = (nextModel ?? '').trim().toLowerCase();
    if (m && this.byConv[convId] && this.byConv[convId]!.contextModel !== m) this.patchConv(convId, { contextModel: m, contextSize: 0, contextRatio: 0 });
    if (m && this.telemetryByConv[convId] && this.telemetryByConv[convId]!.contextModel !== m) this.telemetryByConv = { ...this.telemetryByConv, [convId]: { ...this.telemetryByConv[convId]!, contextModel: m, contextSize: 0, contextRatio: 0 } };
  }
  markCancelling(convId: number): void {
    this.batcher.flushConvNow(convId);
    if (!this.byConv[convId]?.active) return;
    clearTimeout(this.cancellingTimers.get(convId));
    this.patchConv(convId, { phase: 'cancelling', phaseLabel: '正在停止…' });
    this.cancellingTimers.set(convId, setTimeout(() => {
      this.cancellingTimers.delete(convId);
      if (this.byConv[convId]?.active && this.byConv[convId]!.phase === 'cancelling') this.finishConv(convId, { cancelled: true });
    }, 5_000));
  }
  finishConv(convId: number, opts?: FinishConvOptions): void {
    this.batcher.flushConvNow(convId); this.clearConvTimers(convId);
    const sweepSt = resolveSweepStatus(opts), cur = this.byConv[convId];
    if (!cur) return void getStreamMessageSink()?.finalizeAllStreamingRows?.(convId, sweepSt);
    const now = Date.now(), next: TurnStreamState = { ...cur, active: false, optimistic: false, phase: '', phaseLabel: '', elapsedMs: opts?.elapsedMs ?? Math.max(0, now - (cur.startedAtMs || now)), finishedAtMs: now, ...(opts?.cancelled ? { aborted: true, cancelled: true } : {}), ...(opts?.abortReason ? { abortReason: opts.abortReason } : {}), ...(opts?.finalMsgId ? { finalMsgId: opts.finalMsgId } : {}) };
    if (opts?.msgStatus || opts?.cancelled) getStreamMessageSink()?.finalizeStreamingMsg(convId, { msgId: opts?.finalMsgId ?? cur.activeMsgId ?? 0, ...(cur.activeMsgUid ? { msgUid: cur.activeMsgUid } : {}), convSeq: cur.activeConvSeq ?? 0, turnId: opts?.turnId ?? cur.turnId, ...(opts?.turnUid || cur.turnUid ? { turnUid: opts?.turnUid ?? cur.turnUid } : {}), botId: cur.botId, msgStatus: opts?.msgStatus ?? 'aborted', finishedAtMs: now, elapsedMs: next.elapsedMs, isSegment: opts?.isSegment, cancelled: opts?.cancelled, abortReason: opts?.abortReason });
    getStreamMessageSink()?.finalizeAllStreamingRows?.(convId, sweepSt);
    this.telemetryByConv = { ...this.telemetryByConv, [convId]: snapshotHotToColdTelemetry(next, this.telemetryByConv[convId], now) };
    if (!opts?.cancelled) minuteClock.tickNow();
    this.commit({ ...this.byConv, [convId]: next });
    if (!opts?.cancelled) getStreamMessageSink()?.onTurnFinishedWithPendingQueue?.(convId);
  }
  reconcileBotNotBusy(botId: number, prevConvId: number | null, nextState: BotPresenceState, _wasBusy: boolean): void {
    const swept = new Set<number>(), next = reconcileInactiveBotStreamsInMap(this.byConv, botId, prevConvId, nextState, Date.now(), (cid) => { this.clearConvTimers(cid); swept.add(cid); });
    if (next) this.commit(next);
    if (prevConvId && prevConvId > 0 && !(this.byConv[prevConvId]?.active && this.byConv[prevConvId]?.optimistic && nextState === 'IDLE')) swept.add(prevConvId);
    for (const cid of swept) getStreamMessageSink()?.finalizeAllStreamingRows?.(cid, nextState === 'ERROR' ? 'error' : 'done');
  }
  clearConv(convId: number): void {
    this.clearConvTimers(convId);
    this.batcher.clearConv(convId);
    for (const m of [this.seqState, this.rolloverFences, this.deferredHiddenByConv, this.pendingMetrics, this.lastVisibleMetricAt]) m.delete(convId);
    this.resumeSf.resetConv(convId);
    const { [convId]: _, ...rest } = this.byConv;
    this.commit(rest);
  }
  resetForHostSwitch(): void {
    this.cancelMetricRaf();
    for (const t of [...this.optimisticTimers.values(), ...this.cancellingTimers.values()]) clearTimeout(t);
    for (const m of [this.optimisticTimers, this.cancellingTimers, this.busySelfHealAt, this.seqState, this.rolloverFences, this.deferredHiddenByConv, this.pendingMetrics, this.lastVisibleMetricAt, this.activeConvIdByBot]) m.clear();
    this.resumeSf.clearAll();
    this.batcher.dispose();
    this.commit({});
    this.telemetryByConv = {};
  }
  getHot(convId: number): TurnStreamState | null { return this.byConv[convId] ?? null; }
  getTelemetry(convId: number): ConvTelemetryCache | null { return this.pendingMetrics.get(convId) ?? this.telemetryByConv[convId] ?? null; }
  get(convId: number): TurnStreamState | null { return this.byConv[convId] ?? (this.getTelemetry(convId) ? projectColdTelemetryAsStreamState(this.getTelemetry(convId)!) : null); }
  getContextRatio(convId: number): number { return safeContextRatio((this.byConv[convId] ?? this.getTelemetry(convId))?.contextUsed ?? 0, (this.byConv[convId] ?? this.getTelemetry(convId))?.contextSize ?? 0); }
}
export const streamStore = new StreamStore();

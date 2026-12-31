import { createStreamRolloverFence, reduceStreamRolloverEvent, type StreamRolloverFenceState } from '@botflow/core/state/chat';
import { safeContextRatio } from '../lib/format';
import type { ChatMessage, MessageLifecycleStatus } from './chat_types';
import type { PendingStreamEvent } from './stream_batcher';
import type { ContextSource, ConvTelemetryCache, StreamPhase, StreamTimelineBlock, StreamToolStep, TurnStreamState } from './stream_types';

export interface StreamToolStepLike { id: string; name: string; status: 'running' | 'done' | 'error'; summary: string }
export interface ResumeMessagePayload {
  convId: number; msgId: number; msgUid?: string; convSeq: number; turnId: number; turnUid?: string;
  botId: number; active: boolean; content: string; thinking: string; tools: StreamToolStep[]; blocks: StreamTimelineBlock[]; startedAtMs: number;
}
export interface StreamMetricTarget {
  contextUsed: number; contextSize: number; contextRatio: number; contextSource?: ContextSource; contextKnown?: boolean; contextModel?: string;
  ttftMs: number; tps: number; elapsedMs?: number; cacheHitRate: number;
  inputTokens?: number; uncachedInputTokens?: number; outputTokens?: number; cachedInputTokens?: number; costUsd?: number;
}
export interface FinishConvOptions {
  cancelled?: boolean; elapsedMs?: number; finalMsgId?: number; turnId?: number; turnUid?: string;
  abortReason?: string; isSegment?: boolean; msgStatus?: MessageLifecycleStatus;
}
export interface StreamMessageSink {
  beginOptimisticPlaceholder(convId: number, botId: number, now?: number): void;
  removeOptimisticPlaceholder(convId: number): void;
  removeMessage(convId: number, msgId: number): void;
  ensureStreamingMessage(opts: { convId: number; msgId: number; msgUid?: string; convSeq: number; turnId: number; turnUid?: string; botId: number; now?: number }): void;
  applyStreamingDelta(opts: { convId: number; msgId: number; msgUid?: string; convSeq: number; turnId: number; turnUid?: string; botId: number; events: readonly PendingStreamEvent[]; now?: number }): void;
  applyStreamingTool(opts: { convId: number; msgId: number; msgUid?: string; convSeq: number; turnId: number; turnUid?: string; botId: number; tool: StreamToolStepLike; blockSeq?: number; now?: number }): void;
  finalizeStreamingMsg(convId: number, opts: { msgId: number; msgUid?: string; convSeq?: number; turnId: number; turnUid?: string; botId?: number; msgStatus: MessageLifecycleStatus; finishedAtMs?: number; elapsedMs?: number; isSegment?: boolean; cancelled?: boolean; abortReason?: string; errorCode?: string; errorMessage?: string }): void;
  finalizeAllStreamingRows?(convId: number, status: 'done' | 'cancelled' | 'error'): void;
  hydrateStreamingSnapshot(snap: ResumeMessagePayload): void;
  getStreamingMessage(convId: number, activeMsgId?: number, turnId?: number): ChatMessage | null;
  onTurnFinishedWithPendingQueue?(convId: number): void;
}
export interface CrossNodeUidLookup {
  hasConvId: (convId: number) => boolean; resolveConvIdByUid: (convUid: string) => number; getConvUid: (convId: number) => string;
  hasBotId: (botId: number) => boolean; resolveBotIdByUid: (botUid: string) => number; getBotUid: (botId: number) => string;
  getConvPrimaryBotId: (convId: number) => number; isBotBusy: (botId: number) => boolean;
}
export type CoarseActiveBotPhase = 'THINKING' | 'TOOL_CALLING' | 'STREAMING';

const DEFAULT_LOOKUP: CrossNodeUidLookup = {
  hasConvId: () => false, resolveConvIdByUid: () => 0, getConvUid: () => '',
  hasBotId: () => false, resolveBotIdByUid: () => 0, getBotUid: () => '', getConvPrimaryBotId: () => 0, isBotBusy: () => false,
};
const BUSY_STATES = new Set(['STARTING', 'THINKING', 'TOOL_CALLING', 'STREAMING']);
const THINKING_PHASES = new Set(['sending', 'thinking', 'working_silent', 'connecting', 'waking', 'session', 'configuring', 'ready', 'starting']);
const CTX_SOURCES = new Set<ContextSource>(['authoritative', 'estimated', 'compacted', 'none']);
export const CONNECTING_GRACE_MS = 5_000;
let activeSink: StreamMessageSink | null = null;
let uidLookup: CrossNodeUidLookup = DEFAULT_LOOKUP;
export const registerStreamMessageSink = (sink: StreamMessageSink): void => { activeSink = sink; };
export const getStreamMessageSink = (): StreamMessageSink | null => activeSink;
export const setCrossNodeUidLookup = (lookup: Partial<CrossNodeUidLookup> | null): void => { uidLookup = lookup ? { ...DEFAULT_LOOKUP, ...lookup } : DEFAULT_LOOKUP; };
export const getConvPrimaryBotId = (convId: number): number => uidLookup.getConvPrimaryBotId(convId);
export const isPresenceBusyForSelfHeal = (state: string | null | undefined): boolean => Boolean(state && BUSY_STATES.has(state));

export const resolveSweepStatus = (opts?: FinishConvOptions): 'done' | 'cancelled' | 'error' =>
  opts?.cancelled || opts?.msgStatus === 'aborted' || opts?.msgStatus === 'interrupted' ? 'cancelled' : opts?.msgStatus === 'error' ? 'error' : 'done';
export function extractReplacedMsgId(p: Record<string, unknown>): number {
  const rep = Number(p.replaced_msg_id ?? p.replacedMsgId ?? 0);
  const cur = Number(p.terminal_msg_id ?? p.next_msg_id ?? p.msg_id ?? p.msgId ?? 0);
  return rep > 0 && rep !== cur ? rep : 0;
}

export function resolveConvIdByUidFallback(convId: number, convUid: string, byConv?: Record<number, TurnStreamState>): number {
  const clean = convUid.trim();
  if (convId > 0 && (!clean || uidLookup.hasConvId(convId) || Boolean(byConv?.[convId]))) return convId;
  return (clean ? uidLookup.resolveConvIdByUid(clean) : 0) || (convId > 0 ? convId : 0);
}
export function resolveBotIdByUidFallback(botId: number, botUid: string): number {
  const clean = botUid.trim();
  if (botId > 0 && (!clean || uidLookup.hasBotId(botId))) return botId;
  return (clean ? uidLookup.resolveBotIdByUid(clean) : 0) || (botId > 0 ? botId : 0);
}
export function isInConnectingGraceWindow(stream: TurnStreamState | null | undefined, botBusy: boolean, now = Date.now()): boolean {
  if (!stream?.active) return false;
  const start = stream.startedAtMs ?? 0;
  return !(start > 0 && (now < start || now - start >= CONNECTING_GRACE_MS)) && (stream.optimistic === true || botBusy);
}
export function tryAcquireThrottledConvWindow(lastAt: Map<number, number>, convId: number, now: number, cooldownMs: number): boolean {
  if (!convId || convId <= 0 || now - (lastAt.get(convId) ?? 0) < cooldownMs) return false;
  lastAt.set(convId, now);
  return true;
}
export function deriveCoarseBotPhase(stream: { phase?: string; optimistic?: boolean }): CoarseActiveBotPhase {
  const ph = (stream.phase ?? '').trim().toLowerCase();
  return ph === 'tool_calling' ? 'TOOL_CALLING' : (stream.optimistic || THINKING_PHASES.has(ph) ? 'THINKING' : 'STREAMING');
}
export function computeActiveBotStreamIndex(byConv: Record<number, TurnStreamState>) {
  const phaseMap: Record<number, CoarseActiveBotPhase> = {};
  const convIdByBot = new Map<number, number>();
  const nonOpt = new Set<number>();
  for (const st of Object.values(byConv)) {
    if (!st.active || st.botId <= 0 || (nonOpt.has(st.botId) && st.optimistic)) continue;
    if (!st.optimistic) nonOpt.add(st.botId);
    phaseMap[st.botId] = deriveCoarseBotPhase(st);
    convIdByBot.set(st.botId, st.convId);
  }
  return { phaseMap, convIdByBot };
}
export function createFreshTurnStreamState(o: {
  convId: number; turnId: number; turnUid?: string; botId: number; active: boolean; phase: StreamPhase; now: number;
  activeMsgId?: number; activeMsgUid?: string; activeConvSeq?: number; existing?: TurnStreamState; coldTelemetry?: ConvTelemetryCache;
  resetMetrics?: boolean; optimistic?: boolean; baselineMsgId?: number; baselineConvSeq?: number;
}): TurnStreamState {
  const s = o.existing ?? o.coldTelemetry;
  const r = o.resetMetrics !== false;
  return {
    turnId: o.turnId, turnUid: (o.turnUid ?? '').trim(), convId: o.convId, botId: o.botId,
    activeMsgId: o.activeMsgId && o.activeMsgId > 0 ? o.activeMsgId : 0, activeMsgUid: (o.activeMsgUid ?? '').trim(),
    activeConvSeq: o.activeConvSeq && o.activeConvSeq > 0 ? o.activeConvSeq : 0, active: o.active,
    ...(o.optimistic ? { optimistic: true } : {}), authoritativeTerminal: false,
    ...(o.baselineMsgId !== undefined ? { baselineMsgId: o.baselineMsgId } : {}), ...(o.baselineConvSeq !== undefined ? { baselineConvSeq: o.baselineConvSeq } : {}),
    phase: o.phase, phaseLabel: '', startedAtMs: o.active ? o.now : 0, lastHeartbeatMs: o.active ? o.now : 0,
    elapsedMs: 0, aborted: false, cancelled: false, errorCode: '', errorMessage: '', finalMsgId: 0, plan: [],
    contextUsed: s?.contextUsed ?? 0, contextSize: s?.contextSize ?? 0, contextRatio: s?.contextRatio ?? 0,
    contextSource: s?.contextSource, contextKnown: s?.contextKnown, contextModel: s?.contextModel,
    ttftMs: r ? 0 : (s?.ttftMs ?? 0), tps: r ? 0 : (s?.tps ?? 0), cacheHitRate: r ? 0 : (s?.cacheHitRate ?? 0),
    inputTokens: r ? 0 : (s?.inputTokens ?? 0), outputTokens: r ? 0 : (s?.outputTokens ?? 0),
    cachedInputTokens: r ? 0 : (s?.cachedInputTokens ?? 0), costUsd: r ? 0 : (s?.costUsd ?? 0),
  };
}
export function applyInlineTurnMetrics(t: StreamMetricTarget, raw: Record<string, unknown>): void {
  const p = raw.telemetry && typeof raw.telemetry === 'object' ? { ...raw, ...(raw.telemetry as Record<string, unknown>) } : raw;
  const model = p.model ?? p.context_model ?? p.contextModel;
  if (typeof model === 'string' && model.trim()) t.contextModel = model.trim().toLowerCase();
  const src = String(p.context_source ?? p.contextSource ?? '').trim().toLowerCase() as ContextSource;
  const used = p.context_used_tokens ?? p.context_used ?? p.used_tokens ?? p.usedTokens ?? p.used;
  const size = p.context_window_tokens ?? p.context_window ?? p.contextWindow ?? p.size;
  const known = p.context_known ?? p.contextKnown;
  if ((used !== undefined && Number.isFinite(Number(used)) && (Number(used) > 0 || (Number(used) >= 0 && known === true))) || known === true) {
    if (used !== undefined && Number.isFinite(Number(used))) t.contextUsed = Number(used);
    t.contextKnown = true;
    if (CTX_SOURCES.has(src)) t.contextSource = src;
  }
  if (size !== undefined && Number.isFinite(Number(size)) && Number(size) > 0) t.contextSize = Number(size);
  const ratio = p.context_ratio ?? (typeof p.context_pct === 'number' && p.context_pct > 0 ? p.context_pct / 100 : undefined);
  if (used !== undefined || size !== undefined || known === true) t.contextRatio = safeContextRatio(t.contextUsed, t.contextSize);
  else if (typeof ratio === 'number' && Number.isFinite(ratio) && ratio > 0) t.contextRatio = Math.min(1, ratio);
  for (const [k, v] of [['ttftMs', p.ttft_ms ?? p.ttftMs], ['tps', p.output_tps ?? p.tps], ['elapsedMs', p.elapsed_ms ?? p.elapsedMs], ['inputTokens', p.input_tokens ?? p.inputTokens], ['outputTokens', p.output_tokens ?? p.outputTokens], ['cachedInputTokens', p.cached_tokens ?? p.cached_input_tokens ?? p.cache_read_tokens ?? p.cachedInputTokens], ['costUsd', p.cost_usd ?? p.costUsd]] as const) {
    const n = Number(v ?? 0);
    if (Number.isFinite(n) && n > 0) t[k] = n;
  }
  const unc = p.uncached_input_tokens ?? p.uncachedInputTokens;
  if (Number(p.usage_schema_v ?? 1) >= 2 && unc !== undefined && unc !== null && unc !== '' && Number.isFinite(Number(unc)) && Number(unc) >= 0) t.uncachedInputTokens = Number(unc);
  const hr = Number(p.cache_hit_rate ?? p.cacheHitRate ?? 0);
  const cTok = t.cachedInputTokens ?? 0;
  const iTok = t.inputTokens ?? 0;
  if (Number.isFinite(hr) && hr > 0) t.cacheHitRate = hr;
  else if (cTok > 0 && iTok > 0 && t.cacheHitRate <= 0) t.cacheHitRate = cTok > iTok ? cTok / (iTok + cTok) : Math.min(1, cTok / iTok);
}
export const snapshotHotToColdTelemetry = (c: TurnStreamState, p?: ConvTelemetryCache, now = Date.now()): ConvTelemetryCache => ({
  convId: c.convId, turnId: c.turnId || (p?.turnId ?? 0), turnUid: c.turnUid || (p?.turnUid ?? ''), botId: c.botId || (p?.botId ?? 0),
  contextUsed: c.contextKnown || c.contextUsed > 0 ? c.contextUsed : (p?.contextUsed ?? 0), contextSize: c.contextSize > 0 ? c.contextSize : (p?.contextSize ?? 0),
  contextRatio: c.contextKnown || c.contextUsed > 0 ? c.contextRatio : (p?.contextRatio ?? 0), contextSource: c.contextSource ?? p?.contextSource,
  contextKnown: c.contextKnown ?? p?.contextKnown, contextModel: c.contextModel ?? p?.contextModel, ttftMs: c.ttftMs > 0 ? c.ttftMs : (p?.ttftMs ?? 0),
  tps: c.tps > 0 ? c.tps : (p?.tps ?? 0), elapsedMs: c.elapsedMs && c.elapsedMs > 0 ? c.elapsedMs : p?.elapsedMs, cacheHitRate: c.cacheHitRate > 0 ? c.cacheHitRate : (p?.cacheHitRate ?? 0),
  inputTokens: c.inputTokens ?? p?.inputTokens, uncachedInputTokens: c.uncachedInputTokens ?? p?.uncachedInputTokens,
  outputTokens: c.outputTokens ?? p?.outputTokens, cachedInputTokens: c.cachedInputTokens ?? p?.cachedInputTokens, costUsd: c.costUsd ?? p?.costUsd, updatedAtMs: now,
});
export const projectColdTelemetryAsStreamState = (c: ConvTelemetryCache): TurnStreamState => ({ ...c, active: false, phase: '', phaseLabel: '', plan: [], elapsedMs: c.elapsedMs ?? 0, inputTokens: c.inputTokens ?? 0, outputTokens: c.outputTokens ?? 0, cachedInputTokens: c.cachedInputTokens ?? 0, costUsd: c.costUsd ?? 0 });
export function evaluateRolloverFenceInMap(fences: Map<number, StreamRolloverFenceState>, cid: number, p: Record<string, unknown>, activeTurnId: number, isCardSeg: boolean, isSegReset: boolean, isTerm: boolean): boolean {
  const prev = fences.get(cid) ?? createStreamRolloverFence(cid);
  const { nextFence, action } = reduceStreamRolloverEvent(prev, { convId: cid, turnId: Number(p.turn_id ?? p.turnId ?? activeTurnId) || 0, msgId: Number(p.msg_id ?? p.msgId ?? 0) || 0, flushedMsgId: Number(p.flushed_msg_id ?? 0) || undefined, nextActiveMsgId: Number(p.next_msg_id ?? p.new_msg_id ?? 0) || undefined, segmentSeq: p.segment_seq !== undefined ? Number(p.segment_seq) : prev.highWaterSegmentSeq, hasSegmentSeq: p.segment_seq !== undefined, isCardSegment: isCardSeg, isSegmentReset: isSegReset, isTerminal: isTerm });
  fences.set(cid, nextFence);
  return action.type === 'drop_stale_segment';
}

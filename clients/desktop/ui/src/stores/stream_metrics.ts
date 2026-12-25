import { safeContextRatio } from '../lib/format';
import type { ContextSource, ConvTelemetryCache, StreamPhase, TurnStreamState } from './stream_types';

export type { ContextSource };

export interface StreamMetricTarget {
  contextUsed: number;
  contextSize: number;
  contextRatio: number;
  contextSource?: ContextSource;
  contextKnown?: boolean;
  contextModel?: string;
  ttftMs: number;
  tps: number;
  elapsedMs?: number;
  cacheHitRate: number;
  inputTokens?: number;
  uncachedInputTokens?: number;
  outputTokens?: number;
  cachedInputTokens?: number;
  costUsd?: number;
}

export function normalizeContextSource(raw: unknown): ContextSource | undefined {
  const s = String(raw ?? '').trim().toLowerCase();
  if (s === 'authoritative' || s === 'estimated' || s === 'compacted' || s === 'none') {
    return s;
  }
  return undefined;
}

export function applyContextFields(
  target: StreamMetricTarget,
  payload: Record<string, unknown>,
): void {
  const rawUsed = payload.used_tokens ?? payload.usedTokens ?? payload.used;
  const rawSize = payload.context_window ?? payload.contextWindow ?? payload.size;
  const contextKnown = payload.context_known ?? payload.contextKnown;
  const source = normalizeContextSource(payload.context_source ?? payload.contextSource);
  const rawModel = payload.model ?? payload.context_model ?? payload.contextModel;

  if (typeof rawModel === 'string' && rawModel.trim().length > 0) {
    target.contextModel = rawModel.trim().toLowerCase();
  }

  if (rawUsed !== undefined) {
    const used = Number(rawUsed);
    if (Number.isFinite(used) && (used > 0 || (used >= 0 && contextKnown === true))) {
      target.contextUsed = used;
      target.contextKnown = true;
      if (source) target.contextSource = source;
    }
  } else if (contextKnown === true) {
    target.contextKnown = true;
    if (source) target.contextSource = source;
  }

  if (rawSize !== undefined) {
    const size = Number(rawSize);
    if (Number.isFinite(size) && size > 0) {
      target.contextSize = size;
    }
  }

  if (rawUsed !== undefined || rawSize !== undefined || contextKnown === true) {
    target.contextRatio = safeContextRatio(target.contextUsed, target.contextSize);
  }
}

export function applyInlineTurnMetrics(
  target: StreamMetricTarget,
  payload: Record<string, unknown>,
): void {
  applyContextFields(target, payload);

  const ttft = Number(payload.ttft_ms ?? payload.ttftMs ?? 0);
  if (Number.isFinite(ttft) && ttft > 0) target.ttftMs = ttft;
  const tps = Number(payload.output_tps ?? payload.tps ?? 0);
  if (Number.isFinite(tps) && tps > 0) target.tps = tps;
  const elapsed = Number(payload.elapsed_ms ?? payload.elapsedMs ?? 0);
  if (Number.isFinite(elapsed) && elapsed > 0) target.elapsedMs = elapsed;
  const inTok = Number(payload.input_tokens ?? payload.inputTokens ?? 0);
  if (Number.isFinite(inTok) && inTok > 0) target.inputTokens = inTok;
  const usageSchemaV = Number(payload.usage_schema_v ?? payload.usageSchemaV ?? 1);
  const rawUncached = payload.uncached_input_tokens ?? payload.uncachedInputTokens;
  if (
    Number.isFinite(usageSchemaV) &&
    usageSchemaV >= 2 &&
    rawUncached !== undefined &&
    rawUncached !== null &&
    rawUncached !== ''
  ) {
    const uncachedTok = Number(rawUncached);
    if (Number.isFinite(uncachedTok) && uncachedTok >= 0) {
      target.uncachedInputTokens = uncachedTok;
    }
  }
  const outTok = Number(payload.output_tokens ?? payload.outputTokens ?? 0);
  if (Number.isFinite(outTok) && outTok > 0) target.outputTokens = outTok;
  const cachedTok = Number(
    payload.cached_input_tokens ?? payload.cache_read_tokens ?? payload.cachedInputTokens ?? 0,
  );
  if (Number.isFinite(cachedTok) && cachedTok > 0) target.cachedInputTokens = cachedTok;
  const cost = Number(payload.cost_usd ?? payload.costUsd ?? 0);
  if (Number.isFinite(cost) && cost > 0) target.costUsd = cost;

  const hitRate = Number(payload.cache_hit_rate ?? payload.cacheHitRate ?? 0);
  const nextCached = target.cachedInputTokens ?? 0;
  const nextInput = target.inputTokens ?? 0;
  if (Number.isFinite(hitRate) && hitRate > 0) {
    target.cacheHitRate = hitRate;
  } else if (nextCached > 0 && nextInput > 0 && target.cacheHitRate <= 0) {
    target.cacheHitRate =
      nextCached > nextInput
        ? nextCached / (nextInput + nextCached)
        : Math.min(1, nextCached / nextInput);
  }
}

export function applyCompactionToState(
  target: StreamMetricTarget,
  afterTokens: number,
  contextWindow?: number,
): void {
  const safeAfter = Number.isFinite(afterTokens) && afterTokens > 0 ? afterTokens : 0;
  target.contextUsed = safeAfter;
  target.contextKnown = true;
  target.contextSource = 'compacted';
  if (contextWindow !== undefined && Number.isFinite(contextWindow) && contextWindow > 0) {
    target.contextSize = contextWindow;
  }
  target.contextRatio = safeContextRatio(target.contextUsed, target.contextSize);
}

export interface StreamToolStepLike {
  id: string;
  name: string;
  status: 'running' | 'done' | 'error';
  summary: string;
}

export function isTerminalStreamKind(kind: string, payload: Record<string, unknown>): boolean {
  return (
    kind === 'done' ||
    kind === 'turn_done' ||
    kind === 'finished' ||
    kind === 'completed' ||
    kind === 'cancelled' ||
    kind === 'canceled' ||
    kind === 'aborted' ||
    kind === 'error' ||
    payload.done === true
  );
}

export function isStreamHeartbeatPayload(payload: Record<string, unknown>): boolean {
  const kind = String(payload.kind ?? '').trim().toLowerCase();
  const event = String(payload.event ?? '').trim().toLowerCase();
  const type = String(payload.type ?? '').trim().toLowerCase();
  return (
    kind === 'heartbeat' ||
    kind === 'stream_heartbeat' ||
    event === 'stream_heartbeat' ||
    event === 'heartbeat' ||
    type === 'heartbeat' ||
    type === 'stream_heartbeat'
  );
}

export function isSegmentResetStreamKind(kind: string): boolean {
  return (
    kind === 'turn_segment_reset' ||
    kind === 'stream_segment_reset' ||
    kind === 'turn_segment'
  );
}

export function isActiveStartStreamKind(kind: string): boolean {
  return (
    kind === 'phase' ||
    kind === 'text' ||
    kind === 'delta' ||
    kind === 'thinking' ||
    kind === 'tool' ||
    kind === 'tool_step'
  );
}

export function isNonAuthoritativeSameTurnLiveEvent(
  existing: TurnStreamState | undefined,
  turnUid: string,
  kind: string,
): boolean {
  if (!existing || existing.active || existing.authoritativeTerminal) return false;
  const cleanUid = turnUid.trim();
  const existingUid = (existing.turnUid ?? '').trim();
  if (!cleanUid || !existingUid || cleanUid !== existingUid) return false;
  if (!isActiveStartStreamKind(kind)) return false;
  return Boolean(
    (existing.finalMsgId && existing.finalMsgId > 0) ||
      (existing.finishedAtMs && existing.finishedAtMs > 0),
  );
}

export function isSameTurnIdentity(
  aId: number | undefined,
  aUid: string | undefined,
  bId: number | undefined,
  bUid: string | undefined,
): boolean {
  const cleanA = (aUid ?? '').trim();
  const cleanB = (bUid ?? '').trim();
  if (cleanA && cleanB) return cleanA === cleanB;
  return Boolean(aId && aId > 0 && bId && bId > 0 && aId === bId);
}

export function deriveBackgroundStreamPhase(
  kind: string,
  payload: Record<string, unknown>,
): StreamPhase {
  if (kind === 'thinking') return 'thinking';
  if (kind === 'text' || kind === 'delta') return 'streaming';
  if (kind === 'tool' || kind === 'tool_step') return 'tool_calling';
  if (kind === 'phase') {
    const raw = String(payload.phase ?? '').trim().toLowerCase() as StreamPhase;
    return raw || 'connecting';
  }
  return 'streaming';
}

export function isStaleStreamTurn(
  existing: TurnStreamState | undefined,
  turnId: number,
  allowTerminalSameTurn = false,
  turnUid = '',
  opts?: { kind?: string; botBusyOnSameTurn?: boolean },
): boolean {
  if (!existing) return false;
  const kind = opts?.kind ?? '';
  const isLiveEvent = isSegmentResetStreamKind(kind) || isActiveStartStreamKind(kind);
  const botBusy = opts?.botBusyOnSameTurn === true;
  const cleanUid = turnUid.trim();
  const existingUid = (existing.turnUid ?? '').trim();

  if (cleanUid && existingUid && cleanUid === existingUid) {
    if (existing.active) return false;
    // BF-643-N2 + #23308: Never black out live steered chunks when segment reset arrives,
    // bot is busy on same turnUid, or soft non-authoritative finish (finalMsgId=0) lagged behind Follower presence.
    if (
      isSegmentResetStreamKind(kind) ||
      (isLiveEvent && !existing.authoritativeTerminal && (botBusy || !(existing.finalMsgId && existing.finalMsgId > 0)))
    ) {
      return false;
    }
    const settled = Boolean(
      existing.authoritativeTerminal ||
        (existing.finalMsgId && existing.finalMsgId > 0) ||
        (existing.finishedAtMs && existing.finishedAtMs > 0),
    );
    if (settled && !allowTerminalSameTurn) {
      return true;
    }
    return false;
  }

  if (existing.turnId <= 0 || turnId <= 0) return false;
  const settled = Boolean(
    existing.authoritativeTerminal ||
      (existing.finalMsgId && existing.finalMsgId > 0) ||
      (existing.finishedAtMs && existing.finishedAtMs > 0),
  );
  if (turnId < existing.turnId && (existing.active || settled)) {
    return true;
  }
  if (turnId === existing.turnId && !existing.active && settled && !allowTerminalSameTurn) {
    if (isSegmentResetStreamKind(kind) || (isLiveEvent && botBusy && !existing.authoritativeTerminal)) {
      return false;
    }
    return true;
  }
  return false;
}

export function applySegmentResetToState(
  next: TurnStreamState,
  payload: Record<string, unknown>,
  now = Date.now(),
): void {
  const nextMsgId = Number(payload.next_msg_id ?? payload.new_msg_id ?? 0);
  const nextMsgUid = String(payload.next_msg_uid ?? payload.new_msg_uid ?? '').trim();
  // BF-653: Strictly read next_conv_seq / new_conv_seq; NEVER fall back to pre-steer payload.conv_seq!
  const nextConvSeq = Number(payload.next_conv_seq ?? payload.new_conv_seq ?? 0);
  const payloadTurnUid = String(payload.turn_uid ?? payload.turnUid ?? '').trim();
  next.active = true;
  next.optimistic = false;
  next.authoritativeTerminal = false;
  if (payloadTurnUid) next.turnUid = payloadTurnUid;
  next.startedAtMs = now;
  next.finishedAtMs = 0;
  next.elapsedMs = 0;
  next.ttftMs = 0;
  next.activeMsgId = Number.isFinite(nextMsgId) && nextMsgId > 0 ? nextMsgId : 0;
  next.activeMsgUid = nextMsgUid;
  next.activeConvSeq = Number.isFinite(nextConvSeq) && nextConvSeq > 0 ? nextConvSeq : 0;
  next.finalMsgId = 0;
  next.plan = [];
  next.aborted = false;
  next.cancelled = false;
  next.abortReason = undefined;
  next.errorCode = '';
  next.errorMessage = '';
  next.phase = 'thinking';
  next.phaseLabel = '';
  applyInlineTurnMetrics(next, payload);
}

export function extractPayloadBlockSeq(payload: Record<string, unknown>): number | undefined {
  const raw = payload.block_seq ?? payload.blockSeq;
  if (raw === undefined || raw === null) return undefined;
  const n = Number(raw);
  return Number.isFinite(n) && n >= 0 ? n : undefined;
}

export function createFreshTurnStreamState(opts: {
  convId: number;
  turnId: number;
  turnUid?: string;
  botId: number;
  active: boolean;
  phase: StreamPhase;
  now: number;
  activeMsgId?: number;
  activeMsgUid?: string;
  activeConvSeq?: number;
  existing?: TurnStreamState;
  coldTelemetry?: ConvTelemetryCache;
  resetMetrics?: boolean;
  optimistic?: boolean;
  baselineMsgId?: number;
  baselineConvSeq?: number;
}): TurnStreamState {
  const { existing, coldTelemetry, active, now } = opts;
  const ctxSeed = existing ?? coldTelemetry;
  const reset = opts.resetMetrics !== false;
  return {
    turnId: opts.turnId,
    turnUid: (opts.turnUid ?? '').trim(),
    convId: opts.convId,
    botId: opts.botId,
    activeMsgId: opts.activeMsgId && opts.activeMsgId > 0 ? opts.activeMsgId : 0,
    activeMsgUid: (opts.activeMsgUid ?? '').trim(),
    activeConvSeq: opts.activeConvSeq && opts.activeConvSeq > 0 ? opts.activeConvSeq : 0,
    active,
    ...(opts.optimistic ? { optimistic: true } : {}),
    authoritativeTerminal: false,
    ...(opts.baselineMsgId !== undefined ? { baselineMsgId: opts.baselineMsgId } : {}),
    ...(opts.baselineConvSeq !== undefined ? { baselineConvSeq: opts.baselineConvSeq } : {}),
    phase: opts.phase,
    phaseLabel: '',
    startedAtMs: active ? now : 0,
    lastHeartbeatMs: active ? now : 0,
    elapsedMs: 0,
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
    ttftMs: reset ? 0 : (ctxSeed?.ttftMs ?? 0),
    tps: reset ? 0 : (ctxSeed?.tps ?? 0),
    cacheHitRate: reset ? 0 : (ctxSeed?.cacheHitRate ?? 0),
    inputTokens: reset ? 0 : (ctxSeed?.inputTokens ?? 0),
    outputTokens: reset ? 0 : (ctxSeed?.outputTokens ?? 0),
    cachedInputTokens: reset ? 0 : (ctxSeed?.cachedInputTokens ?? 0),
    costUsd: reset ? 0 : (ctxSeed?.costUsd ?? 0),
  };
}

export function resolveOrCreateTurnStreamState(opts: {
  existing?: TurnStreamState;
  coldTelemetry?: ConvTelemetryCache;
  convId: number;
  turnId: number;
  turnUid?: string;
  botId: number;
  msgId?: number;
  msgUid?: string;
  convSeq?: number;
  defaultActive: boolean;
  resetIfInactive: boolean;
  now: number;
}): TurnStreamState {
  const { existing, coldTelemetry, convId, turnId, botId, msgId, convSeq, defaultActive, resetIfInactive, now } = opts;
  const turnUid = (opts.turnUid ?? '').trim();
  const msgUid = (opts.msgUid ?? '').trim();
  const existingUid = (existing?.turnUid ?? '').trim();

  // BF-638 P0-2 + BF-674 S8: Strict active-turn match (turnUid first, turn_id=0 safe).
  const uidMatches = isSameTurnIdentity(existing?.turnId, existingUid, turnId, turnUid);
  const sameActiveTurn =
    Boolean(existing?.active) &&
    (uidMatches ||
      (Boolean(existing!.optimistic) && !existingUid && (Boolean(turnUid) || turnId > 0)) ||
      (!turnUid && !existingUid && turnId === 0 && Boolean(existing!.optimistic)));

  // Non-reset follow-up frames (e.g. terminal/usage/compaction on the exact same turn).
  const sameFollowupTurn = !resetIfInactive && Boolean(existing) && uidMatches;

  if (existing && (sameActiveTurn || sameFollowupTurn)) {
    return {
      ...existing,
      turnId: turnId > 0 ? turnId : existing.turnId,
      turnUid: turnUid || existing.turnUid,
      botId: botId > 0 ? botId : existing.botId,
      activeMsgId: msgId && msgId > 0 ? msgId : existing.activeMsgId,
      activeMsgUid: msgUid || existing.activeMsgUid,
      activeConvSeq: convSeq && convSeq > 0 ? convSeq : existing.activeConvSeq,
      startedAtMs:
        existing.startedAtMs && existing.startedAtMs > 0
          ? existing.startedAtMs
          : defaultActive
            ? now
            : 0,
    };
  }
  return createFreshTurnStreamState({
    convId,
    turnId,
    turnUid,
    botId,
    activeMsgId: msgId,
    activeMsgUid: msgUid,
    activeConvSeq: convSeq,
    active: defaultActive,
    phase: defaultActive ? 'connecting' : '',
    now,
    existing,
    coldTelemetry,
    resetMetrics: resetIfInactive,
  });
}

export function findActiveConvIdsForBotHeartbeat(
  byConv: Readonly<Record<number, TurnStreamState>>,
  botId: number,
  activeConvId: number | null,
  activeTurnId: number | null,
): number[] {
  const matched: number[] = [];
  for (const [rawId, cur] of Object.entries(byConv)) {
    if (!cur.active) continue;
    const cid = Number(rawId);
    const matchesBot = cur.botId === botId || (cur.botId === 0 && activeConvId === cid);
    if (!matchesBot) continue;
    if (activeConvId && activeConvId > 0 && cid !== activeConvId) continue;
    if (activeTurnId && activeTurnId > 0 && cur.turnId > 0 && cur.turnId !== activeTurnId) continue;
    matched.push(cid);
  }
  return matched;
}

export function reconcileInactiveBotStreams(
  byConv: Readonly<Record<number, TurnStreamState>>,
  botId: number,
  prevConvId: number | null,
  nextState: string,
  wasBusy: boolean,
  now: number,
  onClearTimers: (convId: number) => void,
): { nextMap: Record<number, TurnStreamState>; settledConvs: Array<{ convId: number; state: TurnStreamState }> } | null {
  let changed = false;
  const nextMap: Record<number, TurnStreamState> = { ...byConv };
  const settledConvs: Array<{ convId: number; state: TurnStreamState }> = [];
  for (const [rawId, cur] of Object.entries(nextMap)) {
    const convId = Number(rawId);
    if (!cur.active) continue;
    const matchesBot = cur.botId === botId || (cur.botId === 0 && prevConvId === convId);
    if (!matchesBot) continue;
    if (cur.optimistic && nextState === 'IDLE') continue;
    if (
      prevConvId !== null &&
      prevConvId > 0 &&
      prevConvId !== convId &&
      nextState === 'IDLE' &&
      !cur.activeMsgId &&
      !wasBusy
    ) {
      continue;
    }
    onClearTimers(convId);
    const startedAt = cur.startedAtMs && cur.startedAtMs > 0 ? cur.startedAtMs : now;
    const settled: TurnStreamState = {
      ...cur,
      active: false,
      optimistic: false,
      phase: '',
      phaseLabel: '',
      elapsedMs: cur.elapsedMs && cur.elapsedMs > 0 ? cur.elapsedMs : Math.max(0, now - startedAt),
      finishedAtMs: cur.finishedAtMs && cur.finishedAtMs > 0 ? cur.finishedAtMs : now,
      ...(nextState === 'ERROR' && !cur.errorMessage ? { aborted: true } : {}),
    };
    nextMap[convId] = settled;
    settledConvs.push({ convId, state: settled });
    changed = true;
  }
  return changed ? { nextMap, settledConvs } : null;
}

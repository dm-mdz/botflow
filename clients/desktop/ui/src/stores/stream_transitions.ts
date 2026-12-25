import { resolveStreamLocalAnchorStartMs } from '../lib/server-clock';
import {
  deriveFieldsFromBlocks,
  normalizeTimelineBlocks,
} from './stream_blocks';
import {
  applyCompactionToState,
  applyInlineTurnMetrics,
  isSameTurnIdentity,
  normalizeContextSource,
} from './stream_metrics';
import type {
  ConvTelemetryCache,
  StreamPhase,
  StreamTimelineBlock,
  StreamToolStep,
  TurnStreamState,
} from './stream_types';

export interface ResumeMessagePayload {
  convId: number;
  msgId: number;
  msgUid?: string;
  convSeq: number;
  turnId: number;
  turnUid?: string;
  botId: number;
  active: boolean;
  content: string;
  thinking: string;
  tools: StreamToolStep[];
  blocks: StreamTimelineBlock[];
  startedAtMs: number;
}

export function buildOptimisticEscalationState(cur: TurnStreamState | undefined): TurnStreamState | null {
  if (!cur || !cur.active || !cur.optimistic || cur.phase !== 'sending') {
    return null;
  }
  return {
    ...cur,
    phase: 'waking',
    phaseLabel: '正在等待主电脑/引擎响应…',
  };
}

export function buildOptimisticPatchState(
  cur: TurnStreamState,
  patch: { turnId?: number; turnUid?: string; msgId?: number; msgUid?: string; baselineMsgId?: number; baselineConvSeq?: number },
): { next: TurnStreamState; boundTurnId: number } {
  const nextTurnId = patch.turnId && patch.turnId > 0 && cur.turnId === 0 ? patch.turnId : cur.turnId;
  const nextTurnUid = patch.turnUid && !cur.turnUid ? patch.turnUid.trim() : (cur.turnUid ?? '');
  const nextMsgId = patch.msgId && patch.msgId > 0 ? patch.msgId : cur.activeMsgId;
  const nextMsgUid = patch.msgUid ? patch.msgUid.trim() : cur.activeMsgUid;
  const nextBaseId = Math.max(cur.baselineMsgId ?? 0, patch.baselineMsgId ?? 0);
  const nextBaseSeq = Math.max(cur.baselineConvSeq ?? 0, patch.baselineConvSeq ?? 0);
  return {
    boundTurnId: nextTurnId,
    next: {
      ...cur,
      turnId: nextTurnId,
      turnUid: nextTurnUid,
      activeMsgId: nextMsgId,
      activeMsgUid: nextMsgUid,
      baselineMsgId: nextBaseId,
      baselineConvSeq: nextBaseSeq,
    },
  };
}

export function buildClearedOptimisticState(cur: TurnStreamState): TurnStreamState {
  return {
    ...cur,
    active: false,
    optimistic: false,
    phase: '',
    phaseLabel: '',
    elapsedMs: 0,
  };
}

export function buildHeartbeatTimeoutState(cur: TurnStreamState, now: number): TurnStreamState {
  const startedAt = cur.startedAtMs && cur.startedAtMs > 0 ? cur.startedAtMs : now;
  return {
    ...cur,
    active: false,
    optimistic: false,
    phase: '',
    phaseLabel: '',
    elapsedMs: Math.max(0, now - startedAt),
    aborted: true,
    errorCode: 'HEARTBEAT_TIMEOUT',
    errorMessage: '响应超时（120 秒未收到引擎心跳），已自动停止等待',
  };
}

export function extractBatchableStreamChunk(
  payload: Record<string, unknown>,
): { kind: 'text' | 'thinking'; chunk: string; turnId: number; turnUid: string } | null {
  const kind = String(payload.kind ?? 'text');
  if (kind !== 'text' && kind !== 'delta' && kind !== 'thinking') return null;
  const chunk =
    typeof payload.delta === 'string'
      ? payload.delta
      : typeof payload.text === 'string'
        ? payload.text
        : '';
  if (!chunk) return null;
  return {
    kind: kind === 'thinking' ? 'thinking' : 'text',
    chunk,
    turnId: Number(payload.turn_id ?? payload.turnId ?? 0),
    turnUid: String(payload.turn_uid ?? payload.turnUid ?? '').trim(),
  };
}

function hydrateResumeItem(
  raw: Record<string, unknown>,
  existing?: TurnStreamState | null,
  coldTelemetry?: ConvTelemetryCache | null,
): { state: TurnStreamState; msg: ResumeMessagePayload } | null {
  const convId = Number(raw.conv_id ?? raw.convId ?? 0);
  if (!Number.isFinite(convId) || convId <= 0) return null;
  const turnId = Number(raw.turn_id ?? raw.turnId ?? 0);
  const turnUid = String(raw.turn_uid ?? raw.turnUid ?? '').trim();
  const botId = Number(raw.bot_id ?? raw.botId ?? existing?.botId ?? 0);
  const msgId = Number(raw.msg_id ?? raw.msgId ?? existing?.activeMsgId ?? 0);
  const msgUid = String(raw.msg_uid ?? raw.msgUid ?? existing?.activeMsgUid ?? '').trim();
  const convSeq = Number(raw.conv_seq ?? raw.convSeq ?? existing?.activeConvSeq ?? 0);

  if (existing && existing.turnId > 0 && turnId > 0 && turnId < existing.turnId) {
    return null;
  }

  const existingUid = (existing?.turnUid ?? '').trim();
  const sameTurn = Boolean(existing) && isSameTurnIdentity(existing!.turnId, existingUid, turnId, turnUid);
  const snapBlocks = normalizeTimelineBlocks(raw.blocks ?? raw.blocks_json);
  const derived = deriveFieldsFromBlocks(snapBlocks);

  const rawText =
    typeof raw.reply_text === 'string'
      ? raw.reply_text
      : typeof raw.text === 'string'
        ? raw.text
        : '';
  const rawThinking = typeof raw.thinking === 'string' ? raw.thinking : '';

  const content = rawText.length >= derived.text.length ? rawText : derived.text;
  const thinking = rawThinking.length >= derived.thinking.length ? rawThinking : derived.thinking;
  const tools = derived.tools;

  const now = Date.now();
  const rawElapsed = Number(raw.elapsed_ms ?? raw.elapsedMs ?? 0);
  // BF-673 P0-1: Per-stream co-origin conversion to client local anchor (never mutates global host offset).
  const anchor = resolveStreamLocalAnchorStartMs({
    turnStartedMs: raw.turn_started_ms ?? raw.turnStartedMs ?? raw.started_at_ms ?? raw.startedAtMs,
    itemServerNowMs: raw.server_now_ms ?? raw.serverNowMs,
    elapsedMs: rawElapsed,
    existingAnchorMs: existing?.startedAtMs,
    existingAuthoritative: existing?.hasAuthoritativeStart,
    sameTurn,
    localNowMs: now,
  });
  const startedAtMs = anchor.startedAtMs;
  const rawPhase = String(raw.phase ?? '').trim().toLowerCase() as StreamPhase;
  const phase: StreamPhase =
    rawPhase || (content ? 'streaming' : thinking ? 'thinking' : 'connecting');

  const resolvedTurnId = turnId > 0 ? turnId : (sameTurn ? (existing?.turnId ?? 0) : 0);
  const resolvedTurnUid = turnUid || (sameTurn ? existingUid : '');
  const resolvedBotId = botId > 0 ? botId : (existing?.botId ?? coldTelemetry?.botId ?? 0);
  const resolvedMsgId = Number.isFinite(msgId) && msgId > 0 ? msgId : 0;
  const resolvedConvSeq = Number.isFinite(convSeq) && convSeq > 0 ? convSeq : 0;
  const active = raw.active !== false;
  const ctxSeed = existing ?? coldTelemetry ?? undefined;

  const state: TurnStreamState = {
    turnId: resolvedTurnId,
    turnUid: resolvedTurnUid,
    convId,
    botId: resolvedBotId,
    activeMsgId: resolvedMsgId,
    activeMsgUid: msgUid,
    activeConvSeq: resolvedConvSeq,
    active,
    optimistic: false,
    authoritativeTerminal: false,
    phase,
    phaseLabel: typeof raw.phase_label === 'string' ? raw.phase_label : '',
    startedAtMs,
    hasAuthoritativeStart: anchor.hasAuthoritativeStart,
    lastHeartbeatMs: now,
    elapsedMs:
      Number.isFinite(rawElapsed) && rawElapsed > 0
        ? rawElapsed
        : Math.max(0, now - startedAtMs),
    aborted: false,
    cancelled: false,
    errorCode: '',
    errorMessage: '',
    finalMsgId: 0,
    plan: sameTurn && existing ? existing.plan : [],
    contextUsed: ctxSeed?.contextUsed ?? 0,
    contextSize: ctxSeed?.contextSize ?? 0,
    contextRatio: ctxSeed?.contextRatio ?? 0,
    contextSource: ctxSeed?.contextSource,
    contextKnown: ctxSeed?.contextKnown,
    contextModel: ctxSeed?.contextModel,
    ttftMs: sameTurn ? (existing?.ttftMs ?? 0) : 0,
    tps: sameTurn ? (existing?.tps ?? 0) : 0,
    cacheHitRate: sameTurn ? (existing?.cacheHitRate ?? 0) : 0,
    inputTokens: sameTurn ? (existing?.inputTokens ?? 0) : 0,
    outputTokens: sameTurn ? (existing?.outputTokens ?? 0) : 0,
    cachedInputTokens: sameTurn ? (existing?.cachedInputTokens ?? 0) : 0,
    costUsd: sameTurn ? (existing?.costUsd ?? 0) : 0,
  };

  return {
    state,
    msg: {
      convId,
      msgId: resolvedMsgId,
      ...(msgUid ? { msgUid } : {}),
      convSeq: resolvedConvSeq,
      turnId: resolvedTurnId,
      ...(resolvedTurnUid ? { turnUid: resolvedTurnUid } : {}),
      botId: resolvedBotId,
      active,
      content,
      thinking,
      tools,
      blocks: snapBlocks,
      startedAtMs,
    },
  };
}

export function mergeResumeSnapshotItems(
  prevMap: Record<number, TurnStreamState>,
  rawStreams: readonly Record<string, unknown>[],
  onBeforeHydrateConv: (convId: number) => void,
  telemetryMap?: Readonly<Record<number, ConvTelemetryCache>>,
): {
  nextMap: Record<number, TurnStreamState>;
  updated: number;
  activeConvIds: number[];
  messages: ResumeMessagePayload[];
} {
  const nextMap = { ...prevMap };
  const activeConvIds: number[] = [];
  const messages: ResumeMessagePayload[] = [];
  let updated = 0;

  for (const item of rawStreams) {
    if (!item || typeof item !== 'object') continue;
    const cid = Number(item.conv_id ?? item.convId ?? 0);
    if (!cid) continue;
    onBeforeHydrateConv(cid);
    const prev = nextMap[cid];
    const hydrated = hydrateResumeItem(item, prev, telemetryMap?.[cid]);
    if (!hydrated) continue;
    nextMap[cid] = hydrated.state;
    messages.push(hydrated.msg);
    if (hydrated.state.active) activeConvIds.push(cid);
    updated += 1;
  }

  return { nextMap, updated, activeConvIds, messages };
}

export function createColdTelemetryCache(
  convId: number,
  seed?: Partial<ConvTelemetryCache>,
  now = Date.now(),
): ConvTelemetryCache {
  return {
    convId,
    turnId: seed?.turnId ?? 0,
    turnUid: seed?.turnUid ?? '',
    botId: seed?.botId ?? 0,
    contextUsed: seed?.contextUsed ?? 0,
    contextSize: seed?.contextSize ?? 0,
    contextRatio: seed?.contextRatio ?? 0,
    ...(seed?.contextSource ? { contextSource: seed.contextSource } : {}),
    ...(seed?.contextKnown !== undefined ? { contextKnown: seed.contextKnown } : {}),
    ...(seed?.contextModel ? { contextModel: seed.contextModel } : {}),
    ttftMs: seed?.ttftMs ?? 0,
    tps: seed?.tps ?? 0,
    ...(seed?.elapsedMs !== undefined ? { elapsedMs: seed.elapsedMs } : {}),
    cacheHitRate: seed?.cacheHitRate ?? 0,
    ...(seed?.inputTokens !== undefined ? { inputTokens: seed.inputTokens } : {}),
    ...(seed?.uncachedInputTokens !== undefined ? { uncachedInputTokens: seed.uncachedInputTokens } : {}),
    ...(seed?.outputTokens !== undefined ? { outputTokens: seed.outputTokens } : {}),
    ...(seed?.cachedInputTokens !== undefined ? { cachedInputTokens: seed.cachedInputTokens } : {}),
    ...(seed?.costUsd !== undefined ? { costUsd: seed.costUsd } : {}),
    updatedAtMs: now,
  };
}

export function buildColdTelemetryState(
  convId: number,
  existing: ConvTelemetryCache | undefined,
  activeTurn: TurnStreamState | undefined,
  telemetry: Record<string, unknown>,
  now = Date.now(),
): ConvTelemetryCache | null {
  if (activeTurn?.active) return null;
  const turnId = Number(telemetry.turn_id ?? telemetry.turnId ?? 0);
  const safeTurnId = Number.isFinite(turnId) && turnId > 0 ? turnId : 0;
  const turnUid = String(telemetry.turn_uid ?? telemetry.turnUid ?? '').trim();
  const botId = Number(telemetry.bot_id ?? telemetry.botId ?? 0);
  const safeBotId = Number.isFinite(botId) && botId > 0 ? botId : 0;
  const source = normalizeContextSource(telemetry.context_source ?? telemetry.contextSource);
  const isCompacted = source === 'compacted';

  const latestTurnId = Math.max(existing?.turnId ?? 0, activeTurn?.turnId ?? 0);
  if (latestTurnId > 0 && safeTurnId > 0 && safeTurnId < latestTurnId && !isCompacted) {
    return null;
  }
  if (
    existing?.contextSource === 'compacted' &&
    !isCompacted &&
    safeTurnId <= existing.turnId
  ) {
    return null;
  }

  const next = createColdTelemetryCache(convId, existing, now);
  if (safeTurnId > 0) next.turnId = safeTurnId;
  if (turnUid) next.turnUid = turnUid;
  if (safeBotId > 0) next.botId = safeBotId;
  const normalizedPayload = isCompacted
    ? { ...telemetry, context_known: true, context_source: 'compacted' }
    : telemetry;
  applyInlineTurnMetrics(next, normalizedPayload);
  if (
    !next.contextKnown &&
    (telemetry.context_known === false || telemetry.contextKnown === false)
  ) {
    next.contextKnown = false;
    if (source) next.contextSource = source;
  }
  return next;
}

export function snapshotHotToColdTelemetry(
  cur: TurnStreamState,
  existing: ConvTelemetryCache | undefined,
  now = Date.now(),
): ConvTelemetryCache {
  return createColdTelemetryCache(
    cur.convId,
    {
      ...existing,
      turnId: cur.turnId > 0 ? cur.turnId : (existing?.turnId ?? 0),
      turnUid: cur.turnUid || (existing?.turnUid ?? ''),
      botId: cur.botId > 0 ? cur.botId : (existing?.botId ?? 0),
      contextUsed: cur.contextKnown || cur.contextUsed > 0 ? cur.contextUsed : (existing?.contextUsed ?? 0),
      contextSize: cur.contextSize > 0 ? cur.contextSize : (existing?.contextSize ?? 0),
      contextRatio: cur.contextKnown || cur.contextUsed > 0 ? cur.contextRatio : (existing?.contextRatio ?? 0),
      contextSource: cur.contextSource ?? existing?.contextSource,
      contextKnown: cur.contextKnown ?? existing?.contextKnown,
      contextModel: cur.contextModel ?? existing?.contextModel,
      ttftMs: cur.ttftMs > 0 ? cur.ttftMs : (existing?.ttftMs ?? 0),
      tps: cur.tps > 0 ? cur.tps : (existing?.tps ?? 0),
      elapsedMs: cur.elapsedMs && cur.elapsedMs > 0 ? cur.elapsedMs : existing?.elapsedMs,
      cacheHitRate: cur.cacheHitRate > 0 ? cur.cacheHitRate : (existing?.cacheHitRate ?? 0),
      inputTokens: cur.inputTokens ?? existing?.inputTokens,
      uncachedInputTokens: cur.uncachedInputTokens ?? existing?.uncachedInputTokens,
      outputTokens: cur.outputTokens ?? existing?.outputTokens,
      cachedInputTokens: cur.cachedInputTokens ?? existing?.cachedInputTokens,
      costUsd: cur.costUsd ?? existing?.costUsd,
    },
    now,
  );
}

export function projectColdTelemetryAsStreamState(cache: ConvTelemetryCache): TurnStreamState {
  return {
    turnId: cache.turnId,
    turnUid: cache.turnUid,
    convId: cache.convId,
    botId: cache.botId,
    active: false,
    phase: '',
    phaseLabel: '',
    plan: [],
    contextUsed: cache.contextUsed,
    contextSize: cache.contextSize,
    contextRatio: cache.contextRatio,
    contextSource: cache.contextSource,
    contextKnown: cache.contextKnown,
    contextModel: cache.contextModel,
    ttftMs: cache.ttftMs,
    tps: cache.tps,
    elapsedMs: cache.elapsedMs ?? 0,
    cacheHitRate: cache.cacheHitRate,
    inputTokens: cache.inputTokens ?? 0,
    uncachedInputTokens: cache.uncachedInputTokens,
    outputTokens: cache.outputTokens ?? 0,
    cachedInputTokens: cache.cachedInputTokens ?? 0,
    costUsd: cache.costUsd ?? 0,
  };
}

export function buildModelChangedState<T extends { contextModel?: string; contextSize: number; contextRatio: number }>(
  cur: T | undefined,
  nextModel: string | null | undefined,
): T | null {
  const normalized = (nextModel ?? '').trim().toLowerCase();
  if (!normalized || !cur) return null;
  const prev = (cur.contextModel ?? '').trim().toLowerCase();
  if (prev === normalized) return null;
  return {
    ...cur,
    contextModel: normalized,
    contextSize: 0,
    contextRatio: 0,
  };
}

export function buildFinishedConvState(
  cur: TurnStreamState,
  opts:
    | { cancelled?: boolean; elapsedMs?: number; finalMsgId?: number; turnId?: number; turnUid?: string; abortReason?: string }
    | undefined,
  now: number,
): TurnStreamState {
  const startedAt = cur.startedAtMs && cur.startedAtMs > 0 ? cur.startedAtMs : now;
  const finalElapsed =
    opts?.elapsedMs !== undefined && opts.elapsedMs > 0
      ? opts.elapsedMs
      : cur.elapsedMs && cur.elapsedMs > 0
        ? cur.elapsedMs
        : Math.max(0, now - startedAt);
  return {
    ...cur,
    turnUid: opts?.turnUid ? opts.turnUid.trim() : cur.turnUid,
    active: false,
    optimistic: false,
    phase: '',
    phaseLabel: '',
    elapsedMs: finalElapsed,
    finishedAtMs: cur.finishedAtMs && cur.finishedAtMs > 0 ? cur.finishedAtMs : now,
    ...(opts?.cancelled ? { aborted: true, cancelled: true } : {}),
    ...(opts?.abortReason ? { abortReason: opts.abortReason } : {}),
    ...(opts?.finalMsgId ? { finalMsgId: opts.finalMsgId } : {}),
    backgroundDeferred: false,
    lightweightOnly: false,
  };
}

export function buildBoundActiveMsgState(
  cur: TurnStreamState | undefined,
  msgId: number,
  turnId: number,
  convSeq: number,
  msgUid: string,
  turnUid: string,
): TurnStreamState | null {
  if (!cur || msgId <= 0) return null;
  const cleanMsgUid = msgUid.trim();
  const cleanTurnUid = turnUid.trim();
  if (
    cur.activeMsgId === msgId &&
    (!turnId || cur.turnId === turnId) &&
    (!cleanMsgUid || cur.activeMsgUid === cleanMsgUid) &&
    (!cleanTurnUid || cur.turnUid === cleanTurnUid)
  ) {
    return null;
  }
  return {
    ...cur,
    activeMsgId: msgId,
    ...(cleanMsgUid ? { activeMsgUid: cleanMsgUid } : {}),
    ...(turnId > 0 ? { turnId } : {}),
    ...(cleanTurnUid ? { turnUid: cleanTurnUid } : {}),
    ...(convSeq > 0 ? { activeConvSeq: convSeq } : {}),
  };
}

export function buildTurnMetricUpdates(
  convId: number,
  payload: Record<string, unknown>,
  curCold: ConvTelemetryCache | undefined,
  curHot: TurnStreamState | undefined,
  now: number,
): { nextCold: ConvTelemetryCache; nextHot: TurnStreamState | null } {
  const turnId = Number(payload.turn_id ?? payload.turnId ?? 0);
  const turnUid = String(payload.turn_uid ?? payload.turnUid ?? '').trim();
  const botId = Number(payload.bot_id ?? payload.botId ?? 0);
  const nextCold = createColdTelemetryCache(convId, curCold, now);
  if (Number.isFinite(turnId) && turnId > 0) nextCold.turnId = turnId;
  if (turnUid) nextCold.turnUid = turnUid;
  if (Number.isFinite(botId) && botId > 0) nextCold.botId = botId;
  applyInlineTurnMetrics(nextCold, payload);

  let nextHot: TurnStreamState | null = null;
  if (curHot?.active && (!turnUid || !curHot.turnUid || curHot.turnUid === turnUid)) {
    nextHot = { ...curHot };
    applyInlineTurnMetrics(nextHot, payload);
  }
  return { nextCold, nextHot };
}

export function buildUnboundDeletedMsgState(
  cur: TurnStreamState | undefined,
  msgId: number,
): TurnStreamState | null {
  if (!cur || msgId <= 0 || cur.activeMsgId !== msgId) return null;
  return {
    ...cur,
    activeMsgId: 0,
    activeMsgUid: '',
    activeConvSeq: 0,
  };
}

export function buildEnsuredMsgStreamState(
  cur: TurnStreamState,
  msgId: number,
  convSeq: number,
  msgUid: string,
  turnUid: string,
): TurnStreamState {
  const cleanMsgUid = msgUid.trim();
  const cleanTurnUid = turnUid.trim();
  return {
    ...cur,
    active: true,
    optimistic: false,
    activeMsgId: msgId,
    ...(cleanMsgUid ? { activeMsgUid: cleanMsgUid } : {}),
    ...(cleanTurnUid ? { turnUid: cleanTurnUid } : {}),
    ...(convSeq > 0 ? { activeConvSeq: convSeq } : {}),
  };
}

export function buildCompactedStreamStates(
  convId: number,
  curCold: ConvTelemetryCache | undefined,
  curHot: TurnStreamState | undefined,
  afterTokens: number,
  now: number,
): { nextCold: ConvTelemetryCache; nextHot: TurnStreamState | null } {
  const nextCold = createColdTelemetryCache(convId, curCold, now);
  applyCompactionToState(nextCold, afterTokens);
  let nextHot: TurnStreamState | null = null;
  if (curHot) {
    nextHot = { ...curHot };
    applyCompactionToState(nextHot, afterTokens);
  }
  return { nextCold, nextHot };
}

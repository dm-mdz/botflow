import { resolveStreamLocalAnchorStartMs } from '../lib/server-clock';
import type { MessageLifecycleStatus } from './chat_types';
import type { PendingConvDelta, PendingStreamEvent } from './stream_batcher';
import {
  applyCompactionToState,
  applyInlineTurnMetrics,
  applySegmentResetToState,
  extractPayloadBlockSeq,
  isActiveStartStreamKind,
  isSegmentResetStreamKind,
  isTerminalStreamKind,
  type StreamToolStepLike,
} from './stream_metrics';
import type { StreamPhase, TurnStreamState } from './stream_types';

export type ImmediateChatSyncAction =
  | {
      type: 'ensure_streaming';
      msgId: number;
      msgUid?: string;
      convSeq: number;
      turnId: number;
      turnUid?: string;
      botId: number;
    }
  | {
      type: 'delta';
      msgId: number;
      msgUid?: string;
      convSeq: number;
      turnId: number;
      turnUid?: string;
      botId: number;
      events: PendingStreamEvent[];
    }
  | {
      type: 'tool';
      msgId: number;
      msgUid?: string;
      convSeq: number;
      turnId: number;
      turnUid?: string;
      botId: number;
      tool: StreamToolStepLike;
      blockSeq?: number;
    }
  | {
      type: 'segment_finalize';
      prevMsgId: number;
      turnId: number;
      turnUid?: string;
      botId: number;
      nextMsgId: number;
      nextMsgUid?: string;
      nextConvSeq: number;
      flushedKind?: string;
    }
  | {
      type: 'terminal';
      msgId: number;
      msgUid?: string;
      convSeq: number;
      turnId: number;
      turnUid?: string;
      botId: number;
      msgStatus: MessageLifecycleStatus;
      finishedAtMs: number;
      elapsedMs: number;
      cancelled?: boolean;
      abortReason?: string;
      errorCode?: string;
      errorMessage?: string;
    };

function normalizeStreamToolPayload(
  payload: Record<string, unknown>,
  fallbackIndex: number,
): StreamToolStepLike | null {
  const raw =
    payload.tool && typeof payload.tool === 'object'
      ? (payload.tool as Record<string, unknown>)
      : payload;
  const id = String(raw.id ?? raw.tool_id ?? raw.call_id ?? '').trim() || `tool_${fallbackIndex}`;
  const name = String(raw.name ?? raw.title ?? '').trim();
  const summary = String(raw.summary ?? raw.detail ?? raw.title ?? '').trim();
  if (!name && !summary) return null;
  const rawSt = String(raw.status ?? 'running').trim().toLowerCase();
  const status: StreamToolStepLike['status'] =
    rawSt === 'error' || rawSt === 'failed'
      ? 'error'
      : rawSt === 'done' || rawSt === 'completed'
        ? 'done'
        : 'running';
  return { id, name: name || summary, status, summary };
}

export function applyBatchedEventsToState(
  cur: TurnStreamState,
  batch: PendingConvDelta,
): TurnStreamState {
  const next: TurnStreamState = { ...cur, lastHeartbeatMs: batch.lastNowMs };
  const rawTurnStart =
    batch.lastPayload.turn_started_ms ??
    batch.lastPayload.turnStartedMs ??
    batch.lastPayload.started_at_ms ??
    batch.lastPayload.startedAtMs;
  const rawSrvNow = batch.lastPayload.server_now_ms ?? batch.lastPayload.serverNowMs;
  if (rawTurnStart !== undefined || rawSrvNow !== undefined || !next.startedAtMs || next.startedAtMs <= 0) {
    const anchor = resolveStreamLocalAnchorStartMs({
      turnStartedMs: rawTurnStart,
      itemServerNowMs: rawSrvNow,
      elapsedMs: batch.lastPayload.elapsed_ms ?? batch.lastPayload.elapsedMs,
      existingAnchorMs: next.startedAtMs,
      existingAuthoritative: next.hasAuthoritativeStart,
      sameTurn: !cur.optimistic,
      localNowMs: batch.lastNowMs,
    });
    next.startedAtMs = anchor.startedAtMs;
    next.hasAuthoritativeStart = anchor.hasAuthoritativeStart;
  }
  if (batch.turnUid) next.turnUid = batch.turnUid;
  if (batch.msgId > 0) next.activeMsgId = batch.msgId;
  if (batch.msgUid) next.activeMsgUid = batch.msgUid;
  if (batch.convSeq > 0) next.activeConvSeq = batch.convSeq;
  next.active = true;
  next.optimistic = false;
  next.authoritativeTerminal = false;

  for (const ev of batch.events) {
    if (ev.kind === 'text') {
      next.phase = 'streaming';
      next.phaseLabel = '';
      if (ev.chunk && next.ttftMs <= 0 && next.startedAtMs && next.startedAtMs > 0) {
        next.ttftMs = Math.max(1, ev.tsMs - next.startedAtMs);
      }
    } else if (next.phase !== 'streaming') {
      next.phase = 'thinking';
      next.phaseLabel = '';
    }
  }
  applyInlineTurnMetrics(next, batch.lastPayload);
  return next;
}

export function applyImmediatePayloadToState(
  cur: TurnStreamState,
  payload: Record<string, unknown>,
  now: number,
  toolFallbackIdx = 1,
): { next: TurnStreamState; clearOptimistic: boolean; chatAction: ImmediateChatSyncAction | null } {
  const kind = String(payload.kind ?? 'text');
  const blockSeq = extractPayloadBlockSeq(payload);
  const activeEvent = isActiveStartStreamKind(kind);
  const next: TurnStreamState = { ...cur, lastHeartbeatMs: now };
  const msgId = Number(payload.msg_id ?? payload.msgId ?? 0);
  const msgUid = String(payload.msg_uid ?? payload.msgUid ?? '').trim();
  const turnUid = String(payload.turn_uid ?? payload.turnUid ?? '').trim();
  const convSeq = Number(payload.conv_seq ?? payload.convSeq ?? 0);
  const resolvedMsgId = Number.isFinite(msgId) && msgId > 0 ? msgId : (next.activeMsgId ?? 0);
  const resolvedMsgUid = msgUid || (next.activeMsgUid ?? '');
  const resolvedTurnUid = turnUid || (next.turnUid ?? '');
  const resolvedConvSeq = Number.isFinite(convSeq) && convSeq > 0 ? convSeq : (next.activeConvSeq ?? 0);
  if (resolvedMsgId > 0) next.activeMsgId = resolvedMsgId;
  if (resolvedMsgUid) next.activeMsgUid = resolvedMsgUid;
  if (resolvedTurnUid) next.turnUid = resolvedTurnUid;
  if (resolvedConvSeq > 0) next.activeConvSeq = resolvedConvSeq;

  let clearOptimistic = false;
  let chatAction: ImmediateChatSyncAction | null = null;

  const rawTurnStart =
    payload.turn_started_ms ?? payload.turnStartedMs ?? payload.started_at_ms ?? payload.startedAtMs;
  const rawSrvNow = payload.server_now_ms ?? payload.serverNowMs;
  if (
    activeEvent &&
    (rawTurnStart !== undefined || rawSrvNow !== undefined || !next.startedAtMs || next.startedAtMs <= 0)
  ) {
    const anchor = resolveStreamLocalAnchorStartMs({
      turnStartedMs: rawTurnStart,
      itemServerNowMs: rawSrvNow,
      elapsedMs: payload.elapsed_ms ?? payload.elapsedMs,
      existingAnchorMs: next.startedAtMs,
      existingAuthoritative: next.hasAuthoritativeStart,
      sameTurn: !cur.optimistic,
      localNowMs: now,
    });
    next.startedAtMs = anchor.startedAtMs;
    next.hasAuthoritativeStart = anchor.hasAuthoritativeStart;
  }

  if (kind === 'phase') {
    const rawPhase = String(payload.phase ?? '').trim().toLowerCase() as StreamPhase;
    clearOptimistic = true;
    next.active = true;
    next.optimistic = false;
    if (rawPhase) next.phase = rawPhase;
    const rawLabel = payload.phase_label ?? payload.label ?? payload.message;
    next.phaseLabel = typeof rawLabel === 'string' ? rawLabel : '';
    chatAction = {
      type: 'ensure_streaming',
      msgId: resolvedMsgId,
      ...(resolvedMsgUid ? { msgUid: resolvedMsgUid } : {}),
      convSeq: resolvedConvSeq,
      turnId: next.turnId,
      ...(resolvedTurnUid ? { turnUid: resolvedTurnUid } : {}),
      botId: next.botId,
    };
  } else if (kind === 'text' || kind === 'delta') {
    const chunk =
      typeof payload.delta === 'string'
        ? payload.delta
        : typeof payload.text === 'string'
          ? payload.text
          : '';
    clearOptimistic = true;
    next.active = true;
    next.optimistic = false;
    next.authoritativeTerminal = false;
    next.phase = 'streaming';
    next.phaseLabel = '';
    if (chunk) {
      if (next.ttftMs <= 0 && next.startedAtMs && next.startedAtMs > 0) {
        next.ttftMs = Math.max(1, now - next.startedAtMs);
      }
      chatAction = {
        type: 'delta',
        msgId: resolvedMsgId,
        ...(resolvedMsgUid ? { msgUid: resolvedMsgUid } : {}),
        convSeq: resolvedConvSeq,
        turnId: next.turnId,
        ...(resolvedTurnUid ? { turnUid: resolvedTurnUid } : {}),
        botId: next.botId,
        events: [{ kind: 'text', chunk, ...(blockSeq !== undefined ? { blockSeq } : {}), tsMs: now }],
      };
    }
    applyInlineTurnMetrics(next, payload);
  } else if (kind === 'thinking') {
    const chunk =
      typeof payload.delta === 'string'
        ? payload.delta
        : typeof payload.text === 'string'
          ? payload.text
          : '';
    clearOptimistic = true;
    next.active = true;
    next.optimistic = false;
    next.authoritativeTerminal = false;
    if (next.phase !== 'streaming') {
      next.phase = 'thinking';
      next.phaseLabel = '';
    }
    if (chunk) {
      chatAction = {
        type: 'delta',
        msgId: resolvedMsgId,
        ...(resolvedMsgUid ? { msgUid: resolvedMsgUid } : {}),
        convSeq: resolvedConvSeq,
        turnId: next.turnId,
        ...(resolvedTurnUid ? { turnUid: resolvedTurnUid } : {}),
        botId: next.botId,
        events: [{ kind: 'thinking', chunk, ...(blockSeq !== undefined ? { blockSeq } : {}), tsMs: now }],
      };
    } else {
      chatAction = {
        type: 'ensure_streaming',
        msgId: resolvedMsgId,
        ...(resolvedMsgUid ? { msgUid: resolvedMsgUid } : {}),
        convSeq: resolvedConvSeq,
        turnId: next.turnId,
        ...(resolvedTurnUid ? { turnUid: resolvedTurnUid } : {}),
        botId: next.botId,
      };
    }
  } else if (kind === 'tool' || kind === 'tool_step') {
    clearOptimistic = true;
    next.active = true;
    next.optimistic = false;
    next.authoritativeTerminal = false;
    next.phaseLabel = '';
    const step = normalizeStreamToolPayload(payload, toolFallbackIdx);
    if (step) {
      if (step.status === 'running') next.phase = 'tool_calling';
      chatAction = {
        type: 'tool',
        msgId: resolvedMsgId,
        ...(resolvedMsgUid ? { msgUid: resolvedMsgUid } : {}),
        convSeq: resolvedConvSeq,
        turnId: next.turnId,
        ...(resolvedTurnUid ? { turnUid: resolvedTurnUid } : {}),
        botId: next.botId,
        tool: step,
        blockSeq,
      };
    } else {
      chatAction = {
        type: 'ensure_streaming',
        msgId: resolvedMsgId,
        ...(resolvedMsgUid ? { msgUid: resolvedMsgUid } : {}),
        convSeq: resolvedConvSeq,
        turnId: next.turnId,
        ...(resolvedTurnUid ? { turnUid: resolvedTurnUid } : {}),
        botId: next.botId,
      };
    }
  } else if (isSegmentResetStreamKind(kind)) {
    clearOptimistic = true;
    const prevMsgId = Number(
      payload.msg_id ?? payload.segment_msg_id ?? payload.flushed_msg_id ?? cur.activeMsgId ?? 0,
    );
    const flushedKind = String(payload.flushed_kind ?? '').trim().toLowerCase();
    applySegmentResetToState(next, payload, now);
    chatAction = {
      type: 'segment_finalize',
      prevMsgId: Number.isFinite(prevMsgId) && prevMsgId > 0 ? prevMsgId : 0,
      turnId: next.turnId,
      ...(next.turnUid ? { turnUid: next.turnUid } : {}),
      botId: next.botId,
      nextMsgId: next.activeMsgId ?? 0,
      ...(next.activeMsgUid ? { nextMsgUid: next.activeMsgUid } : {}),
      nextConvSeq: next.activeConvSeq ?? 0,
      ...(flushedKind ? { flushedKind } : {}),
    };
  } else if ((kind === 'ACP_U_PLAN' || kind === 'plan') && Array.isArray(payload.items)) {
    next.plan = (payload.items as Array<Record<string, unknown>>).map((it, idx) => {
      const st = String(it?.status ?? 'pending').trim().toLowerCase();
      return {
        id: String(it?.id ?? `plan_${idx + 1}`),
        title: String(it?.title ?? it?.content ?? it?.label ?? ''),
        status: st === 'done' || st === 'completed' ? 'done' : st === 'in_progress' ? 'in_progress' : 'pending',
      };
    });
  } else if (kind === 'ACP_U_USAGE') {
    applyInlineTurnMetrics(next, payload);
  } else if (kind === 'compaction') {
    const phase = String(payload.state ?? payload.phase ?? '').trim().toLowerCase();
    if (phase === 'done' || phase === 'completed') {
      const afterTokens = Number(payload.after_tokens ?? payload.afterTokens ?? 0);
      const rawWin = payload.context_window ?? payload.size;
      applyCompactionToState(next, afterTokens, rawWin !== undefined ? Number(rawWin) : undefined);
    }
  } else if (isTerminalStreamKind(kind, payload)) {
    clearOptimistic = true;
    next.active = false;
    next.optimistic = false;
    next.authoritativeTerminal = true;
    next.phase = '';
    next.phaseLabel = '';
    const abortReason = String(payload.abort_reason ?? payload.abortReason ?? '').trim();
    if (abortReason) next.abortReason = abortReason;
    const serverElapsed = Number(payload.elapsed_ms ?? payload.elapsedMs ?? 0);
    const startedAt = next.startedAtMs && next.startedAtMs > 0 ? next.startedAtMs : now;
    next.elapsedMs =
      Number.isFinite(serverElapsed) && serverElapsed > 0 ? serverElapsed : Math.max(0, now - startedAt);
    const rawFinished = Number(payload.finished_at_ms ?? payload.finishedAtMs ?? 0);
    next.finishedAtMs = Number.isFinite(rawFinished) && rawFinished > 0 ? rawFinished : now;
    applyInlineTurnMetrics(next, payload);
    if (resolvedMsgId > 0) next.finalMsgId = resolvedMsgId;

    let msgStatus: MessageLifecycleStatus = 'done';
    if (kind === 'cancelled' || kind === 'canceled' || kind === 'aborted') {
      next.aborted = true;
      next.cancelled = true;
      msgStatus = 'aborted';
    } else if (kind === 'error') {
      next.aborted = true;
      next.errorCode = String(payload.error_code ?? payload.errorCode ?? payload.code ?? payload.reason ?? 'TURN_ERROR');
      const errText = [payload.error_message, payload.errorMessage, payload.message, payload.error, payload.detail]
        .find((v): v is string => typeof v === 'string' && v.trim().length > 0);
      next.errorMessage = errText ?? '生成过程中发生错误';
      msgStatus = 'error';
    }
    chatAction = {
      type: 'terminal',
      msgId: resolvedMsgId,
      ...(resolvedMsgUid ? { msgUid: resolvedMsgUid } : {}),
      convSeq: resolvedConvSeq,
      turnId: next.turnId,
      ...(resolvedTurnUid ? { turnUid: resolvedTurnUid } : {}),
      botId: next.botId,
      msgStatus,
      finishedAtMs: next.finishedAtMs,
      elapsedMs: next.elapsedMs,
      cancelled: next.cancelled,
      ...(abortReason ? { abortReason } : {}),
      errorCode: next.errorCode || undefined,
      errorMessage: next.errorMessage || undefined,
    };
  }

  return { next, clearOptimistic, chatAction };
}

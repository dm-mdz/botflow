import { isSameTurnIdentity } from '@botflow/core/state/chat';
import { safeContextRatio } from '../lib/format';
import { resolveStreamLocalAnchorStartMs } from '../lib/server_clock';
import type { MessageLifecycleStatus } from './chat_types';
import { deriveFieldsFromBlocks, normalizeTimelineBlocks } from './stream_blocks';
import { applyInlineTurnMetrics, createFreshTurnStreamState, getStreamMessageSink, type StreamToolStepLike } from './stream_turn_helpers';
import type { ConvTelemetryCache, StreamPhase, StreamTimelineBlock, TurnStreamState } from './stream_types';

export const DEPRECATED_LEGACY_STREAM_EVENTS = new Set([
  'acp.chunk', 'acp.thought', 'acp.heartbeat', 'acp.tool', 'acp.phase', 'acp.terminal', 'turn.segment_reset',
]);
const SNAPSHOT_REASONS = new Set(['phase', 'heartbeat', 'segment_reset', 'resume', 'terminal']);
const TERMINAL_PHASES = new Set(['done', 'error', 'cancelled', 'canceled', 'aborted']);
const num = (v: unknown): number => (Number.isFinite(Number(v ?? 0)) ? Number(v ?? 0) : 0);
const str = (v: unknown): string => (typeof v === 'string' ? v.trim() : '');

export function isCardSegmentPayload(raw: Record<string, unknown>): boolean {
  const cj = raw.card_json;
  if (cj && typeof cj === 'object') return (cj as Record<string, unknown>).segment === true;
  return typeof cj === 'string' && /"segment"\s*:\s*true/.test(cj);
}

export const normalizeSnapshotBlocks = (raw: unknown): StreamTimelineBlock[] =>
  normalizeTimelineBlocks(Array.isArray(raw) ? raw.map((b, i) => (b && typeof b === 'object' ? { ...(b as Record<string, unknown>), seq: (b as Record<string, unknown>).block_idx ?? (b as Record<string, unknown>).seq ?? i, name: (b as Record<string, unknown>).tool_name ?? (b as Record<string, unknown>).name } : b)) : raw);

const normalizePhase = (raw: unknown, workingSilent?: boolean): StreamPhase => {
  const ph = str(raw).toLowerCase();
  return (ph === 'starting' ? 'connecting' : TERMINAL_PHASES.has(ph) ? '' : (!ph && workingSilent ? 'working_silent' : ph)) as StreamPhase;
};

const parsePlan = (raw: unknown): TurnStreamState['plan'] | null =>
  Array.isArray(raw) ? (raw as Array<Record<string, unknown>>).map((it, i) => {
    const st = str(it?.status).toLowerCase();
    return { id: str(it?.id) || `plan_${i + 1}`, title: str(it?.title ?? it?.content ?? it?.label), status: st === 'done' || st === 'completed' ? 'done' : st === 'in_progress' ? 'in_progress' : 'pending' };
  }) : null;

export function isStaleDeltaForState(cur: TurnStreamState | undefined, p: Record<string, unknown>): boolean {
  if (!cur) return false;
  const tid = num(p.turn_id ?? p.turnId);
  if (tid > 0 && cur.turnId > 0 && tid < cur.turnId) return true;
  return Boolean(!cur.active && (cur.authoritativeTerminal || (cur.finalMsgId ?? 0) > 0) && isSameTurnIdentity(cur.turnId, cur.turnUid, tid, str(p.turn_uid ?? p.turnUid)));
}

function prepareTurnState(existing: TurnStreamState | undefined, p: Record<string, unknown>, now: number, activeDefault: boolean, cold?: ConvTelemetryCache) {
  const convId = num(p.conv_id ?? p.convId) || (existing?.convId ?? 0);
  const turnId = num(p.turn_id ?? p.turnId);
  const turnUid = str(p.turn_uid ?? p.turnUid);
  const botId = num(p.bot_id ?? p.botId) || (existing?.botId ?? cold?.botId ?? 0);
  const sameTurn = Boolean(existing) && (isSameTurnIdentity(existing!.turnId, existing!.turnUid, turnId, turnUid) || Boolean(existing!.optimistic));
  const next = sameTurn && existing
    ? { ...existing, turnId: turnId || existing.turnId, turnUid: turnUid || existing.turnUid, botId: botId || existing.botId }
    : createFreshTurnStreamState({ convId, turnId, turnUid, botId, active: activeDefault, phase: normalizePhase(p.phase, p.working_silent === true) || 'connecting', now, existing, coldTelemetry: cold });
  const msgId = num(p.terminal_msg_id ?? p.msg_id ?? p.msgId) || (next.activeMsgId ?? 0);
  const msgUid = str(p.msg_uid ?? p.msgUid) || (next.activeMsgUid ?? '');
  const convSeq = num(p.conv_seq ?? p.convSeq) || (next.activeConvSeq ?? 0);
  Object.assign(next, { activeMsgId: msgId, activeMsgUid: msgUid, activeConvSeq: convSeq, optimistic: false, lastHeartbeatMs: now });
  const tStart = p.turn_started_ms ?? p.started_at_ms;
  if (tStart !== undefined || p.server_now_ms !== undefined || !next.startedAtMs || next.startedAtMs <= 0) {
    const a = resolveStreamLocalAnchorStartMs({ turnStartedMs: tStart, itemServerNowMs: p.server_now_ms, elapsedMs: p.elapsed_ms, existingAnchorMs: next.startedAtMs, existingAuthoritative: next.hasAuthoritativeStart, sameTurn, localNowMs: now });
    next.startedAtMs = a.startedAtMs;
    next.hasAuthoritativeStart = a.hasAuthoritativeStart;
  }
  applyInlineTurnMetrics(next, p);
  return { convId, msgId, msgUid, convSeq, sameTurn, next };
}

export function applyTurnSnapshotToState(
  existing: TurnStreamState | undefined, p: Record<string, unknown>, now: number, cold?: ConvTelemetryCache, backgroundOnly = false,
): { next: TurnStreamState; clearOptimistic: boolean } {
  const reason = str(p.reason).toLowerCase() || 'phase';
  const rawPhase = str(p.phase).toLowerCase();
  const isTerminal = reason === 'terminal' || TERMINAL_PHASES.has(rawPhase);
  const { convId, msgId, msgUid, convSeq, sameTurn, next } = prepareTurnState(existing, p, now, !isTerminal, cold);
  const sink = backgroundOnly ? null : getStreamMessageSink();
  const parsedPlan = parsePlan(p.plan ?? p.items);
  if (parsedPlan) next.plan = parsedPlan;
  if (isTerminal) {
    const abortReason = str(p.abort_reason ?? p.abortReason);
    const isCancel = rawPhase === 'cancelled' || rawPhase === 'canceled' || rawPhase === 'aborted' || p.kind === 'cancelled' || p.kind === 'aborted';
    const isErr = !isCancel && Boolean(rawPhase === 'error' || p.kind === 'error' || p.err_code || p.err_msg);
    const msgStatus: MessageLifecycleStatus = isCancel ? 'aborted' : (isErr ? 'error' : 'done');
    Object.assign(next, {
      active: false, authoritativeTerminal: true, phase: '', phaseLabel: '', finalMsgId: msgId,
      elapsedMs: num(p.elapsed_ms) || Math.max(0, now - (next.startedAtMs || now)), finishedAtMs: num(p.finished_at_ms) || now,
      ...(backgroundOnly ? { lightweightOnly: true, needsHydrate: true, backgroundDeferred: true } : {}),
      ...(abortReason ? { abortReason } : {}), ...(isCancel ? { aborted: true, cancelled: true } : {}),
      ...(isErr ? { aborted: true, errorCode: str(p.err_code ?? p.error_code ?? p.code) || 'TURN_ERROR', errorMessage: str(p.err_msg ?? p.error_message ?? p.message) || '生成过程中发生错误' } : {}),
    });
    sink?.finalizeStreamingMsg(convId, { msgId, ...(msgUid ? { msgUid } : {}), convSeq, turnId: next.turnId, ...(next.turnUid ? { turnUid: next.turnUid } : {}), botId: next.botId, msgStatus, finishedAtMs: next.finishedAtMs, elapsedMs: next.elapsedMs, cancelled: next.cancelled, ...(abortReason ? { abortReason } : {}), errorCode: next.errorCode || undefined, errorMessage: next.errorMessage || undefined });
    return { next, clearOptimistic: true };
  }
  if (reason === 'segment_reset') {
    const prevMsgId = num(p.flushed_msg_id ?? p.msg_id ?? existing?.activeMsgId);
    const nextMsgId = num(p.next_msg_id ?? p.new_msg_id);
    const nextMsgUid = str(p.next_msg_uid ?? p.new_msg_uid);
    const nextConvSeq = num(p.next_conv_seq ?? p.new_conv_seq);
    Object.assign(next, { active: true, authoritativeTerminal: false, phase: 'thinking', phaseLabel: '', startedAtMs: now, elapsedMs: 0, ttftMs: 0, activeMsgId: nextMsgId, activeMsgUid: nextMsgUid, activeConvSeq: nextConvSeq, plan: [] });
    if (prevMsgId > 0) {
      if (str(p.flushed_kind).toLowerCase() === 'empty_discarded') sink?.removeMessage(convId, prevMsgId);
      else sink?.finalizeStreamingMsg(convId, { msgId: prevMsgId, turnId: next.turnId, turnUid: next.turnUid, botId: next.botId, msgStatus: 'done', isSegment: true, finishedAtMs: now });
      sink?.removeOptimisticPlaceholder(convId);
    }
    sink?.ensureStreamingMessage({ convId, msgId: nextMsgId, ...(nextMsgUid ? { msgUid: nextMsgUid } : {}), convSeq: nextConvSeq, turnId: next.turnId, ...(next.turnUid ? { turnUid: next.turnUid } : {}), botId: next.botId, now });
    return { next, clearOptimistic: true };
  }
  Object.assign(next, {
    active: p.active !== false, authoritativeTerminal: false,
    phase: normalizePhase(rawPhase, p.working_silent === true) || next.phase || 'connecting',
    ...(typeof p.phase_label === 'string' ? { phaseLabel: p.phase_label } : {}),
    ...(backgroundOnly ? { lightweightOnly: true, needsHydrate: true, backgroundDeferred: true } : { lightweightOnly: false, needsHydrate: false, backgroundDeferred: false }),
  });
  const hasPayloadContent = reason === 'resume' || Array.isArray(p.blocks) || typeof p.reply_text === 'string' || typeof p.text === 'string';
  if (sink && hasPayloadContent) {
    const blocks = normalizeSnapshotBlocks(p.blocks ?? p.blocks_json);
    const d = deriveFieldsFromBlocks(blocks);
    const rawTxt = typeof p.reply_text === 'string' ? p.reply_text : (typeof p.text === 'string' ? p.text : '');
    const content = rawTxt.length >= d.text.length ? rawTxt : d.text;
    const rawTh = typeof p.thinking_text === 'string' ? p.thinking_text : (typeof p.thinking === 'string' ? p.thinking : '');
    const thinking = rawTh.length >= d.thinking.length ? rawTh : d.thinking;
    if (!rawPhase) next.phase = content ? 'streaming' : thinking ? 'thinking' : 'connecting';
    sink.hydrateStreamingSnapshot({ convId, msgId, ...(msgUid ? { msgUid } : {}), convSeq, turnId: next.turnId, ...(next.turnUid ? { turnUid: next.turnUid } : {}), botId: next.botId, active: next.active, content, thinking, tools: d.tools, blocks, startedAtMs: next.startedAtMs || now });
  } else if (sink && !(reason === 'heartbeat' && sameTurn && existing?.active)) {
    sink.ensureStreamingMessage({ convId, msgId, ...(msgUid ? { msgUid } : {}), convSeq, turnId: next.turnId, ...(next.turnUid ? { turnUid: next.turnUid } : {}), botId: next.botId, now });
  }
  return { next, clearOptimistic: true };
}

export function applyStreamEvent(
  existing: TurnStreamState | undefined, raw: Record<string, unknown>, now: number, cold?: ConvTelemetryCache, skipSink = false,
): { next: TurnStreamState; clearOptimistic: boolean } | null {
  const ev = str(raw.event).toLowerCase();
  if (ev && DEPRECATED_LEGACY_STREAM_EVENTS.has(ev)) return null;
  const reason = str(raw.reason).toLowerCase();
  if (ev === 'turn_snapshot' || (!ev && SNAPSHOT_REASONS.has(reason))) {
    if (reason === 'heartbeat' && existing?.active && num(raw.turn_id ?? raw.turnId) > 0 && existing.turnId > 0 && num(raw.turn_id ?? raw.turnId) !== existing.turnId) return null;
    return applyTurnSnapshotToState(existing, raw, now, cold, skipSink);
  }
  const dk = str(raw.delta_kind).toLowerCase();
  if (ev === 'turn_delta' || dk) {
    if (isStaleDeltaForState(existing, raw)) return null;
    const { convId, msgId, msgUid, convSeq, next } = prepareTurnState(existing, raw, now, true, cold);
    const blockSeq = raw.block_idx !== undefined ? num(raw.block_idx) : (raw.block_seq !== undefined ? num(raw.block_seq) : undefined);
    Object.assign(next, { active: true, authoritativeTerminal: false });
    const sink = skipSink ? null : getStreamMessageSink();
    const meta = { convId, msgId, ...(msgUid ? { msgUid } : {}), convSeq, turnId: next.turnId, ...(next.turnUid ? { turnUid: next.turnUid } : {}), botId: next.botId, now };
    if (dk === 'text' || dk === 'thinking') {
      const chunk = typeof raw.text === 'string' ? raw.text : (typeof raw.delta === 'string' ? raw.delta : '');
      if (dk === 'text') Object.assign(next, { phase: 'streaming', phaseLabel: '', ...(chunk && next.ttftMs <= 0 && next.startedAtMs ? { ttftMs: Math.max(1, now - next.startedAtMs) } : {}) });
      else if (next.phase !== 'streaming') Object.assign(next, { phase: 'thinking', phaseLabel: '' });
      if (chunk) sink?.applyStreamingDelta({ ...meta, events: [{ kind: dk, chunk, ...(blockSeq !== undefined ? { blockSeq } : {}), tsMs: now }] });
      else sink?.ensureStreamingMessage(meta);
      return { next, clearOptimistic: true };
    }
    if (dk === 'tool_start' || dk === 'tool_update' || dk === 'tool_end') {
      const stRaw = str(raw.status).toLowerCase();
      const status: StreamToolStepLike['status'] = stRaw === 'error' || stRaw === 'failed' ? 'error' : (dk === 'tool_end' || stRaw === 'done' || stRaw === 'completed' ? 'done' : 'running');
      const name = str(raw.tool_name ?? raw.name ?? raw.summary);
      if (status === 'running') next.phase = 'tool_calling';
      if (name) sink?.applyStreamingTool({ ...meta, tool: { id: str(raw.tool_id ?? raw.id) || `tool_${blockSeq ?? 1}`, name, status, summary: str(raw.summary ?? raw.tool_name ?? raw.name) }, blockSeq });
      else sink?.ensureStreamingMessage(meta);
      return { next, clearOptimistic: true };
    }
    return { next, clearOptimistic: false };
  }
  const kind = str(raw.kind);
  if (!ev && kind) {
    if (kind === 'delta' || kind === 'text' || kind === 'thinking') return applyStreamEvent(existing, { ...raw, event: 'turn_delta', delta_kind: kind === 'thinking' ? 'thinking' : 'text', text: raw.delta ?? raw.text }, now, cold, skipSink);
    if (kind === 'tool' || kind === 'tool_step') return applyStreamEvent(existing, { ...raw, ...(raw.tool && typeof raw.tool === 'object' ? (raw.tool as Record<string, unknown>) : {}), event: 'turn_delta', delta_kind: 'tool_update', ...(raw.title && !raw.name ? { tool_name: raw.title } : {}) }, now, cold, skipSink);
    if (kind === 'turn_segment_reset' || kind === 'segment_reset') return applyTurnSnapshotToState(existing, { ...raw, event: 'turn_snapshot', reason: 'segment_reset' }, now, cold, skipSink);
    if (kind === 'heartbeat') return applyStreamEvent(existing, { ...raw, event: 'turn_snapshot', reason: 'heartbeat' }, now, cold, skipSink);
    if (kind === 'compaction' && (str(raw.state).toLowerCase() === 'done' || str(raw.phase).toLowerCase() === 'done')) {
      const cur = existing ? { ...existing } : createFreshTurnStreamState({ convId: num(raw.conv_id), turnId: num(raw.turn_id), botId: num(raw.bot_id), active: false, phase: '', now, coldTelemetry: cold });
      const after = Math.max(0, num(raw.after_tokens));
      return { next: { ...cur, contextUsed: after, contextKnown: true, contextSource: 'compacted', contextRatio: safeContextRatio(after, cur.contextSize) }, clearOptimistic: false };
    }
    if (kind === 'phase' || TERMINAL_PHASES.has(kind) || raw.done === true) return applyTurnSnapshotToState(existing, { ...raw, event: 'turn_snapshot', reason: kind === 'phase' ? 'phase' : 'terminal', phase: kind === 'phase' ? raw.phase : kind }, now, cold, skipSink);
    if (kind === 'ACP_U_USAGE' || kind === 'ACP_U_PLAN' || kind === 'plan') {
      const cur = existing ? { ...existing } : createFreshTurnStreamState({ convId: num(raw.conv_id), turnId: num(raw.turn_id), botId: num(raw.bot_id), active: false, phase: '', now, coldTelemetry: cold });
      applyInlineTurnMetrics(cur, raw);
      const pl = parsePlan(raw.items ?? raw.plan);
      if (pl) cur.plan = pl;
      return { next: cur, clearOptimistic: false };
    }
  }
  return null;
}

export function reconcileInactiveBotStreamsInMap(
  byConv: Record<number, TurnStreamState>, botId: number, prevConvId: number | null, nextState: string, now: number, onClear: (cid: number) => void,
): Record<number, TurnStreamState> | null {
  let changed = false;
  const nextMap = { ...byConv };
  for (const [rawId, cur] of Object.entries(nextMap)) {
    const cid = Number(rawId);
    if (!cur.active || (cur.botId !== botId && !(cur.botId === 0 && prevConvId === cid)) || (cur.optimistic && nextState === 'IDLE')) continue;
    onClear(cid);
    nextMap[cid] = { ...cur, active: false, optimistic: false, phase: '', phaseLabel: '', elapsedMs: cur.elapsedMs || Math.max(0, now - (cur.startedAtMs || now)), finishedAtMs: cur.finishedAtMs || now, ...(nextState === 'ERROR' && !cur.errorMessage ? { aborted: true } : {}) };
    changed = true;
  }
  return changed ? nextMap : null;
}

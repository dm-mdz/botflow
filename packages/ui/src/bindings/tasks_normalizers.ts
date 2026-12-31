import { BF_ERRORS } from '@botflow/core/protocol';

export type TaskStatus = 'OPEN' | 'IN_PROGRESS' | 'REVIEW' | 'BLOCKED' | 'DONE' | 'REJECTED';
export type TaskPauseScopeType = 'proj' | 'project' | 'bot' | 'task' | 'stage';
export type ScheduleLastStatus = 'ok' | 'skipped_busy' | 'skipped_paused' | 'error' | '';
export interface TaskItem {
  id: number; taskUid?: string; projId: number; title: string; description: string; stage?: string; acceptCriteria?: string;
  status: TaskStatus; paused?: boolean; assigneeBotId: number | null; upstreamId?: number | null; parentTaskId?: number | null;
  targetDeviceId?: string; batchId: number | null; rejectReason?: string; verbatimIntent?: string; refFiles?: string[];
  rawMetrics?: Record<string, unknown>; blindspots?: string; updatedAtMs: number;
}
export interface TaskPauseScope { scopeType: TaskPauseScopeType; scopeId: number | string; projId?: number; paused: boolean; reason?: string; pausedMs?: number; }
export interface StructuredOption { id: string; label: string; desc?: string; recommended?: boolean; }
export interface TaskDecision {
  id: number; projId: number; question: string; options: string[]; structuredOptions?: StructuredOption[]; decisionUid?: string;
  m4TodoId?: string; convId?: number; botId?: number; contextText?: string; status: 'OPEN' | 'ANSWERED' | 'CLOSED'; chosenOption?: string; answerNote?: string;
}
export interface TaskSchedule {
  id: number; schedUid?: string; projId: number; name: string; cronExpr: string; targetBotId: number; prompt: string; enabled: boolean;
  convId?: number; nextRunMs?: number; lastRunMs?: number; timezone?: string; lastStatus?: ScheduleLastStatus; lastError?: string; runCount?: number; skipCount?: number;
}
export interface DecisionSettledRef { decisionId?: number; decisionUid?: string; m4TodoId?: string; }
export type DecisionSettledListener = (ref: DecisionSettledRef) => void;

const TASK_STATUS_MAP: Readonly<Record<string, TaskStatus>> = {
  IN_PROGRESS: 'IN_PROGRESS', RUNNING: 'IN_PROGRESS', DOING: 'IN_PROGRESS', REVIEW: 'REVIEW', SUBMITTED: 'REVIEW', IN_REVIEW: 'REVIEW',
  BLOCKED: 'BLOCKED', PAUSED: 'BLOCKED', DONE: 'DONE', ACCEPTED: 'DONE', COMPLETED: 'DONE', REJECTED: 'REJECTED', FAILED: 'REJECTED',
};
const BE_STATUS_MAP: Readonly<Record<string, 'TODO' | 'DOING' | 'REVIEW' | 'ACCEPTED' | 'BLOCKED'>> = {
  IN_PROGRESS: 'DOING', DOING: 'DOING', RUNNING: 'DOING', REVIEW: 'REVIEW', SUBMITTED: 'REVIEW', IN_REVIEW: 'REVIEW',
  DONE: 'ACCEPTED', ACCEPTED: 'ACCEPTED', COMPLETED: 'ACCEPTED', BLOCKED: 'BLOCKED', PAUSED: 'BLOCKED', REJECTED: 'BLOCKED', FAILED: 'BLOCKED',
};
const SCHED_STATUSES = new Set<ScheduleLastStatus>(['ok', 'skipped_busy', 'skipped_paused', 'error']);
const str = (v: unknown): string => (typeof v === 'string' ? v.trim() : '');
const posOrNull = (v: unknown): number | null => (v != null && Number(v) > 0 ? Number(v) : null);
export const normalizeTaskStatus = (raw: unknown): TaskStatus => TASK_STATUS_MAP[String(raw ?? '').trim().toUpperCase()] ?? 'OPEN';
export const toBackendTaskStatus = (status: TaskStatus | string): 'TODO' | 'DOING' | 'REVIEW' | 'ACCEPTED' | 'BLOCKED' => BE_STATUS_MAP[String(status ?? '').trim().toUpperCase()] ?? 'TODO';
export const normalizePauseScopeType = (raw: unknown): TaskPauseScopeType => {
  const s = String(raw ?? '').trim().toLowerCase();
  return s === 'project' || s === 'proj' ? 'project' : s === 'bot' || s === 'stage' ? s : 'task';
};
export const isSamePauseScopeType = (a: TaskPauseScopeType, b: TaskPauseScopeType): boolean => (a === 'proj' ? 'project' : a) === (b === 'proj' ? 'project' : b);
export function normalizePausedScope(raw: Record<string, unknown>): TaskPauseScope {
  const rawId = raw.scopeId ?? raw.scope_id ?? 0, numId = Number(rawId);
  const scopeId = typeof rawId === 'string' && rawId.trim() && !/^\d+$/.test(rawId.trim()) ? rawId.trim() : Number.isFinite(numId) ? numId : String(rawId ?? '');
  const projVal = Number(raw.projId ?? raw.proj_id ?? 0), pausedMs = Number(raw.pausedMs ?? raw.paused_ms ?? 0), reason = str(raw.reason);
  return { scopeType: normalizePauseScopeType(raw.scopeType ?? raw.scope_type ?? raw.scope), scopeId, ...(projVal > 0 ? { projId: projVal } : {}), paused: raw.paused !== false, ...(reason ? { reason } : {}), ...(pausedMs > 0 ? { pausedMs } : {}) };
}
export function normalizeTask(raw: Record<string, unknown>, fallbackProjId = 0): TaskItem {
  const stage = str(raw.stage ?? raw.stage_name), acceptCriteria = str(raw.acceptCriteria ?? raw.accept_criteria), rej = str(raw.rejectReason ?? raw.reject_reason ?? raw.pause_reason);
  const taskUid = str(raw.taskUid ?? raw.task_uid), td = raw.targetDeviceId ?? raw.target_device_id, intent = str(raw.verbatimIntent ?? raw.verbatim_intent), blind = str(raw.blindspots);
  const rawRefs = raw.refFiles ?? raw.ref_files, rawMetrics = raw.rawMetrics ?? raw.raw_metrics, parentTaskId = posOrNull(raw.parentTaskId ?? raw.parent_task_id);
  return {
    id: Number(raw.id ?? raw.task_id ?? 0), ...(taskUid ? { taskUid } : {}), projId: Number(raw.projId ?? raw.proj_id ?? fallbackProjId ?? 0),
    title: String(raw.title ?? ''), description: String(raw.description ?? raw.desc ?? ''), ...(stage ? { stage } : {}), ...(acceptCriteria ? { acceptCriteria } : {}),
    status: normalizeTaskStatus(raw.status), ...(typeof raw.paused === 'boolean' ? { paused: raw.paused } : {}), assigneeBotId: posOrNull(raw.assigneeBotId ?? raw.assignee_bot_id ?? raw.bot_id),
    upstreamId: posOrNull(raw.upstreamId ?? raw.upstream_id), ...(parentTaskId ? { parentTaskId } : {}), targetDeviceId: typeof td === 'string' ? td : undefined,
    batchId: posOrNull(raw.batchId ?? raw.batch_id), rejectReason: rej || undefined, ...(intent ? { verbatimIntent: intent } : {}), ...(Array.isArray(rawRefs) ? { refFiles: rawRefs.map(String) } : {}),
    ...(rawMetrics && typeof rawMetrics === 'object' && !Array.isArray(rawMetrics) ? { rawMetrics: rawMetrics as Record<string, unknown> } : {}),
    ...(blind ? { blindspots: blind } : {}), updatedAtMs: Number(raw.updatedAtMs ?? raw.updated_ms ?? raw.updated_at_ms ?? Date.now()),
  };
}
export function parseStructuredOptions(raw: unknown): StructuredOption[] {
  let target: unknown = raw;
  if (typeof target === 'string') {
    if (!target.trim()) return [];
    try { target = JSON.parse(target.trim()); } catch { return []; }
  }
  if (target && typeof target === 'object' && !Array.isArray(target)) {
    const r = target as Record<string, unknown>;
    if (Array.isArray(r.options)) target = r.options;
    else if (typeof r.options_json === 'string' && r.options_json.trim()) return parseStructuredOptions(r.options_json);
    else if (r.payload_json != null) {
      const nested = parseStructuredOptions(r.payload_json);
      if (nested.length) return nested;
    } else if (Array.isArray(r.questions) && r.questions[0] && typeof r.questions[0] === 'object') target = (r.questions[0] as Record<string, unknown>).options;
  }
  if (!Array.isArray(target)) return [];
  return target.flatMap((item, idx) => {
    if (typeof item === 'string' || typeof item === 'number' || typeof item === 'boolean') return String(item).trim() ? [{ id: String(item).trim(), label: String(item).trim() }] : [];
    if (!item || typeof item !== 'object') return [];
    const o = item as Record<string, unknown>, rl = o.label ?? o.title ?? o.text ?? o.name ?? o.option ?? o.value ?? o.id, ri = o.id ?? o.value ?? o.key ?? rl ?? String(idx);
    const label = typeof rl === 'string' || typeof rl === 'number' ? String(rl).trim() : '', id = typeof ri === 'string' || typeof ri === 'number' ? String(ri).trim() : '';
    if (!label && !id) return [];
    const desc = str(o.desc ?? o.description ?? o.detail ?? o.subtitle);
    return [{ id: id || label, label: label || id, ...(desc ? { desc } : {}), ...(o.recommended === true || o.is_recommended === true || o.default === true ? { recommended: true } : {}) }];
  });
}
export function normalizeDecision(raw: Record<string, unknown>, fallbackProjId = 0): TaskDecision {
  const structuredOptions = parseStructuredOptions(raw.structuredOptions ?? raw.options ?? raw.options_json), id = Number(raw.id ?? raw.decision_id ?? 0), rawUid = str(raw.decisionUid ?? raw.decision_uid);
  const decisionUid = (rawUid && (!/^-?\d+$/.test(rawUid) || Number(rawUid) > 0) ? rawUid : '') || (id > 0 ? String(id) : '');
  const todo = String(raw.m4TodoId ?? raw.m4_todo_id ?? '').trim(), ctx = str(raw.contextText ?? raw.context_text ?? raw.context);
  const chosen = raw.chosenOption ?? raw.chosen_option ?? raw.answer_opt ?? raw.opt, note = raw.answerNote ?? raw.answer_note ?? raw.note, conv = raw.convId ?? raw.conv_id, bot = raw.botId ?? raw.bot_id;
  return {
    id, projId: Number(raw.projId ?? raw.proj_id ?? fallbackProjId ?? 0), question: String(raw.question ?? raw.title ?? ''), options: structuredOptions.map((o) => o.label), structuredOptions,
    status: String(raw.status ?? 'OPEN').trim().toUpperCase() === 'OPEN' ? 'OPEN' : 'ANSWERED', ...(decisionUid ? { decisionUid } : {}), ...(todo ? { m4TodoId: todo } : {}),
    ...(conv != null ? { convId: Number(conv) || 0 } : {}), ...(bot != null && Number(bot) > 0 ? { botId: Number(bot) } : {}),
    ...(ctx ? { contextText: ctx } : {}), ...(typeof chosen === 'string' && chosen ? { chosenOption: chosen } : {}), ...(typeof note === 'string' && note ? { answerNote: note } : {}),
  };
}
export function normalizeSchedule(raw: Record<string, unknown>, fallbackProjId = 0): TaskSchedule {
  const prompt = String(raw.prompt ?? raw.prompt_text ?? raw.name ?? ''), schedUid = str(raw.schedUid ?? raw.sched_uid);
  const ls = String(raw.lastStatus ?? raw.last_status ?? '').trim().toLowerCase() as ScheduleLastStatus, tz = str(raw.timezone), err = str(raw.lastError ?? raw.last_error);
  const rc = Number(raw.runCount ?? raw.run_count ?? 0), sc = Number(raw.skipCount ?? raw.skip_count ?? 0);
  return {
    id: Number(raw.id ?? raw.schedule_id ?? 0), ...(schedUid ? { schedUid } : {}), projId: Number(raw.projId ?? raw.proj_id ?? fallbackProjId ?? 0),
    name: String(raw.name ?? prompt).slice(0, 64), cronExpr: String(raw.cronExpr ?? raw.cron_expr ?? raw.cron_or_sec ?? raw.expr ?? ''),
    targetBotId: Number(raw.targetBotId ?? raw.target_bot_id ?? raw.bot_id ?? 0), prompt, enabled: raw.enabled !== false,
    ...(raw.convId != null || raw.conv_id != null ? { convId: Number(raw.convId ?? raw.conv_id ?? 0) || 0 } : {}),
    ...(raw.nextRunMs != null || raw.next_run_ms != null ? { nextRunMs: Number(raw.nextRunMs ?? raw.next_run_ms ?? 0) || 0 } : {}),
    ...(raw.lastRunMs != null || raw.last_run_ms != null ? { lastRunMs: Number(raw.lastRunMs ?? raw.last_run_ms ?? 0) || 0 } : {}),
    ...(tz ? { timezone: tz } : {}), ...(SCHED_STATUSES.has(ls) ? { lastStatus: ls } : {}), ...(err ? { lastError: err } : {}),
    ...(Number.isFinite(rc) && rc > 0 ? { runCount: rc } : {}), ...(Number.isFinite(sc) && sc > 0 ? { skipCount: sc } : {}),
  };
}
export function applyDecisionPushEvent(decisions: readonly TaskDecision[], ev: string, payload: Record<string, unknown>): { next: TaskDecision[]; settledRef?: DecisionSettledRef } | null {
  if (ev === 'decision_created') {
    const norm = normalizeDecision((payload.decision && typeof payload.decision === 'object' ? payload.decision : payload) as Record<string, unknown>);
    if (!(norm.id > 0 || norm.decisionUid)) return null;
    const idx = decisions.findIndex((d) => (norm.id > 0 && d.id === norm.id) || (norm.decisionUid && d.decisionUid === norm.decisionUid));
    return { next: idx >= 0 ? decisions.map((d, i) => (i === idx ? { ...d, ...norm } : d)) : [...decisions, norm] };
  }
  if (ev !== 'decision_answered' && ev !== 'decision_expired') return null;
  const tid = Number(payload.id ?? payload.decision_id ?? 0), tuid = str(payload.decision_uid ?? payload.decisionUid), ttodo = str(payload.m4_todo_id ?? payload.m4TodoId);
  const chosen = str(payload.chosen_option ?? payload.chosenOption ?? payload.answer_opt ?? payload.opt), note = str(payload.answer_note ?? payload.answerNote ?? payload.note);
  let firstMatch: TaskDecision | undefined;
  const next = decisions.map((d) => {
    if (!((tid > 0 && d.id === tid) || (tuid && d.decisionUid === tuid) || (ttodo && d.m4TodoId === ttodo))) return d;
    if (!firstMatch) firstMatch = d;
    return { ...d, status: 'ANSWERED' as const, ...(chosen ? { chosenOption: chosen } : {}), ...(note ? { answerNote: note } : {}) };
  });
  return { next, settledRef: { decisionId: tid > 0 ? tid : firstMatch?.id, decisionUid: tuid || firstMatch?.decisionUid, m4TodoId: ttodo || firstMatch?.m4TodoId } };
}
export const mergeItemsByProjId = <T extends { projId: number }>(existing: readonly T[], incoming: readonly T[], projId: number): T[] =>
  [...existing.filter((item) => item.projId !== projId), ...incoming];
export function mergeTasksPreservingLoadedDone<TSum extends { totalCount: number; activeCount: number; doneTotalCount: number; doneReturned: number; hasMoreDone: boolean }>(
  existingAll: readonly TaskItem[], projId: number, incomingProjTasks: readonly TaskItem[], incomingCompact: boolean, compactIds: Set<number>, incomingSummary?: TSum,
): { nextTasks: TaskItem[]; nextSummary?: TSum } {
  const incIds = new Set(incomingProjTasks.map((t) => t.id)), preservedDone = existingAll.filter((t) => t.projId === projId && t.status === 'DONE' && !incIds.has(t.id));
  const preservedCompact = new Set(preservedDone.filter((t) => compactIds.has(t.id)).map((t) => t.id));
  for (const t of existingAll) if (t.projId === projId) compactIds.delete(t.id);
  if (incomingCompact) for (const t of incomingProjTasks) compactIds.add(t.id);
  for (const id of preservedCompact) compactIds.add(id);
  const nextTasks = [...existingAll.filter((t) => t.projId !== projId), ...incomingProjTasks, ...preservedDone];
  if (!incomingSummary || preservedDone.length === 0) return { nextTasks, nextSummary: incomingSummary };
  const doneReturned = Math.max(incomingSummary.doneReturned, incomingProjTasks.filter((t) => t.status === 'DONE').length + preservedDone.length);
  const doneTotalCount = Math.max(incomingSummary.doneTotalCount, doneReturned);
  return { nextTasks, nextSummary: { ...incomingSummary, doneTotalCount, doneReturned, hasMoreDone: doneReturned < doneTotalCount, totalCount: Math.max(incomingSummary.totalCount, incomingSummary.activeCount + doneTotalCount) } };
}
const STALE_TODO_CODES = new Set<number>([BF_ERRORS.BF_SEC_E_TODO_GONE, BF_ERRORS.BF_SEC_E_TICKET_USED, -100003, -5]);
const STALE_TODO_NAMES = new Set(['BF_SEC_E_TODO_GONE', 'BF_SEC_E_TICKET_USED', 'DM_NOT_FOUND']);
const STALE_DEC_CODES = new Set<number>([BF_ERRORS.BF_TASK_E_DECISION_CLOSED, BF_ERRORS.BF_TASK_E_NOT_FOUND, BF_ERRORS.BF_TASK_E_BAD_STATE, -100003, -5]);
const STALE_DEC_NAMES = new Set(['BF_TASK_E_DECISION_CLOSED', 'BF_TASK_E_NOT_FOUND', 'BF_TASK_E_BAD_STATE', 'DM_NOT_FOUND']);
export function isStaleTodoOrDecisionRpcError(err: unknown, domain: 'todo' | 'decision'): boolean {
  if (!err || typeof err !== 'object') return false;
  const rec = err as { code?: unknown; errorName?: unknown }, code = typeof rec.code === 'number' && Number.isFinite(rec.code) ? rec.code : 0, name = String(rec.errorName ?? '').trim().toUpperCase();
  return domain === 'todo' ? STALE_TODO_CODES.has(code) || (Boolean(name) && STALE_TODO_NAMES.has(name)) : STALE_DEC_CODES.has(code) || (Boolean(name) && STALE_DEC_NAMES.has(name));
}

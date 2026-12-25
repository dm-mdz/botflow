import { BF_ERRORS } from '../gen/rpc.gen';

export type TaskStatus = 'OPEN' | 'IN_PROGRESS' | 'REVIEW' | 'BLOCKED' | 'DONE' | 'REJECTED';
export type TaskPauseScopeType = 'proj' | 'project' | 'bot' | 'task' | 'stage';
export type ScheduleLastStatus = 'ok' | 'skipped_busy' | 'skipped_paused' | 'error' | '';

export interface TaskItem {
  id: number;
  projId: number;
  title: string;
  description: string;
  stage?: string;
  acceptCriteria?: string;
  status: TaskStatus;
  assigneeBotId: number | null;
  upstreamId?: number | null;
  targetDeviceId?: string;
  batchId: number | null;
  rejectReason?: string;
  updatedAtMs: number;
}

export interface TaskPauseScope {
  scopeType: TaskPauseScopeType;
  scopeId: number | string;
  projId?: number;
  paused: boolean;
  reason?: string;
  pausedMs?: number;
}

export interface StructuredOption {
  id: string;
  label: string;
  desc?: string;
  recommended?: boolean;
}

export interface TaskDecision {
  id: number;
  projId: number;
  question: string;
  options: string[];
  structuredOptions?: StructuredOption[];
  decisionUid?: string;
  m4TodoId?: string;
  convId?: number;
  botId?: number;
  contextText?: string;
  status: 'OPEN' | 'ANSWERED' | 'CLOSED';
  chosenOption?: string;
  answerNote?: string;
}

export interface TaskSchedule {
  id: number;
  projId: number;
  name: string;
  cronExpr: string;
  targetBotId: number;
  prompt: string;
  enabled: boolean;
  convId?: number;
  nextRunMs?: number;
  lastRunMs?: number;
  timezone?: string;
  lastStatus?: ScheduleLastStatus;
  lastError?: string;
  runCount?: number;
  skipCount?: number;
}

export interface DecisionSettledRef {
  decisionId?: number;
  decisionUid?: string;
  m4TodoId?: string;
}

export type DecisionSettledListener = (ref: DecisionSettledRef) => void;

export function normalizeTaskStatus(raw: unknown): TaskStatus {
  const s = String(raw ?? '').trim().toUpperCase();
  if (s === 'IN_PROGRESS' || s === 'RUNNING' || s === 'DOING') return 'IN_PROGRESS';
  if (s === 'REVIEW' || s === 'SUBMITTED' || s === 'IN_REVIEW') return 'REVIEW';
  if (s === 'BLOCKED' || s === 'PAUSED') return 'BLOCKED';
  if (s === 'DONE' || s === 'ACCEPTED' || s === 'COMPLETED') return 'DONE';
  if (s === 'REJECTED' || s === 'FAILED') return 'REJECTED';
  return 'OPEN';
}

export function toBackendTaskStatus(
  status: TaskStatus | string,
): 'TODO' | 'DOING' | 'REVIEW' | 'ACCEPTED' | 'BLOCKED' {
  const s = String(status ?? '').trim().toUpperCase();
  if (s === 'IN_PROGRESS' || s === 'DOING' || s === 'RUNNING') return 'DOING';
  if (s === 'REVIEW' || s === 'SUBMITTED' || s === 'IN_REVIEW') return 'REVIEW';
  if (s === 'DONE' || s === 'ACCEPTED' || s === 'COMPLETED') return 'ACCEPTED';
  if (s === 'BLOCKED' || s === 'PAUSED' || s === 'REJECTED' || s === 'FAILED') return 'BLOCKED';
  return 'TODO';
}

export function normalizePauseScopeType(raw: unknown): TaskPauseScopeType {
  const s = String(raw ?? '').trim().toLowerCase();
  if (s === 'project' || s === 'proj') return 'project';
  if (s === 'bot') return 'bot';
  if (s === 'stage') return 'stage';
  return 'task';
}

export function isSamePauseScopeType(a: TaskPauseScopeType, b: TaskPauseScopeType): boolean {
  const na = a === 'proj' ? 'project' : a;
  const nb = b === 'proj' ? 'project' : b;
  return na === nb;
}

export function normalizePausedScope(raw: Record<string, unknown>): TaskPauseScope {
  const scopeType = normalizePauseScopeType(raw.scopeType ?? raw.scope_type ?? raw.scope);
  const rawId = raw.scopeId ?? raw.scope_id ?? 0;
  const numId = Number(rawId);
  const scopeId =
    typeof rawId === 'string' && rawId.trim() && !/^\d+$/.test(rawId.trim())
      ? rawId.trim()
      : Number.isFinite(numId)
        ? numId
        : String(rawId ?? '');
  const projVal = Number(raw.projId ?? raw.proj_id ?? 0);
  const pausedMs = Number(raw.pausedMs ?? raw.paused_ms ?? 0);
  const reason = typeof raw.reason === 'string' && raw.reason.trim() ? raw.reason.trim() : undefined;
  return {
    scopeType,
    scopeId,
    ...(projVal > 0 ? { projId: projVal } : {}),
    paused: raw.paused !== false,
    ...(reason ? { reason } : {}),
    ...(pausedMs > 0 ? { pausedMs } : {}),
  };
}

export function normalizeTask(raw: Record<string, unknown>, fallbackProjId = 0): TaskItem {
  const botVal = raw.assigneeBotId ?? raw.assignee_bot_id ?? raw.bot_id;
  const upVal = raw.upstreamId ?? raw.upstream_id;
  const batchVal = raw.batchId ?? raw.batch_id;
  const stageRaw = raw.stage ?? raw.stage_name;
  const stage = typeof stageRaw === 'string' && stageRaw.trim() ? stageRaw.trim() : undefined;
  const acceptRaw = raw.acceptCriteria ?? raw.accept_criteria;
  const acceptCriteria =
    typeof acceptRaw === 'string' && acceptRaw.trim() ? acceptRaw.trim() : undefined;
  return {
    id: Number(raw.id ?? raw.task_id ?? 0),
    projId: Number(raw.projId ?? raw.proj_id ?? fallbackProjId ?? 0),
    title: String(raw.title ?? ''),
    description: String(raw.description ?? raw.desc ?? ''),
    ...(stage ? { stage } : {}),
    ...(acceptCriteria ? { acceptCriteria } : {}),
    status: normalizeTaskStatus(raw.status),
    assigneeBotId: botVal != null && Number(botVal) > 0 ? Number(botVal) : null,
    upstreamId: upVal != null && Number(upVal) > 0 ? Number(upVal) : null,
    targetDeviceId:
      typeof (raw.targetDeviceId ?? raw.target_device_id) === 'string'
        ? String(raw.targetDeviceId ?? raw.target_device_id)
        : undefined,
    batchId: batchVal != null && Number(batchVal) > 0 ? Number(batchVal) : null,
    rejectReason:
      typeof (raw.rejectReason ?? raw.reject_reason ?? raw.pause_reason) === 'string' &&
      String(raw.rejectReason ?? raw.reject_reason ?? raw.pause_reason)
        ? String(raw.rejectReason ?? raw.reject_reason ?? raw.pause_reason)
        : undefined,
    updatedAtMs: Number(raw.updatedAtMs ?? raw.updated_ms ?? raw.updated_at_ms ?? Date.now()),
  };
}

function normalizeOneStructuredOption(item: unknown, idx: number): StructuredOption | null {
  if (typeof item === 'string') {
    const clean = item.trim();
    return clean ? { id: clean, label: clean } : null;
  }
  if (typeof item === 'number' || typeof item === 'boolean') {
    const s = String(item);
    return { id: s, label: s };
  }
  if (!item || typeof item !== 'object') return null;
  const obj = item as Record<string, unknown>;
  const rawLabel =
    obj.label ?? obj.title ?? obj.text ?? obj.name ?? obj.option ?? obj.value ?? obj.id;
  const rawId = obj.id ?? obj.value ?? obj.key ?? rawLabel ?? String(idx);
  const label = typeof rawLabel === 'string' || typeof rawLabel === 'number' ? String(rawLabel).trim() : '';
  const id = typeof rawId === 'string' || typeof rawId === 'number' ? String(rawId).trim() : '';
  if (!label && !id) return null;
  const rawDesc = obj.desc ?? obj.description ?? obj.detail ?? obj.subtitle;
  const desc = typeof rawDesc === 'string' && rawDesc.trim() ? rawDesc.trim() : undefined;
  const recommended =
    obj.recommended === true || obj.is_recommended === true || obj.default === true;
  return {
    id: id || label,
    label: label || id,
    ...(desc ? { desc } : {}),
    ...(recommended ? { recommended: true } : {}),
  };
}

export function parseStructuredOptions(raw: unknown): StructuredOption[] {
  let target: unknown = raw;
  if (typeof target === 'string') {
    const trimmed = target.trim();
    if (!trimmed) return [];
    try {
      target = JSON.parse(trimmed);
    } catch {
      return [];
    }
  }
  if (target && typeof target === 'object' && !Array.isArray(target)) {
    const rec = target as Record<string, unknown>;
    if (Array.isArray(rec.options)) target = rec.options;
    else if (typeof rec.options_json === 'string' && rec.options_json.trim()) {
      return parseStructuredOptions(rec.options_json);
    } else if (rec.payload_json !== undefined && rec.payload_json !== null) {
      const nested = parseStructuredOptions(rec.payload_json);
      if (nested.length > 0) return nested;
    } else if (Array.isArray(rec.questions) && rec.questions.length > 0) {
      const firstQ = rec.questions[0];
      if (firstQ && typeof firstQ === 'object') target = (firstQ as Record<string, unknown>).options;
    }
  }
  if (!Array.isArray(target)) return [];
  const out: StructuredOption[] = [];
  for (let i = 0; i < target.length; i += 1) {
    const norm = normalizeOneStructuredOption(target[i], i);
    if (norm) out.push(norm);
  }
  return out;
}

export function normalizeDecision(raw: Record<string, unknown>, fallbackProjId = 0): TaskDecision {
  const structuredOptions = parseStructuredOptions(
    raw.structuredOptions ?? raw.options ?? raw.options_json,
  );
  const options = structuredOptions.map((o) => o.label);
  const statusStr = String(raw.status ?? 'OPEN').trim().toUpperCase();
  const chosenRaw = raw.chosenOption ?? raw.chosen_option ?? raw.answer_opt ?? raw.opt;
  const noteRaw = raw.answerNote ?? raw.answer_note ?? raw.note;
  const uidRaw = raw.decisionUid ?? raw.decision_uid;
  const todoRaw = raw.m4TodoId ?? raw.m4_todo_id;
  const ctxRaw = raw.contextText ?? raw.context_text ?? raw.context;
  const convRaw = raw.convId ?? raw.conv_id;
  const botRaw = raw.botId ?? raw.bot_id;
  const id = Number(raw.id ?? raw.decision_id ?? 0);
  const rawUidStr = typeof uidRaw === 'string' ? uidRaw.trim() : '';
  const cleanUid = rawUidStr && !/^-?\d+$/.test(rawUidStr)
    ? rawUidStr
    : rawUidStr && Number(rawUidStr) > 0
      ? rawUidStr
      : '';
  const decisionUid = cleanUid || (id > 0 ? String(id) : '');
  return {
    id,
    projId: Number(raw.projId ?? raw.proj_id ?? fallbackProjId ?? 0),
    question: String(raw.question ?? raw.title ?? ''),
    options,
    structuredOptions,
    status: statusStr === 'OPEN' ? 'OPEN' : 'ANSWERED',
    ...(decisionUid ? { decisionUid } : {}),
    ...(todoRaw !== undefined && todoRaw !== null && String(todoRaw).trim()
      ? { m4TodoId: String(todoRaw).trim() }
      : {}),
    ...(convRaw !== undefined && convRaw !== null ? { convId: Number(convRaw) || 0 } : {}),
    ...(botRaw !== undefined && botRaw !== null && Number(botRaw) > 0
      ? { botId: Number(botRaw) }
      : {}),
    ...(typeof ctxRaw === 'string' && ctxRaw.trim() ? { contextText: ctxRaw.trim() } : {}),
    ...(typeof chosenRaw === 'string' && chosenRaw ? { chosenOption: chosenRaw } : {}),
    ...(typeof noteRaw === 'string' && noteRaw ? { answerNote: noteRaw } : {}),
  };
}

function normalizeScheduleStatus(raw: unknown): ScheduleLastStatus {
  const s = String(raw ?? '').trim().toLowerCase();
  if (s === 'ok' || s === 'skipped_busy' || s === 'skipped_paused' || s === 'error') return s;
  return '';
}

export function normalizeSchedule(raw: Record<string, unknown>, fallbackProjId = 0): TaskSchedule {
  const prompt = String(raw.prompt ?? raw.prompt_text ?? raw.name ?? '');
  const name = String(raw.name ?? prompt).slice(0, 64);
  const cronExpr = String(raw.cronExpr ?? raw.cron_expr ?? raw.cron_or_sec ?? raw.expr ?? '');
  const tzRaw = raw.timezone;
  const lastStatus = normalizeScheduleStatus(raw.lastStatus ?? raw.last_status);
  const lastErrRaw = raw.lastError ?? raw.last_error;
  const runCount = Number(raw.runCount ?? raw.run_count ?? 0);
  const skipCount = Number(raw.skipCount ?? raw.skip_count ?? 0);
  return {
    id: Number(raw.id ?? raw.schedule_id ?? 0),
    projId: Number(raw.projId ?? raw.proj_id ?? fallbackProjId ?? 0),
    name,
    cronExpr,
    targetBotId: Number(raw.targetBotId ?? raw.target_bot_id ?? raw.bot_id ?? 0),
    prompt,
    enabled: raw.enabled !== false,
    ...(raw.convId != null || raw.conv_id != null
      ? { convId: Number(raw.convId ?? raw.conv_id ?? 0) || 0 }
      : {}),
    ...(raw.nextRunMs != null || raw.next_run_ms != null
      ? { nextRunMs: Number(raw.nextRunMs ?? raw.next_run_ms ?? 0) || 0 }
      : {}),
    ...(raw.lastRunMs != null || raw.last_run_ms != null
      ? { lastRunMs: Number(raw.lastRunMs ?? raw.last_run_ms ?? 0) || 0 }
      : {}),
    ...(typeof tzRaw === 'string' && tzRaw.trim() ? { timezone: tzRaw.trim() } : {}),
    ...(lastStatus ? { lastStatus } : {}),
    ...(typeof lastErrRaw === 'string' && lastErrRaw.trim() ? { lastError: lastErrRaw.trim() } : {}),
    ...(Number.isFinite(runCount) && runCount > 0 ? { runCount } : {}),
    ...(Number.isFinite(skipCount) && skipCount > 0 ? { skipCount } : {}),
  };
}

export function applyDecisionPushEvent(
  decisions: readonly TaskDecision[],
  ev: string,
  payload: Record<string, unknown>,
): { next: TaskDecision[]; settledRef?: DecisionSettledRef } | null {
  if (ev === 'decision_created') {
    const rawDec =
      payload.decision && typeof payload.decision === 'object'
        ? (payload.decision as Record<string, unknown>)
        : payload;
    const norm = normalizeDecision(rawDec);
    if (!(norm.id > 0 || norm.decisionUid)) return null;
    const idx = decisions.findIndex(
      (d) =>
        (norm.id > 0 && d.id === norm.id) ||
        (norm.decisionUid && d.decisionUid === norm.decisionUid),
    );
    const next = decisions.slice();
    if (idx >= 0) next[idx] = { ...next[idx], ...norm };
    else next.push(norm);
    return { next };
  }
  if (ev === 'decision_answered' || ev === 'decision_expired') {
    const targetId = Number(payload.id ?? payload.decision_id ?? 0);
    const targetUid = String(payload.decision_uid ?? payload.decisionUid ?? '').trim();
    const targetTodoId = String(payload.m4_todo_id ?? payload.m4TodoId ?? '').trim();
    const chosen = String(
      payload.chosen_option ?? payload.chosenOption ?? payload.answer_opt ?? payload.opt ?? '',
    ).trim();
    const note = String(payload.answer_note ?? payload.answerNote ?? payload.note ?? '').trim();
    const matchedItems: TaskDecision[] = [];
    const next = decisions.map((d) => {
      const matched =
        (targetId > 0 && d.id === targetId) ||
        (targetUid.length > 0 && d.decisionUid === targetUid) ||
        (targetTodoId.length > 0 && d.m4TodoId === targetTodoId);
      if (!matched) return d;
      matchedItems.push(d);
      return {
        ...d,
        status: 'ANSWERED' as const,
        ...(chosen ? { chosenOption: chosen } : {}),
        ...(note ? { answerNote: note } : {}),
      };
    });
    return {
      next,
      settledRef: {
        decisionId: targetId > 0 ? targetId : matchedItems[0]?.id,
        decisionUid: targetUid || matchedItems[0]?.decisionUid,
        m4TodoId: targetTodoId || matchedItems[0]?.m4TodoId,
      },
    };
  }
  return null;
}

/**
 * BF-638 P1-3: Partition-merge items for a single project while preserving all other projects.
 */
export function mergeItemsByProjId<T extends { projId: number }>(
  existing: readonly T[],
  incoming: readonly T[],
  projId: number,
): T[] {
  return [...existing.filter((item) => item.projId !== projId), ...incoming];
}

export function mergeTasksPreservingLoadedDone<
  TSum extends { totalCount: number; activeCount: number; doneTotalCount: number; doneReturned: number; hasMoreDone: boolean },
>(
  existingAll: readonly TaskItem[],
  projId: number,
  incomingProjTasks: readonly TaskItem[],
  incomingCompact: boolean,
  compactIds: Set<number>,
  incomingSummary?: TSum,
): { nextTasks: TaskItem[]; nextSummary?: TSum } {
  const incomingIds = new Set(incomingProjTasks.map((t) => t.id));
  const preservedDone = existingAll.filter(
    (t) => t.projId === projId && t.status === 'DONE' && !incomingIds.has(t.id),
  );
  const preservedCompact = new Set(preservedDone.filter((t) => compactIds.has(t.id)).map((t) => t.id));
  for (const t of existingAll) {
    if (t.projId === projId) compactIds.delete(t.id);
  }
  if (incomingCompact) {
    for (const t of incomingProjTasks) compactIds.add(t.id);
  }
  for (const id of preservedCompact) compactIds.add(id);
  const other = existingAll.filter((t) => t.projId !== projId);
  const nextTasks = [...other, ...incomingProjTasks, ...preservedDone];
  if (!incomingSummary || preservedDone.length === 0) {
    return { nextTasks, nextSummary: incomingSummary };
  }
  const doneCount = incomingProjTasks.filter((t) => t.status === 'DONE').length + preservedDone.length;
  const doneReturned = Math.max(incomingSummary.doneReturned, doneCount);
  const doneTotalCount = Math.max(incomingSummary.doneTotalCount, doneReturned);
  return {
    nextTasks,
    nextSummary: {
      ...incomingSummary,
      doneTotalCount,
      doneReturned,
      hasMoreDone: doneReturned < doneTotalCount,
      totalCount: Math.max(incomingSummary.totalCount, incomingSummary.activeCount + doneTotalCount),
    },
  };
}

const DM_NOT_FOUND_CODES = new Set([-100003, -5]);
const STALE_TODO_CODES = new Set<number>([
  BF_ERRORS.BF_SEC_E_TODO_GONE,
  BF_ERRORS.BF_SEC_E_TICKET_USED,
  ...DM_NOT_FOUND_CODES,
]);
const STALE_TODO_NAMES = new Set(['BF_SEC_E_TODO_GONE', 'BF_SEC_E_TICKET_USED', 'DM_NOT_FOUND']);
const STALE_DECISION_CODES = new Set<number>([
  BF_ERRORS.BF_TASK_E_DECISION_CLOSED,
  BF_ERRORS.BF_TASK_E_NOT_FOUND,
  BF_ERRORS.BF_TASK_E_BAD_STATE,
  ...DM_NOT_FOUND_CODES,
]);
const STALE_DECISION_NAMES = new Set([
  'BF_TASK_E_DECISION_CLOSED',
  'BF_TASK_E_NOT_FOUND',
  'BF_TASK_E_BAD_STATE',
  'DM_NOT_FOUND',
]);

/**
 * BF-651: Identifies authoritative terminal/gone RPC errors for stale todo or decision cards.
 * Reads `err.code` and `err.errorName` (never `err.name`, which is always `'RpcError'`).
 */
export function isStaleTodoOrDecisionRpcError(
  err: unknown,
  domain: 'todo' | 'decision',
): boolean {
  if (!err || typeof err !== 'object') return false;
  const rec = err as { code?: unknown; errorName?: unknown };
  const code = typeof rec.code === 'number' && Number.isFinite(rec.code) ? rec.code : 0;
  const errorName = String(rec.errorName ?? '').trim().toUpperCase();
  if (domain === 'todo') {
    return STALE_TODO_CODES.has(code) || (errorName.length > 0 && STALE_TODO_NAMES.has(errorName));
  }
  return STALE_DECISION_CODES.has(code) || (errorName.length > 0 && STALE_DECISION_NAMES.has(errorName));
}

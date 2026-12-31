import { rpcClient } from '../rpc/client';
import { isDmBusyRpcError } from './actions/chat_rpc_actions';
import {
  isStaleTodoOrDecisionRpcError, normalizeDecision, normalizeSchedule, normalizeTask, toBackendTaskStatus,
  type TaskDecision, type TaskItem, type TaskPauseScope, type TaskPauseScopeType, type TaskSchedule,
} from './tasks_normalizers';

export interface TaskThroughputWindow {
  accepted: number, top_level: number, subtask: number,
  rate_per_hour: number, first_pass_pct: number, avg_lead_ms: number,
}
export interface TaskBoardThroughput {
  completed_1h: number, completed_today: number, completed_24h: number, completed_7d: number, rate_per_hour: number,
  first_pass_pct?: number, avg_lead_ms?: number, computed_at_ms?: number,
  windows?: { w1h?: TaskThroughputWindow, today?: TaskThroughputWindow, w24h?: TaskThroughputWindow, w7d?: TaskThroughputWindow },
}
export interface TaskBoardUtilization {
  effective_busy: number, effective_total: number, effective_pct: number,
  total_busy: number, total_bots: number, total_pct: number,
  excluded_roles: string[], excluded_bot_ids: number[], updated_at_ms: number, throughput?: TaskBoardThroughput,
}
export interface TaskUtilizationWhitelistSetResult { ok: boolean, projId: number, utilization?: TaskBoardUtilization, conflict?: boolean }
export interface CreateTaskRpcInput {
  projId: number, title: string, description: string, assigneeBotId?: number | null, upstreamId?: number | null,
  targetDeviceId?: string, batchId?: number | null, stage?: string, acceptCriteria?: string,
}
export type TaskListStatusGroup = 'active' | 'archived';
export interface TaskProjectSummary {
  totalCount: number, activeCount: number, doneTotalCount: number, doneReturned: number,
  hasMoreDone: boolean, countsByStatus: Record<string, number>, archivedCursorMs?: number,
}
export interface TaskListRpcOptions {
  doneLimit?: number, includeDone?: boolean, compact?: boolean, status?: string, statusGroup?: TaskListStatusGroup,
  updatedAfterMs?: number, limit?: number, offset?: number, taskId?: number, assigneeBotId?: number,
}
export interface TaskListRpcResult {
  tasks: TaskItem[], pausedScopes?: Record<string, unknown>[], compact: boolean,
  summary?: TaskProjectSummary, utilization?: TaskBoardUtilization, hasMore?: boolean, totalCount?: number, nextUpdatedAfterMs?: number,
}
interface RawTaskListResponse {
  items?: Record<string, unknown>[], tasks?: Record<string, unknown>[], paused_scopes?: Record<string, unknown>[],
  counts_by_status?: Record<string, unknown>, total_count?: number, active_count?: number, done_total_count?: number,
  done_returned?: number, has_more_done?: boolean, has_more?: boolean, compact?: boolean,
  next_updated_after_ms?: number, next_cursor_ms?: number, utilization?: unknown,
}

type Rec = Record<string, unknown>;
const asRec = (v: unknown): Rec | undefined => (v && typeof v === 'object' && !Array.isArray(v) ? (v as Rec) : undefined);
const pickItems = (res: Rec | null | undefined, altKey: string): Rec[] =>
  (Array.isArray(res?.items) ? (res.items as Rec[]) : Array.isArray(res?.[altKey]) ? (res[altKey] as Rec[]) : []);
const finNum = (v: unknown): number | undefined => (typeof v === 'number' && Number.isFinite(v) ? v : undefined);
const nonNegInt = (v: unknown): number => (Number.isFinite(Number(v)) && Number(v) > 0 ? Math.round(Number(v)) : 0);
const pickFinNum = (r: Rec, keys: readonly string[]): number | undefined =>
  keys.map((k) => r[k]).find((v): v is number => typeof v === 'number' && Number.isFinite(v));
const round1 = (n: number): number => Math.round(Math.max(0, n) * 10) / 10;
const FLAT_TP_KEYS = [
  ['completed_1h', 'done_1h', 'accepted_1h', 'count_1h', 'c1h'],
  ['completed_today', 'done_today', 'accepted_today', 'count_today', 'today'],
  ['completed_24h', 'done_24h', 'accepted_24h', 'count_24h', 'c24h'],
  ['completed_7d', 'done_7d', 'accepted_7d', 'count_7d', 'c7d'],
] as const;

export function formatThroughputRate(rate: number): string {
  const safe = Number.isFinite(rate) && rate > 0 ? round1(rate) : 0;
  return safe === 0 ? '0/h' : `${safe.toFixed(1)}/h`;
}

export function formatLeadDuration(ms: number | undefined): string {
  if (typeof ms !== 'number' || !Number.isFinite(ms) || ms <= 0) return '--';
  if (ms < 60_000) return `${Math.round(ms / 1000)}s`;
  const val = ms < 3_600_000 ? ms / 60_000 : ms / 3_600_000;
  return `${val < 10 ? val.toFixed(1) : Math.round(val)}${ms < 3_600_000 ? 'm' : 'h'}`;
}

const parseTpWin = (v: unknown): TaskThroughputWindow | undefined => {
  const r = asRec(v);
  if (!r || typeof r.accepted !== 'number') return undefined;
  return {
    accepted: nonNegInt(r.accepted), top_level: nonNegInt(r.top_level), subtask: nonNegInt(r.subtask),
    rate_per_hour: round1(finNum(r.rate_per_hour) ?? 0),
    first_pass_pct: Math.min(100, nonNegInt(r.first_pass_pct)), avg_lead_ms: nonNegInt(r.avg_lead_ms),
  };
};

export function normalizeTaskBoardThroughput(raw: unknown): TaskBoardThroughput | undefined {
  const r = asRec(raw);
  if (!r) return undefined;
  const w1h = parseTpWin(r.w1h), wToday = parseTpWin(r.today), w24h = parseTpWin(r.w24h), w7d = parseTpWin(r.w7d);
  if (w1h || wToday || w24h || w7d) {
    const completed_1h = w1h?.accepted ?? 0, completed_today = wToday?.accepted ?? 0;
    const completed_24h = w24h?.accepted ?? 0, completed_7d = w7d?.accepted ?? 0;
    const pickWin = (completed_today > 0 ? wToday : completed_1h > 0 ? w1h : completed_24h > 0 ? w24h : completed_7d > 0 ? w7d : wToday ?? w1h ?? w24h ?? w7d);
    const hasAny = completed_1h + completed_today + completed_24h + completed_7d > 0;
    const computed_at_ms = finNum(r.computed_at_ms);
    return {
      completed_1h, completed_today, completed_24h, completed_7d,
      rate_per_hour: wToday ? wToday.rate_per_hour : (pickWin?.rate_per_hour ?? 0),
      ...(hasAny && pickWin ? { first_pass_pct: pickWin.first_pass_pct } : {}),
      ...(hasAny && pickWin && pickWin.avg_lead_ms > 0 ? { avg_lead_ms: pickWin.avg_lead_ms } : {}),
      ...(computed_at_ms && computed_at_ms > 0 ? { computed_at_ms: Math.round(computed_at_ms) } : {}),
      windows: { ...(w1h ? { w1h } : {}), ...(wToday ? { today: wToday } : {}), ...(w24h ? { w24h } : {}), ...(w7d ? { w7d } : {}) },
    };
  }
  const [c1h, cToday, c24h, c7d] = FLAT_TP_KEYS.map((ks) => pickFinNum(r, ks));
  const rawRate = pickFinNum(r, ['rate_per_hour', 'tasks_per_hour', 'hourly_rate']);
  const rawFpPct = pickFinNum(r, ['first_pass_pct']), rawFpRate = pickFinNum(r, ['first_pass_rate']);
  const rawLead = pickFinNum(r, ['avg_lead_ms', 'median_lead_ms']);
  if ([c1h, cToday, c24h, c7d, rawRate, rawFpPct, rawFpRate].every((v) => v === undefined)) return undefined;
  const completed_1h = nonNegInt(c1h ?? 0), completed_today = nonNegInt(cToday ?? 0);
  const completed_24h = nonNegInt(c24h ?? 0), completed_7d = nonNegInt(c7d ?? 0);
  const rawFp = rawFpPct ?? (rawFpRate !== undefined ? (rawFpRate > 0 && rawFpRate <= 1 ? rawFpRate * 100 : rawFpRate) : undefined);
  return {
    completed_1h, completed_today, completed_24h, completed_7d,
    rate_per_hour: round1(rawRate ?? (c1h !== undefined ? completed_1h : completed_24h / 24)),
    ...(rawFp !== undefined ? { first_pass_pct: Math.min(100, Math.max(0, Math.round(rawFp))) } : {}),
    ...(rawLead !== undefined && rawLead > 0 ? { avg_lead_ms: Math.round(rawLead) } : {}),
  };
}

export function normalizeTaskBoardUtilization(raw: unknown): TaskBoardUtilization | undefined {
  const r = asRec(raw);
  if (!r || (typeof r.total_bots !== 'number' && typeof r.effective_total !== 'number')) return undefined;
  const throughput = normalizeTaskBoardThroughput(r.throughput ?? r.task_throughput ?? r);
  return {
    effective_busy: nonNegInt(r.effective_busy), effective_total: nonNegInt(r.effective_total),
    effective_pct: Math.min(100, nonNegInt(r.effective_pct)), total_busy: nonNegInt(r.total_busy),
    total_bots: nonNegInt(r.total_bots), total_pct: Math.min(100, nonNegInt(r.total_pct)),
    excluded_roles: Array.isArray(r.excluded_roles) ? Array.from(new Set(r.excluded_roles.map((v) => String(v ?? '').trim()).filter(Boolean))) : [],
    excluded_bot_ids: Array.isArray(r.excluded_bot_ids) ? Array.from(new Set(r.excluded_bot_ids.map((v) => Number(v)).filter((id) => Number.isInteger(id) && id > 0))) : [],
    updated_at_ms: nonNegInt(r.updated_at_ms), ...(throughput ? { throughput } : {}),
  };
}

const eachPosProjEntry = (raw: unknown, fn: (pid: number, val: unknown) => void): void => {
  const rec = asRec(raw);
  if (!rec) return;
  for (const [k, v] of Object.entries(rec)) {
    const pid = Number(k);
    if (Number.isInteger(pid) && pid > 0) fn(pid, v);
  }
};

export function parseUtilizationByProjSnapshot(snap: Rec | null | undefined): Record<number, TaskBoardUtilization> {
  const out: Record<number, TaskBoardUtilization> = {};
  if (!asRec(snap)) return out;
  eachPosProjEntry(snap?.utilization_by_proj, (pid, v) => {
    const util = normalizeTaskBoardUtilization(v);
    if (util) out[pid] = util;
  });
  eachPosProjEntry(snap?.throughput_by_proj, (pid, v) => {
    const tp = normalizeTaskBoardThroughput(v);
    if (tp && out[pid] && !out[pid].throughput) out[pid] = { ...out[pid], throughput: tp };
  });
  const topPid = Number(snap?.proj_id ?? snap?.projId ?? 0), topUtil = normalizeTaskBoardUtilization(snap?.utilization);
  if (Number.isInteger(topPid) && topPid > 0 && topUtil) {
    const topTp = topUtil.throughput ?? normalizeTaskBoardThroughput(snap?.throughput);
    out[topPid] = topTp ? { ...topUtil, throughput: topTp } : topUtil;
  }
  return out;
}

export async function setTaskUtilizationWhitelistRpc(input: {
  projId: number, excludedRoles: readonly string[], excludedBotIds: readonly number[], expectedUpdatedAtMs?: number,
}): Promise<TaskUtilizationWhitelistSetResult> {
  try {
    const res = await rpcClient.call<{ ok?: boolean, proj_id?: number, utilization?: unknown }>('task.utilization.whitelist.set', {
      proj_id: input.projId,
      excluded_roles: Array.from(new Set(input.excludedRoles.map((r) => r.trim()).filter(Boolean))),
      excluded_bot_ids: Array.from(new Set(input.excludedBotIds.filter((id) => Number.isInteger(id) && id > 0))),
      ...(input.expectedUpdatedAtMs && input.expectedUpdatedAtMs > 0 ? { expected_updated_at_ms: input.expectedUpdatedAtMs } : {}),
    });
    return { ok: res?.ok !== false, projId: input.projId, utilization: normalizeTaskBoardUtilization(res?.utilization) };
  } catch (err) {
    if (isDmBusyRpcError(err)) return { ok: false, projId: input.projId, conflict: true };
    throw err;
  }
}

export async function runBoundedProjPool(
  projIds: readonly number[], maxConcurrency: number, isCurrent: () => boolean, runForProject: (projId: number) => Promise<void>,
): Promise<void> {
  const uniqueIds = Array.from(new Set(projIds.filter((id) => Number.isFinite(id) && id > 0)));
  if (uniqueIds.length === 0) return;
  let cursor = 0;
  const worker = async (): Promise<void> => {
    while (cursor < uniqueIds.length && isCurrent()) {
      const pid = uniqueIds[cursor++]!;
      await runForProject(pid).catch(() => undefined);
    }
  };
  await Promise.all(Array.from({ length: Math.min(maxConcurrency, uniqueIds.length) }, worker));
}

export function buildTaskListParams(projId: number, opts?: TaskListRpcOptions): Rec {
  if (opts?.taskId !== undefined && opts.taskId > 0) return { proj_id: projId, task_id: opts.taskId, compact: opts.compact ?? false };
  const assignee = opts?.assigneeBotId !== undefined && opts.assigneeBotId > 0 ? { assignee_bot_id: opts.assigneeBotId } : {};
  if (opts?.status !== undefined || opts?.statusGroup !== undefined || opts?.updatedAfterMs !== undefined || opts?.limit !== undefined || opts?.offset !== undefined) {
    return {
      proj_id: projId, ...assignee, ...(opts?.status ? { status: opts.status } : {}), ...(opts?.statusGroup ? { status_group: opts.statusGroup } : {}),
      ...(opts?.updatedAfterMs && opts.updatedAfterMs > 0 ? { updated_after_ms: opts.updatedAfterMs } : {}),
      ...(opts?.limit !== undefined ? { limit: opts.limit } : {}), ...(opts?.offset !== undefined ? { offset: opts.offset } : {}),
      ...(opts?.compact !== undefined ? { compact: opts.compact } : {}),
    };
  }
  return opts?.includeDone === false
    ? { proj_id: projId, ...assignee, include_done: false, compact: opts.compact ?? true }
    : { proj_id: projId, ...assignee, done_limit: opts?.doneLimit ?? 20, compact: opts?.compact ?? true };
}

function parseTaskListResponse(projId: number, res: RawTaskListResponse | null | undefined): TaskListRpcResult {
  const tasks = pickItems(res as Rec | null | undefined, 'tasks').map((raw) => normalizeTask(raw, projId));
  const countsByStatus: Record<string, number> = {};
  const rawCounts = asRec(res?.counts_by_status);
  if (rawCounts) {
    for (const [k, v] of Object.entries(rawCounts)) {
      const n = Number(v);
      if (Number.isFinite(n) && n >= 0) countsByStatus[k] = n;
    }
  }
  let summary: TaskProjectSummary | undefined;
  if (rawCounts || typeof res?.done_total_count === 'number' || typeof res?.active_count === 'number' || typeof res?.has_more_done === 'boolean') {
    const localDone = tasks.filter((t) => t.status === 'DONE').length;
    const doneReturned = finNum(res?.done_returned) ?? localDone;
    const doneTotalCount = finNum(res?.done_total_count) ?? (countsByStatus.done ?? countsByStatus.ACCEPTED ?? countsByStatus.DONE ?? localDone);
    const activeCount = finNum(res?.active_count) ?? (tasks.length - localDone);
    summary = {
      totalCount: finNum(res?.total_count) ?? (activeCount + doneTotalCount), activeCount, doneTotalCount, doneReturned,
      hasMoreDone: typeof res?.has_more_done === 'boolean' ? res.has_more_done : doneReturned < doneTotalCount, countsByStatus,
    };
  }
  const rawCursor = finNum(res?.next_updated_after_ms ?? res?.next_cursor_ms);
  const rawUtil = normalizeTaskBoardUtilization(res?.utilization);
  const topTp = normalizeTaskBoardThroughput((res as Rec | null | undefined)?.throughput);
  const utilization = rawUtil && !rawUtil.throughput && topTp ? { ...rawUtil, throughput: topTp } : rawUtil;
  return {
    tasks, pausedScopes: res?.paused_scopes, compact: res?.compact === true, summary,
    ...(utilization ? { utilization } : {}), hasMore: typeof res?.has_more === 'boolean' ? res.has_more : undefined,
    totalCount: finNum(res?.total_count), ...(rawCursor && rawCursor > 0 ? { nextUpdatedAfterMs: rawCursor } : {}),
  };
}

export const fetchProjectTaskListRpc = async (projId: number, opts: TaskListRpcOptions = { includeDone: false, compact: true }): Promise<TaskListRpcResult> =>
  parseTaskListResponse(projId, await rpcClient.call<RawTaskListResponse>('task.list', buildTaskListParams(projId, opts)));

export async function fetchTaskDetailRpc(projId: number, taskId: number): Promise<TaskItem | null> {
  const parsed = parseTaskListResponse(projId, await rpcClient.call<RawTaskListResponse>('task.list', buildTaskListParams(projId, { taskId, compact: false })));
  return parsed.tasks.find((t) => t.id === taskId) ?? parsed.tasks[0] ?? null;
}

export async function fetchProjectDecisionListRpc(projId: number): Promise<TaskDecision[] | null> {
  const res = await rpcClient.call<{ items?: Rec[], decisions?: Rec[] }>('task.decision.list', { proj_id: projId });
  return Array.isArray(res?.items) || Array.isArray(res?.decisions) ? pickItems(res, 'decisions').map((raw) => normalizeDecision(raw, projId)) : null;
}

export async function fetchProjectTasksBundleRpc(projId: number, opts?: { doneLimit?: number, compact?: boolean, skipDecisions?: boolean }) {
  const [tRes, dRes, sRes] = await Promise.all([
    rpcClient.call<RawTaskListResponse>('task.list', buildTaskListParams(projId, { doneLimit: opts?.doneLimit ?? 20, compact: opts?.compact ?? true })),
    opts?.skipDecisions ? Promise.resolve(null) : rpcClient.call<{ items?: Rec[], decisions?: Rec[] }>('task.decision.list', { proj_id: projId }),
    rpcClient.call<{ items?: Rec[], schedules?: Rec[] }>('task.schedule.list', { proj_id: projId }),
  ]);
  const parsed = parseTaskListResponse(projId, tRes);
  return {
    tasks: parsed.tasks, pausedScopes: parsed.pausedScopes, compact: parsed.compact, summary: parsed.summary,
    ...(parsed.utilization ? { utilization: parsed.utilization } : {}),
    ...(dRes ? { decisions: pickItems(dRes, 'decisions').map((raw) => normalizeDecision(raw, projId)) } : {}),
    schedules: pickItems(sRes, 'schedules').map((raw) => normalizeSchedule(raw, projId)),
  };
}

export async function createTaskRpc(input: CreateTaskRpcInput, botId: number): Promise<TaskItem> {
  const res = await rpcClient.call<Rec>('task.create', {
    proj_id: input.projId, bot_id: botId, assignee_bot_id: botId, title: input.title.trim(), desc: input.description, description: input.description,
    upstream_id: input.upstreamId ?? 0, ...(input.batchId ? { batch_id: input.batchId } : {}), ...(input.stage ? { stage: input.stage } : {}),
    ...(input.acceptCriteria ? { accept_criteria: input.acceptCriteria } : {}), ...(input.targetDeviceId ? { target_device_id: input.targetDeviceId } : {}),
  });
  return normalizeTask({ ...res, id: res.id ?? Date.now(), proj_id: res.proj_id ?? input.projId, title: res.title ?? input.title.trim(), desc: res.desc ?? res.description ?? input.description, stage: res.stage ?? res.stage_name ?? input.stage, accept_criteria: res.accept_criteria ?? input.acceptCriteria, bot_id: res.bot_id ?? res.assignee_bot_id ?? botId, upstream_id: res.upstream_id ?? input.upstreamId ?? 0, target_device_id: res.target_device_id ?? input.targetDeviceId, batch_id: res.batch_id ?? input.batchId ?? 0 }, input.projId);
}

export async function updateTaskRpc(taskId: number, patch: Partial<TaskItem>): Promise<void> {
  await rpcClient.call('task.update', { id: taskId, task_id: taskId, ...(patch.title !== undefined ? { title: patch.title } : {}), ...(patch.description !== undefined ? { desc: patch.description, description: patch.description } : {}), ...(patch.stage !== undefined ? { stage: patch.stage } : {}), ...(patch.status !== undefined ? { status: toBackendTaskStatus(patch.status) } : {}), ...(patch.assigneeBotId !== undefined ? { bot_id: patch.assigneeBotId ?? 0, assignee_bot_id: patch.assigneeBotId } : {}), ...(patch.upstreamId !== undefined ? { upstream_id: patch.upstreamId ?? 0 } : {}), ...(patch.targetDeviceId !== undefined ? { target_device_id: patch.targetDeviceId } : {}) });
}

export const submitTaskRpc = async (taskId: number, note = ''): Promise<void> => { await rpcClient.call('task.submit', { id: taskId, task_id: taskId, note }); };
export const acceptTaskRpc = async (taskId: number): Promise<void> => { await rpcClient.call('task.accept', { id: taskId, task_id: taskId }); };
export const rejectTaskRpc = async (taskId: number, reason: string): Promise<void> => { await rpcClient.call('task.reject', { id: taskId, task_id: taskId, reason }); };
export const deleteScheduleRpc = async (scheduleId: number): Promise<void> => { await rpcClient.call('task.schedule.delete', { id: scheduleId, schedule_id: scheduleId }); };

export async function pauseScopeRpc(normType: TaskPauseScopeType, scopeId: number | string, resolvedProjId: number, reason?: string): Promise<TaskPauseScope> {
  await rpcClient.call('task.pause', { proj_id: resolvedProjId, scope: normType, scope_type: normType, scope_id: String(scopeId), ...(reason ? { reason } : {}) });
  return { scopeType: normType, scopeId, ...(resolvedProjId > 0 ? { projId: resolvedProjId } : {}), paused: true, ...(reason ? { reason } : {}), pausedMs: Date.now() };
}
export const resumeScopeRpc = async (normType: TaskPauseScopeType, scopeId: number | string, resolvedProjId: number): Promise<void> => {
  await rpcClient.call('task.resume', { proj_id: resolvedProjId, scope: normType, scope_type: normType, scope_id: String(scopeId) });
};
export const createParallelBatchRpc = async (projId: number, title: string, mapped: Array<{ title: string, bot_id: number, assignee_bot_id: number | null }>): Promise<void> => {
  await rpcClient.call('task.batch.create', { proj_id: projId, title: title.trim(), tasks: mapped, items: mapped });
};
export async function createDecisionRpc(projId: number, question: string, options: string[]): Promise<TaskDecision> {
  const q = question.trim();
  const res = await rpcClient.call<Rec>('task.decision.create', { proj_id: projId, title: q, question: q, options, options_json: JSON.stringify(options) });
  return normalizeDecision({ ...res, proj_id: res.proj_id ?? projId, question: res.question ?? res.title ?? q, options: res.options ?? options }, projId);
}
export async function answerDecisionRpc(uid: string, targetId: number | undefined, chosenOption: string, answerNote: string): Promise<'ANSWERED' | 'CLOSED'> {
  try {
    await rpcClient.call('task.decision.answer', {
      decision_uid: uid, ...(targetId && targetId > 0 ? { id: targetId, decision_id: targetId } : {}),
      opt: chosenOption, chosen_option: chosenOption, note: answerNote, answer_note: answerNote,
    });
    return 'ANSWERED';
  } catch (err) {
    if (!isStaleTodoOrDecisionRpcError(err, 'decision')) throw err;
    return 'CLOSED';
  }
}
export async function upsertScheduleRpc(input: Omit<TaskSchedule, 'id'> & { id?: number }): Promise<TaskSchedule> {
  const res = await rpcClient.call<Rec>('task.schedule.upsert', { id: input.id ?? 0, proj_id: input.projId, name: input.name, expr: input.cronExpr, cron_expr: input.cronExpr, timezone: input.timezone ?? '', bot_id: input.targetBotId, target_bot_id: input.targetBotId, prompt: input.prompt, enabled: input.enabled });
  return normalizeSchedule({ ...res, id: res.id ?? input.id ?? Date.now(), proj_id: res.proj_id ?? input.projId, name: res.name ?? input.name, cron_expr: res.cron_expr ?? res.cron_or_sec ?? res.expr ?? input.cronExpr, timezone: res.timezone ?? input.timezone ?? '', bot_id: res.bot_id ?? res.target_bot_id ?? input.targetBotId, prompt: res.prompt ?? res.prompt_text ?? input.prompt, enabled: res.enabled !== undefined ? res.enabled : input.enabled }, input.projId);
}
export function mergeLoadMoreDonePage(
  existingTasks: readonly TaskItem[], projId: number, res: TaskListRpcResult, prevSummary: TaskProjectSummary | undefined,
): { nextTasks: TaskItem[], addedIds: number[], nextSummary: TaskProjectSummary } {
  const existingIds = new Set(existingTasks.map((t) => t.id));
  const additions = res.tasks.filter((t) => !existingIds.has(t.id));
  const nextTasks = additions.length > 0 ? [...existingTasks, ...additions] : [...existingTasks];
  const doneReturned = nextTasks.filter((t) => t.projId === projId && t.status === 'DONE').length;
  const doneTotalCount = Math.max(prevSummary?.doneTotalCount ?? 0, res.totalCount ?? 0, doneReturned);
  const hasMoreDone = typeof res.hasMore === 'boolean' ? res.hasMore : doneReturned < doneTotalCount;
  const archivedCursorMs = res.nextUpdatedAfterMs ?? prevSummary?.archivedCursorMs;
  const activeCount = prevSummary ? prevSummary.activeCount : nextTasks.filter((t) => t.projId === projId && t.status !== 'DONE').length;
  const nextSummary: TaskProjectSummary = prevSummary
    ? { ...prevSummary, doneReturned, doneTotalCount, hasMoreDone, ...(archivedCursorMs !== undefined ? { archivedCursorMs } : {}) }
    : { totalCount: activeCount + doneTotalCount, activeCount, doneTotalCount, doneReturned, hasMoreDone, countsByStatus: {}, ...(archivedCursorMs !== undefined ? { archivedCursorMs } : {}) };
  return { nextTasks, addedIds: additions.map((t) => t.id), nextSummary };
}

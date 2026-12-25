import { rpcClient } from '../rpc/client';
import {
  isStaleTodoOrDecisionRpcError,
  normalizeDecision,
  normalizeSchedule,
  normalizeTask,
  toBackendTaskStatus,
  type TaskDecision,
  type TaskItem,
  type TaskPauseScope,
  type TaskPauseScopeType,
  type TaskSchedule,
} from './tasks_normalizers';

export interface CreateTaskRpcInput {
  projId: number;
  title: string;
  description: string;
  assigneeBotId?: number | null;
  upstreamId?: number | null;
  targetDeviceId?: string;
  batchId?: number | null;
  stage?: string;
  acceptCriteria?: string;
}

export async function runBoundedProjPool(
  projIds: readonly number[],
  maxConcurrency: number,
  isCurrent: () => boolean,
  runForProject: (projId: number) => Promise<void>,
): Promise<void> {
  const uniqueIds = Array.from(new Set(projIds.filter((id) => Number.isFinite(id) && id > 0)));
  if (uniqueIds.length === 0) return;
  let cursor = 0;
  const worker = async (): Promise<void> => {
    while (cursor < uniqueIds.length) {
      if (!isCurrent()) return;
      const pid = uniqueIds[cursor]!;
      cursor += 1;
      try {
        await runForProject(pid);
      } catch {
        // Non-fatal: continue refreshing remaining projects
      }
    }
  };
  await Promise.all(Array.from({ length: Math.min(maxConcurrency, uniqueIds.length) }, () => worker()));
}

function pickItems(res: Record<string, unknown> | null | undefined, fallbackKey: string): Record<string, unknown>[] {
  if (Array.isArray(res?.items)) return res.items as Record<string, unknown>[];
  const alt = res?.[fallbackKey];
  return Array.isArray(alt) ? (alt as Record<string, unknown>[]) : [];
}

export interface TaskProjectSummary {
  totalCount: number;
  activeCount: number;
  doneTotalCount: number;
  doneReturned: number;
  hasMoreDone: boolean;
  countsByStatus: Record<string, number>;
}

export interface TaskListRpcOptions {
  doneLimit?: number;
  includeDone?: boolean;
  compact?: boolean;
  status?: string;
  limit?: number;
  offset?: number;
  taskId?: number;
  assigneeBotId?: number;
}

export interface TaskListRpcResult {
  tasks: TaskItem[];
  pausedScopes?: Record<string, unknown>[];
  compact: boolean;
  summary?: TaskProjectSummary;
  hasMore?: boolean;
  totalCount?: number;
}

interface RawTaskListResponse {
  items?: Record<string, unknown>[];
  tasks?: Record<string, unknown>[];
  paused_scopes?: Record<string, unknown>[];
  counts_by_status?: Record<string, unknown>;
  total_count?: number;
  active_count?: number;
  done_total_count?: number;
  done_returned?: number;
  has_more_done?: boolean;
  has_more?: boolean;
  compact?: boolean;
}

export function buildTaskListParams(projId: number, opts?: TaskListRpcOptions): Record<string, unknown> {
  if (opts?.taskId !== undefined && opts.taskId > 0) {
    return {
      proj_id: projId,
      task_id: opts.taskId,
      compact: opts.compact ?? false,
    };
  }
  const assignee =
    opts?.assigneeBotId !== undefined && opts.assigneeBotId > 0
      ? { assignee_bot_id: opts.assigneeBotId }
      : {};
  const isFlatMode =
    opts?.status !== undefined || opts?.limit !== undefined || opts?.offset !== undefined;
  if (isFlatMode) {
    const params: Record<string, unknown> = { proj_id: projId, ...assignee };
    if (opts?.status) params.status = opts.status;
    if (opts?.limit !== undefined) params.limit = opts.limit;
    if (opts?.offset !== undefined) params.offset = opts.offset;
    if (opts?.compact !== undefined) params.compact = opts.compact;
    return params;
  }
  if (opts?.includeDone === false) {
    return {
      proj_id: projId,
      ...assignee,
      include_done: false,
      compact: opts.compact ?? true,
    };
  }
  return {
    proj_id: projId,
    ...assignee,
    done_limit: opts?.doneLimit ?? 20,
    compact: opts?.compact ?? true,
  };
}

function parseTaskListResponse(
  projId: number,
  res: RawTaskListResponse | null | undefined,
): TaskListRpcResult {
  const tasks = pickItems(res as Record<string, unknown> | null | undefined, 'tasks').map((raw) =>
    normalizeTask(raw, projId),
  );
  const compact = res?.compact === true;
  const countsByStatus: Record<string, number> = {};
  const rawCounts =
    res?.counts_by_status && typeof res.counts_by_status === 'object'
      ? res.counts_by_status
      : null;
  if (rawCounts) {
    for (const [k, v] of Object.entries(rawCounts)) {
      const n = Number(v);
      if (Number.isFinite(n) && n >= 0) countsByStatus[k] = n;
    }
  }
  const hasBoardSummary =
    rawCounts !== null ||
    typeof res?.done_total_count === 'number' ||
    typeof res?.active_count === 'number' ||
    typeof res?.has_more_done === 'boolean';
  let summary: TaskProjectSummary | undefined;
  if (hasBoardSummary) {
    const localDone = tasks.filter((t) => t.status === 'DONE').length;
    const localActive = tasks.length - localDone;
    const doneReturned =
      typeof res?.done_returned === 'number' && Number.isFinite(res.done_returned)
        ? res.done_returned
        : localDone;
    const doneTotalCount =
      typeof res?.done_total_count === 'number' && Number.isFinite(res.done_total_count)
        ? res.done_total_count
        : (countsByStatus.done ?? countsByStatus.ACCEPTED ?? countsByStatus.DONE ?? localDone);
    const activeCount =
      typeof res?.active_count === 'number' && Number.isFinite(res.active_count)
        ? res.active_count
        : localActive;
    const totalCount =
      typeof res?.total_count === 'number' && Number.isFinite(res.total_count)
        ? res.total_count
        : activeCount + doneTotalCount;
    const hasMoreDone =
      typeof res?.has_more_done === 'boolean'
        ? res.has_more_done
        : doneReturned < doneTotalCount;
    summary = {
      totalCount,
      activeCount,
      doneTotalCount,
      doneReturned,
      hasMoreDone,
      countsByStatus,
    };
  }
  return {
    tasks,
    pausedScopes: res?.paused_scopes,
    compact,
    summary,
    hasMore: typeof res?.has_more === 'boolean' ? res.has_more : undefined,
    totalCount:
      typeof res?.total_count === 'number' && Number.isFinite(res.total_count)
        ? res.total_count
        : undefined,
  };
}

export async function fetchProjectTaskListRpc(
  projId: number,
  opts: TaskListRpcOptions = { includeDone: false, compact: true },
): Promise<TaskListRpcResult> {
  const res = await rpcClient.call<RawTaskListResponse>('task.list', buildTaskListParams(projId, opts));
  return parseTaskListResponse(projId, res);
}

export async function fetchTaskDetailRpc(projId: number, taskId: number): Promise<TaskItem | null> {
  const res = await rpcClient.call<RawTaskListResponse>(
    'task.list',
    buildTaskListParams(projId, { taskId, compact: false }),
  );
  const parsed = parseTaskListResponse(projId, res);
  return parsed.tasks.find((t) => t.id === taskId) ?? parsed.tasks[0] ?? null;
}

export async function fetchProjectDecisionListRpc(projId: number): Promise<TaskDecision[] | null> {
  const res = await rpcClient.call<{
    items?: Record<string, unknown>[];
    decisions?: Record<string, unknown>[];
  }>('task.decision.list', { proj_id: projId });
  if (!Array.isArray(res?.items) && !Array.isArray(res?.decisions)) return null;
  return pickItems(res, 'decisions').map((raw) => normalizeDecision(raw, projId));
}

export async function fetchProjectTasksBundleRpc(
  projId: number,
  opts?: { doneLimit?: number; compact?: boolean; skipDecisions?: boolean },
): Promise<{
  tasks: TaskItem[];
  pausedScopes?: Record<string, unknown>[];
  compact: boolean;
  summary?: TaskProjectSummary;
  decisions?: TaskDecision[];
  schedules: TaskSchedule[];
}> {
  const [tRes, dRes, sRes] = await Promise.all([
    rpcClient.call<RawTaskListResponse>(
      'task.list',
      buildTaskListParams(projId, { doneLimit: opts?.doneLimit ?? 20, compact: opts?.compact ?? true }),
    ),
    opts?.skipDecisions
      ? Promise.resolve(null)
      : rpcClient.call<{ items?: Record<string, unknown>[]; decisions?: Record<string, unknown>[] }>('task.decision.list', { proj_id: projId }),
    rpcClient.call<{ items?: Record<string, unknown>[]; schedules?: Record<string, unknown>[] }>('task.schedule.list', { proj_id: projId }),
  ]);
  const parsed = parseTaskListResponse(projId, tRes);
  return {
    tasks: parsed.tasks,
    pausedScopes: parsed.pausedScopes,
    compact: parsed.compact,
    summary: parsed.summary,
    ...(dRes ? { decisions: pickItems(dRes, 'decisions').map((raw) => normalizeDecision(raw, projId)) } : {}),
    schedules: pickItems(sRes, 'schedules').map((raw) => normalizeSchedule(raw, projId)),
  };
}

export async function createTaskRpc(input: CreateTaskRpcInput, botId: number): Promise<TaskItem> {
  const params: Record<string, unknown> = {
    proj_id: input.projId, bot_id: botId, assignee_bot_id: botId,
    title: input.title.trim(), desc: input.description, description: input.description,
    upstream_id: input.upstreamId ?? 0,
  };
  if (input.batchId) params.batch_id = input.batchId;
  if (input.stage) params.stage = input.stage;
  if (input.acceptCriteria) params.accept_criteria = input.acceptCriteria;
  if (input.targetDeviceId) params.target_device_id = input.targetDeviceId;
  const res = await rpcClient.call<Record<string, unknown>>('task.create', params);
  return normalizeTask({
    ...res, id: res.id ?? Date.now(), proj_id: res.proj_id ?? input.projId,
    title: res.title ?? input.title.trim(), desc: res.desc ?? res.description ?? input.description,
    stage: res.stage ?? res.stage_name ?? input.stage, accept_criteria: res.accept_criteria ?? input.acceptCriteria,
    bot_id: res.bot_id ?? res.assignee_bot_id ?? botId, upstream_id: res.upstream_id ?? input.upstreamId ?? 0,
    target_device_id: res.target_device_id ?? input.targetDeviceId, batch_id: res.batch_id ?? input.batchId ?? 0,
  }, input.projId);
}

export async function updateTaskRpc(taskId: number, patch: Partial<TaskItem>): Promise<void> {
  const params: Record<string, unknown> = { id: taskId, task_id: taskId };
  if (patch.title !== undefined) params.title = patch.title;
  if (patch.description !== undefined) { params.desc = patch.description; params.description = patch.description; }
  if (patch.stage !== undefined) params.stage = patch.stage;
  if (patch.status !== undefined) params.status = toBackendTaskStatus(patch.status);
  if (patch.assigneeBotId !== undefined) { params.bot_id = patch.assigneeBotId ?? 0; params.assignee_bot_id = patch.assigneeBotId; }
  if (patch.upstreamId !== undefined) params.upstream_id = patch.upstreamId ?? 0;
  if (patch.targetDeviceId !== undefined) params.target_device_id = patch.targetDeviceId;
  await rpcClient.call('task.update', params);
}

export async function submitTaskRpc(taskId: number, note = ''): Promise<void> {
  await rpcClient.call('task.submit', { id: taskId, task_id: taskId, note });
}

export async function acceptTaskRpc(taskId: number): Promise<void> {
  await rpcClient.call('task.accept', { id: taskId, task_id: taskId });
}

export async function rejectTaskRpc(taskId: number, reason: string): Promise<void> {
  await rpcClient.call('task.reject', { id: taskId, task_id: taskId, reason });
}

export async function pauseScopeRpc(
  normType: TaskPauseScopeType, scopeId: number | string, resolvedProjId: number, reason?: string,
): Promise<TaskPauseScope> {
  await rpcClient.call('task.pause', {
    proj_id: resolvedProjId, scope: normType, scope_type: normType,
    scope_id: String(scopeId), ...(reason ? { reason } : {}),
  });
  return {
    scopeType: normType, scopeId, ...(resolvedProjId > 0 ? { projId: resolvedProjId } : {}),
    paused: true, ...(reason ? { reason } : {}), pausedMs: Date.now(),
  };
}

export async function resumeScopeRpc(
  normType: TaskPauseScopeType, scopeId: number | string, resolvedProjId: number,
): Promise<void> {
  await rpcClient.call('task.resume', {
    proj_id: resolvedProjId, scope: normType, scope_type: normType, scope_id: String(scopeId),
  });
}

export async function createParallelBatchRpc(
  projId: number, title: string, mapped: Array<{ title: string; bot_id: number; assignee_bot_id: number | null }>,
): Promise<void> {
  await rpcClient.call('task.batch.create', { proj_id: projId, title: title.trim(), tasks: mapped, items: mapped });
}

export async function createDecisionRpc(projId: number, question: string, options: string[]): Promise<TaskDecision> {
  const res = await rpcClient.call<Record<string, unknown>>('task.decision.create', {
    proj_id: projId, title: question.trim(), question: question.trim(), options, options_json: JSON.stringify(options),
  });
  return normalizeDecision({
    ...res, proj_id: res.proj_id ?? projId, question: res.question ?? res.title ?? question.trim(), options: res.options ?? options,
  }, projId);
}

export async function answerDecisionRpc(
  uid: string, targetId: number | undefined, chosenOption: string, answerNote: string,
): Promise<'ANSWERED' | 'CLOSED'> {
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
  const res = await rpcClient.call<Record<string, unknown>>('task.schedule.upsert', {
    id: input.id ?? 0, proj_id: input.projId, name: input.name, expr: input.cronExpr, cron_expr: input.cronExpr,
    timezone: input.timezone ?? '', bot_id: input.targetBotId, target_bot_id: input.targetBotId,
    prompt: input.prompt, enabled: input.enabled,
  });
  return normalizeSchedule({
    ...res, id: res.id ?? input.id ?? Date.now(), proj_id: res.proj_id ?? input.projId,
    name: res.name ?? input.name, cron_expr: res.cron_expr ?? res.cron_or_sec ?? res.expr ?? input.cronExpr,
    timezone: res.timezone ?? input.timezone ?? '', bot_id: res.bot_id ?? res.target_bot_id ?? input.targetBotId,
    prompt: res.prompt ?? res.prompt_text ?? input.prompt, enabled: res.enabled !== undefined ? res.enabled : input.enabled,
  }, input.projId);
}

export function mergeLoadMoreDonePage(
  existingTasks: readonly TaskItem[],
  projId: number,
  res: TaskListRpcResult,
  prevSummary: TaskProjectSummary | undefined,
): {
  nextTasks: TaskItem[];
  addedIds: number[];
  nextSummary: TaskProjectSummary;
} {
  const existingIds = new Set(existingTasks.map((t) => t.id));
  const additions: TaskItem[] = [];
  const addedIds: number[] = [];
  for (const task of res.tasks) {
    if (!existingIds.has(task.id)) {
      additions.push(task);
      addedIds.push(task.id);
    }
  }
  const nextTasks = additions.length > 0 ? [...existingTasks, ...additions] : [...existingTasks];
  const nextLoadedDoneCount = nextTasks.filter((t) => t.projId === projId && t.status === 'DONE').length;
  const nextDoneTotalCount = Math.max(
    prevSummary?.doneTotalCount ?? 0,
    res.totalCount ?? 0,
    nextLoadedDoneCount,
  );
  const nextHasMoreDone =
    typeof res.hasMore === 'boolean' ? res.hasMore : nextLoadedDoneCount < nextDoneTotalCount;
  const nextSummary: TaskProjectSummary = prevSummary
    ? {
        ...prevSummary,
        doneReturned: nextLoadedDoneCount,
        doneTotalCount: nextDoneTotalCount,
        hasMoreDone: nextHasMoreDone,
      }
    : {
        totalCount:
          nextTasks.filter((t) => t.projId === projId && t.status !== 'DONE').length +
          nextDoneTotalCount,
        activeCount: nextTasks.filter((t) => t.projId === projId && t.status !== 'DONE').length,
        doneTotalCount: nextDoneTotalCount,
        doneReturned: nextLoadedDoneCount,
        hasMoreDone: nextHasMoreDone,
        countsByStatus: {},
      };
  return { nextTasks, addedIds, nextSummary };
}

export async function deleteScheduleRpc(scheduleId: number): Promise<void> {
  await rpcClient.call('task.schedule.delete', { id: scheduleId, schedule_id: scheduleId });
}

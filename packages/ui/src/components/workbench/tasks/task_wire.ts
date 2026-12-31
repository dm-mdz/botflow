import type { TaskItem, TaskSchedule, TaskStatus } from '../../../bindings/tasks.svelte';

export type WireTaskStatus = 'TODO' | 'DOING' | 'REVIEW' | 'ACCEPTED' | 'BLOCKED' | 'CANCELLED';

export interface RawTaskItem {
  id: number; proj_id: number; stage_name: string; title: string; description: string;
  accept_criteria: string; assignee_bot_id: number; creator_bot_id: number; upstream_id: number;
  target_device?: string; resource_req?: string; status: WireTaskStatus;
  reject_count: number; created_ms: number; updated_ms: number;
}
export interface RawDecisionItem {
  id: number; proj_id: number; task_id: number; bot_id: number; kind: string; title: string;
  options_json: string; recommend_opt: string; expire_ms: number;
  status: 'OPEN' | 'RESOLVED' | string; answer_opt: string; created_ms: number;
}
export interface RawScheduleItem {
  id: number; proj_id: number; bot_id: number; conv_id: number; cron_or_sec: string;
  prompt_text: string; enabled: boolean; next_run_ms: number; timezone?: string;
  last_run_ms?: number; last_status?: string; last_error?: string; run_count?: number; skip_count?: number;
}

const WIRE_STATUS_MAP: Readonly<Record<TaskStatus, WireTaskStatus>> = {
  OPEN: 'TODO', IN_PROGRESS: 'DOING', REVIEW: 'REVIEW', DONE: 'ACCEPTED', BLOCKED: 'BLOCKED', REJECTED: 'CANCELLED',
};

export const toWireTaskStatus = (status: TaskStatus): WireTaskStatus => WIRE_STATUS_MAP[status] ?? 'TODO';

export function taskItemToWire(item: TaskItem): RawTaskItem {
  return {
    id: item.id, proj_id: item.projId, stage_name: item.stage || '通用', title: item.title,
    description: item.description, accept_criteria: item.acceptCriteria || '',
    assignee_bot_id: item.assigneeBotId ?? 0, creator_bot_id: 0, upstream_id: item.upstreamId ?? 0,
    target_device: item.targetDeviceId, status: toWireTaskStatus(item.status),
    reject_count: 0, created_ms: item.updatedAtMs, updated_ms: item.updatedAtMs,
  };
}

export function scheduleItemToWire(item: TaskSchedule): RawScheduleItem {
  return {
    id: item.id, proj_id: item.projId, bot_id: item.targetBotId, conv_id: item.convId ?? 0,
    cron_or_sec: item.cronExpr, prompt_text: item.prompt || item.name, enabled: item.enabled,
    next_run_ms: item.nextRunMs ?? 0,
    ...(item.timezone ? { timezone: item.timezone } : {}),
    ...(item.lastRunMs ? { last_run_ms: item.lastRunMs } : {}),
    ...(item.lastStatus ? { last_status: item.lastStatus } : {}),
    ...(item.lastError ? { last_error: item.lastError } : {}),
    ...(item.runCount ? { run_count: item.runCount } : {}),
    ...(item.skipCount ? { skip_count: item.skipCount } : {}),
  };
}

const TASK_TIME_FMT = new Intl.DateTimeFormat('zh-CN', { month: '2-digit', day: '2-digit', hour: '2-digit', minute: '2-digit' });
export const formatMsTime = (ms: number): string => (!Number.isFinite(ms) || ms <= 0 ? '—' : TASK_TIME_FMT.format(ms));

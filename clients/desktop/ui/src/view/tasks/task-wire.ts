import type { TaskDecision, TaskItem, TaskSchedule, TaskStatus } from '../../stores/tasks.svelte';

export type WireTaskStatus = 'TODO' | 'DOING' | 'REVIEW' | 'ACCEPTED' | 'BLOCKED' | 'CANCELLED';
export type TaskFilterKey = 'ALL' | 'TODO' | 'DOING' | 'REVIEW' | 'ACCEPTED';

export interface RawTaskItem {
  id: number;
  proj_id: number;
  stage_name: string;
  title: string;
  description: string;
  accept_criteria: string;
  assignee_bot_id: number;
  creator_bot_id: number;
  upstream_id: number;
  target_device?: string;
  resource_req?: string;
  status: WireTaskStatus;
  reject_count: number;
  created_ms: number;
  updated_ms: number;
}

export interface RawDecisionItem {
  id: number;
  proj_id: number;
  task_id: number;
  bot_id: number;
  kind: string;
  title: string;
  options_json: string;
  recommend_opt: string;
  expire_ms: number;
  status: 'OPEN' | 'RESOLVED' | string;
  answer_opt: string;
  created_ms: number;
}

export interface RawScheduleItem {
  id: number;
  proj_id: number;
  bot_id: number;
  conv_id: number;
  cron_or_sec: string;
  prompt_text: string;
  enabled: boolean;
  next_run_ms: number;
  timezone?: string;
  last_run_ms?: number;
  last_status?: string;
  last_error?: string;
  run_count?: number;
  skip_count?: number;
}

export const TASK_STEPS = ['待开始', '进行中', '待验收', '已接收'] as const;

export const TASK_FILTERS: ReadonlyArray<[TaskFilterKey, string, string]> = [
  ['ALL', '全部', ''],
  ['TODO', '待开始', 'todo'],
  ['DOING', '进行中', 'running'],
  ['REVIEW', '待验收', 'review'],
  ['ACCEPTED', '已接收', 'accepted'],
];

export function toWireTaskStatus(status: TaskStatus): WireTaskStatus {
  switch (status) {
    case 'IN_PROGRESS':
      return 'DOING';
    case 'REVIEW':
      return 'REVIEW';
    case 'DONE':
      return 'ACCEPTED';
    case 'BLOCKED':
      return 'BLOCKED';
    case 'REJECTED':
      return 'CANCELLED';
    default:
      return 'TODO';
  }
}

export function taskItemToWire(item: TaskItem): RawTaskItem {
  return {
    id: item.id,
    proj_id: item.projId,
    stage_name: item.stage || '通用',
    title: item.title,
    description: item.description,
    accept_criteria: item.acceptCriteria || '',
    assignee_bot_id: item.assigneeBotId ?? 0,
    creator_bot_id: 0,
    upstream_id: item.upstreamId ?? 0,
    target_device: item.targetDeviceId,
    status: toWireTaskStatus(item.status),
    reject_count: 0,
    created_ms: item.updatedAtMs,
    updated_ms: item.updatedAtMs,
  };
}

export function scheduleItemToWire(item: TaskSchedule): RawScheduleItem {
  return {
    id: item.id,
    proj_id: item.projId,
    bot_id: item.targetBotId,
    conv_id: item.convId ?? 0,
    cron_or_sec: item.cronExpr,
    prompt_text: item.prompt || item.name,
    enabled: item.enabled,
    next_run_ms: item.nextRunMs ?? 0,
    ...(item.timezone ? { timezone: item.timezone } : {}),
    ...(item.lastRunMs ? { last_run_ms: item.lastRunMs } : {}),
    ...(item.lastStatus ? { last_status: item.lastStatus } : {}),
    ...(item.lastError ? { last_error: item.lastError } : {}),
    ...(item.runCount ? { run_count: item.runCount } : {}),
    ...(item.skipCount ? { skip_count: item.skipCount } : {}),
  };
}

export function taskStatusLabel(status: string): string {
  switch (status.toUpperCase()) {
    case 'TODO':
      return '待开始';
    case 'DOING':
      return '进行中';
    case 'REVIEW':
      return '待验收';
    case 'ACCEPTED':
      return '已接收';
    case 'BLOCKED':
      return '已阻塞';
    case 'CANCELLED':
      return '已取消';
    default:
      return status;
  }
}

export function taskStepIndex(status: string): number {
  switch (status.toUpperCase()) {
    case 'ACCEPTED':
      return 3;
    case 'REVIEW':
      return 2;
    case 'DOING':
      return 1;
    default:
      return 0;
  }
}

export function parseDecisionOptions(optionsJson: string): string[] {
  if (!optionsJson) return [];
  try {
    const parsed: unknown = JSON.parse(optionsJson);
    if (!Array.isArray(parsed)) return [];
    return parsed
      .map((item) => {
        if (typeof item === 'string') return item;
        if (item && typeof item === 'object' && 'label' in item) {
          return String((item as { label: unknown }).label);
        }
        return String(item);
      })
      .filter((s) => s.length > 0);
  } catch {
    return [];
  }
}

export function formatMsTime(ms: number): string {
  if (!Number.isFinite(ms) || ms <= 0) return '—';
  return new Date(ms).toLocaleString('zh-CN', {
    month: '2-digit',
    day: '2-digit',
    hour: '2-digit',
    minute: '2-digit',
  });
}

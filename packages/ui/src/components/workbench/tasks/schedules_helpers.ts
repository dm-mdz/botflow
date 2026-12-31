/**
 * Schedule wire normalization, timezone list, and status badge helpers for SchedulesTab.svelte.
 */
import { t } from '../../../lib/i18n/index.svelte';
import type { RawScheduleItem } from './task_wire';

export const SCHEDULE_TIMEZONES = [
  '',
  'UTC',
  'Asia/Shanghai',
  'Asia/Tokyo',
  'Asia/Singapore',
  'America/Los_Angeles',
  'America/New_York',
  'Europe/London',
  'Europe/Berlin',
  'Australia/Sydney',
] as const;

export function formatScheduleStatusBadge(status?: string): { text: string; tone: string } | null {
  const s = String(status ?? '').trim().toLowerCase();
  if (s === 'ok') return { text: t('已触发'), tone: 'ok' };
  if (s === 'skipped_busy') return { text: t('遇忙跳过'), tone: 'warn' };
  if (s === 'skipped_paused') return { text: t('已暂停跳过'), tone: 'warn' };
  if (s === 'error') return { text: t('失败'), tone: 'err' };
  return null;
}

export function normalizeRawSchedule(r: Record<string, unknown>, idx: number, pid: number): RawScheduleItem {
  return {
    id: Number(r.id ?? idx + 1),
    proj_id: Number(r.proj_id ?? r.projId ?? pid),
    bot_id: Number(r.bot_id ?? r.targetBotId ?? r.target_bot_id ?? 0),
    conv_id: Number(r.conv_id ?? r.convId ?? 0),
    cron_or_sec: String(r.cron_or_sec ?? r.cron_expr ?? r.cronExpr ?? r.expr ?? ''),
    prompt_text: String(r.prompt_text ?? r.prompt ?? r.name ?? ''),
    enabled: r.enabled !== false,
    next_run_ms: Number(r.next_run_ms ?? r.nextRunMs ?? 0),
    timezone: typeof r.timezone === 'string' ? r.timezone : '',
    last_run_ms: Number(r.last_run_ms ?? r.lastRunMs ?? 0),
    last_status: typeof (r.last_status ?? r.lastStatus) === 'string' ? String(r.last_status ?? r.lastStatus) : '',
    last_error: typeof (r.last_error ?? r.lastError) === 'string' ? String(r.last_error ?? r.lastError) : '',
    run_count: Number(r.run_count ?? r.runCount ?? 0),
    skip_count: Number(r.skip_count ?? r.skipCount ?? 0),
  };
}

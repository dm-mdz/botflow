/** Pure L1 Chat conversation/queue/lifecycle/BF-869 & BF-871 canonical enum normalizers. */

export type ChatQueueState = 'SENT' | 'QUEUED' | 'DISPATCHED' | 'FAILED' | 'WITHDRAWN';
export type ChatLifecycleStatus = 'streaming' | 'done' | 'aborted' | 'interrupted' | 'error';
export type ChatActualDeliveryMode = 'immediate' | 'steered' | 'queued' | 'interrupted' | 'coalesced_unread' | 'withdrawn';
export type ChatNoticeKind =
  | 'none' | 'handoff' | 'compact' | 'task_dispatch' | 'task_submit'
  | 'task_review' | 'batch_rollup' | 'decision' | 'schedule' | 'system_warn' | 'other';
export type ChatStepKind =
  | 'text' | 'thinking' | 'tool_read' | 'tool_write' | 'tool_exec'
  | 'tool_search' | 'tool_browser' | 'tool_agent' | 'tool_other';

const QUEUE_STATES = new Set<ChatQueueState>(['SENT', 'QUEUED', 'DISPATCHED', 'FAILED', 'WITHDRAWN']);
const QUEUE_BY_CODE: Readonly<Record<number, ChatQueueState>> = { 1: 'QUEUED', 2: 'DISPATCHED', 3: 'WITHDRAWN' };
const LIFECYCLE_STATES = new Set<ChatLifecycleStatus>(['streaming', 'done', 'aborted', 'interrupted', 'error']);
const DELIVERY_MODES = new Set<ChatActualDeliveryMode>(['immediate', 'steered', 'queued', 'interrupted', 'coalesced_unread', 'withdrawn']);
const NOTICE_KINDS = new Set<ChatNoticeKind>(['none', 'handoff', 'compact', 'task_dispatch', 'task_submit', 'task_review', 'batch_rollup', 'decision', 'schedule', 'system_warn', 'other']);
const STEP_KINDS = new Set<ChatStepKind>(['text', 'thinking', 'tool_read', 'tool_write', 'tool_exec', 'tool_search', 'tool_browser', 'tool_agent', 'tool_other']);

const matchSet = <T extends string>(raw: unknown, set: ReadonlySet<T>): T | undefined =>
  typeof raw === 'string' && set.has(raw.trim().toLowerCase() as T) ? (raw.trim().toLowerCase() as T) : undefined;

export const parsePositiveNumber = (raw: unknown): number | undefined => {
  if (raw === undefined || raw === null || raw === '') return undefined;
  const n = Number(raw);
  return Number.isFinite(n) && n >= 0 ? n : undefined;
};

export const mapSlashLayer = (raw: unknown): 'system' | 'skill' | 'harness' =>
  raw === 'system' || raw === 'skill' || raw === 'harness' ? raw : Number(raw) === 2 ? 'harness' : Number(raw) === 3 ? 'skill' : 'system';

export function tryParseQueueState(val: unknown): ChatQueueState | null {
  if (typeof val === 'string') {
    const up = val.trim().toUpperCase() as ChatQueueState;
    return QUEUE_STATES.has(up) ? up : null;
  }
  return typeof val === 'number' && Number.isFinite(val) ? (QUEUE_BY_CODE[val] ?? 'SENT') : null;
}

export const normalizeQueueState = (rawQueueState: unknown, rawStatusFallback?: unknown): ChatQueueState =>
  tryParseQueueState(rawQueueState) ?? tryParseQueueState(rawStatusFallback) ?? 'SENT';

export function tryParseLifecycleStatus(val: unknown): ChatLifecycleStatus | null {
  if (typeof val !== 'string') return null;
  const low = val.trim().toLowerCase();
  return low === 'cancelled' || low === 'canceled' ? 'aborted' : LIFECYCLE_STATES.has(low as ChatLifecycleStatus) ? (low as ChatLifecycleStatus) : null;
}

export const normalizeMsgLifecycleStatus = (rawStatus: unknown, fallback: ChatLifecycleStatus = 'done'): ChatLifecycleStatus =>
  tryParseLifecycleStatus(rawStatus) ?? fallback;
export const isTerminalMsgLifecycleStatus = (status: ChatLifecycleStatus | undefined): boolean =>
  status === 'done' || status === 'aborted' || status === 'interrupted' || status === 'error';
export const mergeMsgLifecycleStatus = (existing?: ChatLifecycleStatus, incoming?: ChatLifecycleStatus): ChatLifecycleStatus =>
  !incoming ? (existing ?? 'done') : (existing && isTerminalMsgLifecycleStatus(existing) && incoming === 'streaming' ? existing : incoming);

export function normalizeSenderRole(rawRole: unknown, rawSenderType: unknown): 'user' | 'assistant' | 'system' {
  if (rawRole === 'user' || rawRole === 'assistant' || rawRole === 'system') return rawRole;
  const st = String(rawSenderType ?? '').trim().toLowerCase();
  return st === 'human' || st === 'user' ? 'user' : st === 'system' ? 'system' : 'assistant';
}

export const normalizeActualDeliveryMode = (raw: unknown): ChatActualDeliveryMode | undefined => matchSet(raw, DELIVERY_MODES);
export const normalizeNoticeKind = (raw: unknown): ChatNoticeKind | undefined => matchSet(raw, NOTICE_KINDS);
export const normalizeStepKind = (raw: unknown): ChatStepKind | undefined => matchSet(raw, STEP_KINDS);

export function isSameTurnIdentity(aId: number | undefined, aUid: string | undefined, bId: number | undefined, bUid: string | undefined): boolean {
  const ca = (aUid ?? '').trim();
  const cb = (bUid ?? '').trim();
  return ca && cb ? ca === cb : Boolean(aId && aId > 0 && bId && bId > 0 && aId === bId);
}

export function extractCardAbortReason(rawCardJson: unknown): string | undefined {
  let obj = typeof rawCardJson === 'object' && rawCardJson !== null ? (rawCardJson as Record<string, unknown>) : null;
  if (!obj && typeof rawCardJson === 'string' && rawCardJson.includes('abort_reason')) {
    try { obj = JSON.parse(rawCardJson) as Record<string, unknown>; } catch { return undefined; }
  }
  const ar = obj?.abort_reason;
  return typeof ar === 'string' && ar.trim() ? ar.trim() : undefined;
}

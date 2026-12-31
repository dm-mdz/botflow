export interface BatchReviewTaskItem { taskId: number; botId: number; title: string; status: string; detail: string; }
export interface ParsedBatchReviewNotice { batchId: number; doneCount: number; totalCount: number; statusNote: string; items: BatchReviewTaskItem[]; truncated: boolean; }
export type NoticeStatusTone = 'info' | 'success' | 'warning' | 'danger' | 'muted';
export interface LocalizedNoticeStatus { label: string; tone: NoticeStatusTone; }
export interface SystemNoticeInspectable {
  senderRole?: string; msgKind?: string; isTurnTrace?: boolean; content?: string; status?: string; msgStatus?: string;
  abortReason?: string; errorCode?: string; errorMessage?: string; cardMeta?: { kind?: string; reason?: string };
  noticeKind?: string; notice_kind?: string; isCritical?: boolean; is_critical?: boolean; collapsedSummary?: string; collapsed_summary?: string;
  batchReview?: ParsedBatchReviewNotice | Record<string, unknown> | null; batch_review?: ParsedBatchReviewNotice | Record<string, unknown> | null;
}
const STATUS_MAP: Readonly<Record<string, LocalizedNoticeStatus>> = {
  REVIEW: { label: '待验收', tone: 'warning' }, IN_REVIEW: { label: '待验收', tone: 'warning' }, ACCEPTED: { label: '已通过', tone: 'success' }, DONE: { label: '已通过', tone: 'success' }, COMPLETED: { label: '已通过', tone: 'success' }, PASSED: { label: '已通过', tone: 'success' },
  REJECTED: { label: '已驳回', tone: 'danger' }, FAILED: { label: '已驳回', tone: 'danger' }, BLOCKED: { label: '已阻塞', tone: 'danger' }, TODO: { label: '待处理', tone: 'muted' }, OPEN: { label: '待处理', tone: 'muted' }, PENDING: { label: '待处理', tone: 'muted' },
  IN_PROGRESS: { label: '进行中', tone: 'info' }, RUNNING: { label: '进行中', tone: 'info' }, WORKING: { label: '进行中', tone: 'info' }, CANCELLED: { label: '已取消', tone: 'muted' }, ABORTED: { label: '已取消', tone: 'muted' },
};
const CRITICAL_KINDS = new Set(['approval', 'decision', 'task_decision', 'takeover', 'breaker', 'error', 'auth_required', 'system_warn']);
export function localizeNoticeTaskStatus(rawStatus: string): LocalizedNoticeStatus {
  const s = (rawStatus ?? '').trim();
  return !s ? { label: '已更新', tone: 'muted' } : STATUS_MAP[s.toUpperCase().replace(/[\s-]+/g, '_')] ?? (/[\u4e00-\u9fa5]/.test(s) ? { label: s, tone: 'muted' } : { label: '已更新', tone: 'muted' });
}
export const resolveSystemNoticeBotName = (botId: number, lookupName: (id: number) => string | undefined): string => lookupName(botId)?.trim() || '协作成员';
export function readBatchReviewNotice(msg: SystemNoticeInspectable): ParsedBatchReviewNotice | null {
  const raw = msg.batchReview ?? msg.batch_review;
  return raw && typeof raw === 'object' && Array.isArray((raw as ParsedBatchReviewNotice).items) ? (raw as ParsedBatchReviewNotice) : null;
}
export const isSystemNoticeTimelineMsg = (msg: SystemNoticeInspectable): boolean =>
  msg.senderRole === 'system' && msg.msgKind !== 'session_handoff' && msg.msgKind !== 'turn_trace' && msg.isTurnTrace !== true;
export function isCriticalSystemNotice(msg: SystemNoticeInspectable): boolean {
  if (typeof msg.isCritical === 'boolean') return msg.isCritical;
  if (typeof msg.is_critical === 'boolean') return msg.is_critical;
  const nk = (msg.noticeKind ?? msg.notice_kind ?? '').trim().toLowerCase();
  if (nk && nk !== 'none') return CRITICAL_KINDS.has(nk);
  const reason = (msg.cardMeta?.reason ?? '').trim().toLowerCase(), ms = (msg.msgStatus ?? '').trim().toLowerCase();
  return reason === 'boot_resume_breaker' || reason.includes('breaker') || CRITICAL_KINDS.has((msg.cardMeta?.kind ?? '').trim().toLowerCase())
    || CRITICAL_KINDS.has((msg.msgKind ?? '').trim().toLowerCase()) || Boolean((msg.errorCode ?? '').trim() || (msg.errorMessage ?? '').trim() || (msg.abortReason ?? '').trim() || ms === 'error' || ms === 'aborted' || ms === 'interrupted' || msg.status === 'FAILED');
}
export const isHideableOrdinarySystemNotice = (msg: SystemNoticeInspectable): boolean => isSystemNoticeTimelineMsg(msg) && !isCriticalSystemNotice(msg);
export function buildSystemNoticeCollapsedLine(msg: SystemNoticeInspectable, batchNotice?: ParsedBatchReviewNotice | null): string {
  const direct = (msg.collapsedSummary ?? msg.collapsed_summary ?? '').trim();
  if (direct) return direct;
  const batch = batchNotice !== undefined ? batchNotice : readBatchReviewNotice(msg);
  if (batch) return `批次提审汇总 · 进度 ${batch.doneCount}/${batch.totalCount}${batch.statusNote.includes('验收') ? ' · 待验收' : ''}`;
  const flat = (msg.content ?? '').replace(/\s+/g, ' ').trim();
  return flat.length <= 84 ? flat : `${flat.slice(0, 83).trimEnd()}…`;
}

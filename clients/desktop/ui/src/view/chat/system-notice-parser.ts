export interface BatchReviewTaskItem {
  taskId: number;
  botId: number;
  title: string;
  status: string;
  detail: string;
}

export interface ParsedBatchReviewNotice {
  batchId: number;
  doneCount: number;
  totalCount: number;
  statusNote: string;
  items: BatchReviewTaskItem[];
  truncated: boolean;
}

export type NoticeStatusTone = 'info' | 'success' | 'warning' | 'danger' | 'muted';

export interface LocalizedNoticeStatus {
  label: string;
  tone: NoticeStatusTone;
}

const BATCH_HDR_RE =
  /^\[批次提审汇总\s*#(\d+)\]\s*进度\s*(\d+)\s*\/\s*(\d+)(?:[（(]([^）)]+)[）)])?\s*$/;
const TASK_LINE_RE = /^-\s*#(\d+)\s+\[bot=(\d+)\]\s*(.+?)\s*\(([^)]+)\)\s*[:：]\s*(.*)$/;

const STATUS_MAP: Readonly<Record<string, LocalizedNoticeStatus>> = {
  REVIEW: { label: '待验收', tone: 'warning' }, IN_REVIEW: { label: '待验收', tone: 'warning' },
  ACCEPTED: { label: '已通过', tone: 'success' }, DONE: { label: '已通过', tone: 'success' },
  COMPLETED: { label: '已通过', tone: 'success' }, PASSED: { label: '已通过', tone: 'success' },
  REJECTED: { label: '已驳回', tone: 'danger' }, FAILED: { label: '已驳回', tone: 'danger' },
  TODO: { label: '待处理', tone: 'muted' }, OPEN: { label: '待处理', tone: 'muted' }, PENDING: { label: '待处理', tone: 'muted' },
  IN_PROGRESS: { label: '进行中', tone: 'info' }, RUNNING: { label: '进行中', tone: 'info' }, WORKING: { label: '进行中', tone: 'info' },
  BLOCKED: { label: '已阻塞', tone: 'danger' },
  CANCELLED: { label: '已取消', tone: 'muted' }, ABORTED: { label: '已取消', tone: 'muted' },
};

export function localizeNoticeTaskStatus(rawStatus: string): LocalizedNoticeStatus {
  const trimmed = (rawStatus ?? '').trim();
  if (!trimmed) return { label: '已更新', tone: 'muted' };
  const key = trimmed.toUpperCase().replace(/[\s-]+/g, '_');
  const hit = STATUS_MAP[key];
  if (hit) return hit;
  if (/[\u4e00-\u9fa5]/.test(trimmed)) return { label: trimmed, tone: 'muted' };
  return { label: '已更新', tone: 'muted' };
}

export function buildNoticePlainSummary(detail: string, maxChars = 140): string {
  const raw = (detail ?? '').trim();
  if (!raw) return '';
  const cleaned = raw
    .replace(/```[a-zA-Z0-9_-]*\s*/g, ' ')
    .replace(/```/g, ' ')
    .replace(/!\[([^\]]*)\]\([^)]*\)/g, '$1')
    .replace(/\[([^\]]+)\]\([^)]*\)/g, '$1')
    .split(/\r?\n/)
    .map((line) =>
      line
        .replace(/^\s*#{1,6}\s+/, '')
        .replace(/^\s*>\s?/, '')
        .replace(/^\s*(?:[-*+]|\d+\.)\s+/, '')
        .trim(),
    )
    .filter(Boolean)
    .join(' ')
    .replace(/(\*\*|__|~~|`)/g, '')
    .replace(/(?:^|[\s(])(?:\/(?:Volumes|Users|home|var|tmp|opt|etc|private)(?:\/[^\s,;:)"']+)+)/g, (m) => {
      const lead = /^[\s(]/.test(m) ? m[0]! : '';
      const path = lead ? m.slice(1) : m;
      const base = path.split('/').filter(Boolean).pop() ?? path;
      return `${lead}${base}`;
    })
    .replace(/[A-Za-z]:\\(?:[^\s,;:)"'\\]+\\)+([^\s,;:)"'\\]+)/g, '$1')
    .replace(/\s+/g, ' ')
    .trim();
  if (cleaned.length <= maxChars) return cleaned;
  return `${cleaned.slice(0, Math.max(1, maxChars - 1)).trimEnd()}…`;
}

export function parseBatchReviewNotice(content: string): ParsedBatchReviewNotice | null {
  const raw = (content ?? '').trim();
  if (!raw.startsWith('[批次提审汇总')) return null;
  const lines = raw.split(/\r?\n/);
  const hdr = BATCH_HDR_RE.exec(lines[0]!.trim());
  if (!hdr) return null;

  const items: BatchReviewTaskItem[] = [];
  let truncated = false;
  let current: BatchReviewTaskItem | null = null;

  for (let i = 1; i < lines.length; i += 1) {
    const line = lines[i]!;
    const trimmed = line.trim();
    if (trimmed === '...(已截断)' || trimmed === '…(已截断)') {
      truncated = true;
      continue;
    }
    const m = TASK_LINE_RE.exec(line);
    if (m) {
      current = {
        taskId: Number(m[1]),
        botId: Number(m[2]),
        title: m[3]!.trim(),
        status: m[4]!.trim(),
        detail: m[5]!.trim(),
      };
      items.push(current);
    } else if (current && trimmed) {
      current.detail = current.detail ? `${current.detail}\n${line}` : trimmed;
    }
  }

  return {
    batchId: Number(hdr[1]),
    doneCount: Number(hdr[2]),
    totalCount: Number(hdr[3]),
    statusNote: (hdr[4] ?? '').trim(),
    items,
    truncated,
  };
}

export function resolveSystemNoticeBotName(
  botId: number,
  lookupName: (id: number) => string | undefined,
): string {
  const found = lookupName(botId)?.trim();
  return found || '协作成员';
}

export interface SystemNoticeInspectable {
  senderRole?: string;
  msgKind?: string;
  isTurnTrace?: boolean;
  content?: string;
  status?: string;
  msgStatus?: string;
  abortReason?: string;
  errorCode?: string;
  errorMessage?: string;
  cardMeta?: { kind?: string; reason?: string };
}

const CRITICAL_CARD_KINDS = new Set([
  'approval',
  'decision',
  'task_decision',
  'takeover',
  'breaker',
  'error',
  'auth_required',
]);

const CRITICAL_SYSTEM_NOTICE_RE =
  /boot_resume_breaker|暂停自动恢复|防死循环|熔断|人工审批|人工决策|待审批|决策审批|严重报错|致命错误|\[FATAL\]|\[ERROR\]/i;

export function isSystemNoticeTimelineMsg(msg: SystemNoticeInspectable): boolean {
  return (
    msg.senderRole === 'system' &&
    msg.msgKind !== 'session_handoff' &&
    msg.msgKind !== 'turn_trace' &&
    msg.isTurnTrace !== true
  );
}

export function isCriticalSystemNotice(msg: SystemNoticeInspectable): boolean {
  const reason = (msg.cardMeta?.reason ?? '').trim().toLowerCase();
  if (reason === 'boot_resume_breaker' || /breaker/i.test(reason)) return true;
  const cardKind = (msg.cardMeta?.kind ?? '').trim().toLowerCase();
  if (cardKind && CRITICAL_CARD_KINDS.has(cardKind)) return true;
  const msgKind = (msg.msgKind ?? '').trim().toLowerCase();
  if (msgKind && CRITICAL_CARD_KINDS.has(msgKind)) return true;
  if (
    (msg.errorCode ?? '').trim() ||
    (msg.errorMessage ?? '').trim() ||
    (msg.abortReason ?? '').trim()
  ) {
    return true;
  }
  const ms = (msg.msgStatus ?? '').trim().toLowerCase();
  if (ms === 'error' || ms === 'aborted' || ms === 'interrupted' || msg.status === 'FAILED') {
    return true;
  }
  return CRITICAL_SYSTEM_NOTICE_RE.test(msg.content ?? '');
}

export function isHideableOrdinarySystemNotice(msg: SystemNoticeInspectable): boolean {
  return isSystemNoticeTimelineMsg(msg) && !isCriticalSystemNotice(msg);
}

export function buildSystemNoticeCollapsedLine(
  msg: Pick<SystemNoticeInspectable, 'content'>,
  batchNotice?: ParsedBatchReviewNotice | null,
): string {
  const batch = batchNotice !== undefined ? batchNotice : parseBatchReviewNotice(msg.content ?? '');
  if (batch) {
    const suffix = batch.statusNote.includes('验收') ? ' · 待验收' : '';
    return `批次提审汇总 · 进度 ${batch.doneCount}/${batch.totalCount}${suffix}`;
  }
  return buildNoticePlainSummary(msg.content ?? '', 84);
}

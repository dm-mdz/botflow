/**
 * Pure derived state & formatting helpers for MessageBubble.
 * Extracted to keep MessageBubble.svelte <= 400L (BF-ARCH-05).
 */
import { isEn, t } from '../../lib/i18n/index.svelte';
import type { ChatMessage } from '../../bindings/chat.svelte';
import type { BotPresenceState } from '../../bindings/presence.svelte';
import type { StreamTimelineBlock } from '../../bindings/stream_types';
import type { ChatTimelineMsg } from './chat_timeline_merge';
import type { ProcessMsgStatus } from './turn_process_model';

export type ChatPerspectiveFilter = 'dialog' | 'bot' | 'chat_only' | 'process_tools';

export function filterTimelineBlocksForPerspective(
  blocks: readonly StreamTimelineBlock[] | undefined,
  perspective: ChatPerspectiveFilter = 'dialog',
): StreamTimelineBlock[] {
  if (!Array.isArray(blocks) || blocks.length === 0) return [];
  if (perspective === 'chat_only') {
    const out: StreamTimelineBlock[] = [];
    let sawProcessGap = false;
    for (const b of blocks) {
      if (b.kind === 'thinking' || b.kind === 'tool') {
        if (out.length > 0) sawProcessGap = true;
        continue;
      }
      if (b.kind !== 'text' || typeof b.text !== 'string' || b.text.trim().length === 0) continue;
      if (sawProcessGap && out.length > 0) {
        const prev = out[out.length - 1]!;
        if (prev.text && !prev.text.endsWith('\n') && !b.text.startsWith('\n')) {
          out[out.length - 1] = { ...prev, text: `${prev.text}\n\n` };
        }
      }
      sawProcessGap = false;
      out.push(b);
    }
    return out;
  }
  if (perspective === 'process_tools') return blocks.filter((b) => b.kind === 'thinking' || b.kind === 'tool');
  return [...blocks];
}

const NON_CONTINUABLE_ABORT_REASONS = new Set(['user_stop', 'preempt_human', 'superseded']);

const BUSY_PRESENCE_STATES = new Set<string>([
  'QUEUED',
  'STARTING',
  'STREAMING',
  'CANCELLING',
  'THINKING',
  'TOOL_CALLING',
  'WAITING_USER',
]);

export function isPresenceBusyForContinue(state: BotPresenceState | string): boolean {
  return BUSY_PRESENCE_STATES.has(state);
}

export function resolveIsLatestAssistantMsg(
  msg: ChatTimelineMsg,
  convMsgs: readonly ChatMessage[],
  override?: boolean,
): boolean {
  if (override !== undefined) return override;
  if (msg.senderRole === 'user') return false;
  if (convMsgs.length === 0) return true;
  for (let i = convMsgs.length - 1; i >= 0; i -= 1) {
    const m = convMsgs[i]!;
    if (m.senderRole !== 'assistant') continue;
    if (m.msgKind === 'turn_trace' || m.isTurnTrace === true) continue;
    if (m.msgKind === 'session_handoff' || m.cardMeta?.kind === 'handoff') continue;
    const mUid = (m as ChatMessage & { msgUid?: string }).msgUid;
    if (msg.msgUid && mUid) return mUid === msg.msgUid;
    if (m.id > 0 && msg.id > 0) return m.id === msg.id;
    return Boolean(msg.clientMsgId && m.clientMsgId === msg.clientMsgId);
  }
  return true;
}

export function resolveStopChipLabel(msg: ChatTimelineMsg): string {
  const abortReason = (msg.abortReason ?? '').trim().toLowerCase();
  if (abortReason === 'user_stop' || (msg.cancelled === true && !abortReason)) {
    return isEn() ? 'Stopped' : '已停止';
  }
  if (abortReason === 'preempt_human' || abortReason === 'superseded') {
    return isEn() ? 'Switched to new request' : '已切换新请求';
  }
  return '';
}

export function canContinueAssistantMsg(opts: {
  msg: ChatTimelineMsg;
  isUser: boolean;
  isLatestAssistant: boolean;
  isBotBusy: boolean;
}): boolean {
  const { msg, isUser, isLatestAssistant, isBotBusy } = opts;
  const ext = msg as ChatTimelineMsg & { canContinue?: boolean; can_continue?: boolean };
  const backendCanContinue = ext.canContinue ?? ext.can_continue;
  if (backendCanContinue === false) return false;
  const abortReason = (msg.abortReason ?? '').trim().toLowerCase();
  return (
    !isUser &&
    !msg.streaming &&
    !msg.cancelled &&
    isLatestAssistant &&
    !isBotBusy &&
    !NON_CONTINUABLE_ABORT_REASONS.has(abortReason) &&
    (backendCanContinue === true || msg.aborted === true || msg.status === 'FAILED')
  );
}

export function needsAuthErrorAction(msg: ChatTimelineMsg): boolean {
  return Boolean(
    msg.errorCode === 'AUTH_REQUIRED' ||
      msg.errorCode === 'CLI_NOT_FOUND' ||
      (msg.errorMessage && /auth|login|登录|鉴权|未找到|缺失/i.test(msg.errorMessage)),
  );
}

export function resolveMessageProcessStatus(msg: ChatTimelineMsg): ProcessMsgStatus {
  if (msg.streaming) return 'streaming';
  if (msg.errorMessage) return 'error';
  if (msg.aborted || msg.cancelled || msg.status === 'FAILED') return 'aborted';
  return 'done';
}

export function formatBubbleTimestamp(createdAtMs?: number): string {
  const d = new Date(createdAtMs || Date.now());
  const hh = String(d.getHours()).padStart(2, '0');
  const mm = String(d.getMinutes()).padStart(2, '0');
  return `${d.getMonth() + 1}/${d.getDate()} ${hh}:${mm}`;
}

export function hasRenderableMessageBlocks(msg: ChatTimelineMsg, isUser: boolean): boolean {
  if (isUser || !msg.blocks || msg.blocks.length === 0) return false;
  return msg.blocks.some(
    (b) =>
      b.kind === 'tool' ||
      (b.kind === 'thinking' && (b.text ?? '').trim().length > 0) ||
      (b.kind === 'text' && (b.text ?? '').length > 0),
  );
}

export function buildMessageReplySnippet(
  msg: ChatTimelineMsg,
  formatSnippet: (raw: string, maxLen: number) => string,
): string {
  const fallbackStatus = msg.cancelled
    ? t('已取消')
    : msg.aborted || msg.status === 'FAILED'
      ? t('已中断')
      : '';
  for (const raw of [msg.content, msg.errorMessage, msg.thinking, fallbackStatus]) {
    const snippet = formatSnippet(raw ?? '', 96);
    if (snippet) return snippet;
  }
  return '';
}

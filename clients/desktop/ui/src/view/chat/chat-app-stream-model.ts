import { t } from '../../lib/i18n/index.svelte';
import { chatStore } from '../../stores/chat.svelte';
import type { WorkbenchTab } from '../../stores/router.svelte';
import type { IconName } from '../common/icon-paths';
import {
  isPreviewableImagePath,
  parseLocalMediaImageUrl,
  resolveAttachmentLocalPath,
  toSafeLocalMediaPreviewUrl,
} from '../common/local-media';
import type { ChatTimelineMsg } from './chat-timeline-merge';

export interface ResolvedAppStreamCard {
  kind: 'browser' | 'desktop' | 'app';
  icon: IconName;
  title: string;
  headline: string;
  subtitle: string;
  status: 'running' | 'completed' | 'needs_takeover' | 'failed';
  frameUrl: string | null;
  targetTab: WorkbenchTab;
  actionLabel: string;
  todoId: number | null;
  projId?: number;
  convId?: number;
  botId?: number;
}

const SAFE_FILE_TOKEN_RE = /^\/file\/[A-Za-z0-9_-]+$/;
const LOOPBACK_URL_RE = /^https?:\/\/(?:127\.0\.0\.1|localhost)(?::\d+)?\//i;

export function resolveSafeStreamFrameUrl(
  raw: string | undefined,
  httpBase = '',
  workdir?: string | null,
): string | null {
  const val = (raw ?? '').trim();
  if (!val) return null;
  if (SAFE_FILE_TOKEN_RE.test(val)) {
    const cleanBase = httpBase.trim().replace(/\/+$/, '');
    return cleanBase ? `${cleanBase}${val}` : null;
  }
  const localMediaImg = parseLocalMediaImageUrl(val);
  if (localMediaImg) {
    return toSafeLocalMediaPreviewUrl(localMediaImg);
  }
  if (
    val.startsWith('data:image/') ||
    val.startsWith('blob:') ||
    LOOPBACK_URL_RE.test(val)
  ) {
    return val;
  }
  if (isPreviewableImagePath(val)) {
    const abs = resolveAttachmentLocalPath(val, workdir);
    return abs ? toSafeLocalMediaPreviewUrl(abs) : null;
  }
  return null;
}

function defaultHeadline(status: ResolvedAppStreamCard['status']): string {
  if (status === 'needs_takeover') return t('需要操作');
  if (status === 'running') return t('运行中');
  if (status === 'failed') return t('执行异常');
  return t('已完成');
}

function defaultSubtitle(
  status: ResolvedAppStreamCard['status'],
  kind: ResolvedAppStreamCard['kind'] = 'desktop',
): string {
  const isBrowser = kind === 'browser';
  if (status === 'needs_takeover') {
    return isBrowser
      ? t('请直接操作内置浏览器，完成后点交还。')
      : t('请直接操作我的电脑，完成后点交还。');
  }
  if (status === 'running') {
    return isBrowser
      ? t('正在操作内置浏览器，点击下方按钮查看实时画面。')
      : t('正在操作电脑，点击下方按钮查看实时画面。');
  }
  if (status === 'failed') {
    return isBrowser
      ? t('操作未完成，点击下方按钮查看浏览器画面。')
      : t('操作未完成，点击下方按钮查看电脑画面。');
  }
  return isBrowser ? t('点击下方按钮查看浏览器画面。') : t('点击下方按钮查看电脑画面。');
}

function defaultActionLabel(
  status: ResolvedAppStreamCard['status'],
  todoId: number | null,
  kind: ResolvedAppStreamCard['kind'] = 'desktop',
): string {
  const isBrowser = kind === 'browser';
  if (status === 'needs_takeover' && todoId) {
    return isBrowser ? t('接管浏览器') : t('接管');
  }
  return isBrowser ? t('查看浏览器') : t('查看电脑');
}

/**
 * Resolves explicit `msg.cardMeta` (`app_stream` / `takeover`) into a display card.
 * Never fabricates cards from tool step names via regex.
 */
export function resolveMsgAppStreamCard(
  msg: ChatTimelineMsg,
  opts?: { httpBase?: string; workdir?: string | null },
): ResolvedAppStreamCard | null {
  const meta = msg.cardMeta;
  if (!meta || (meta.kind !== 'app_stream' && meta.kind !== 'takeover')) return null;
  const kind: ResolvedAppStreamCard['kind'] =
    meta.streamKind === 'browser' || meta.target === 'browser' ? 'browser' : 'desktop';
  const status: ResolvedAppStreamCard['status'] =
    meta.kind === 'takeover'
      ? 'needs_takeover'
      : msg.streaming
        ? 'running'
        : 'completed';
  const targetTab: WorkbenchTab = kind === 'browser' ? 'browser' : 'computer';
  const conv = msg.convId ? chatStore.getConversation(msg.convId) : undefined;
  return {
    kind,
    icon: kind === 'browser' ? 'globe' : 'laptop',
    title: meta.title || (kind === 'browser' ? t('内置浏览器') : t('电脑')),
    headline: defaultHeadline(status),
    subtitle: meta.detail || defaultSubtitle(status, kind),
    status,
    frameUrl: resolveSafeStreamFrameUrl(meta.previewUrl, opts?.httpBase, opts?.workdir),
    targetTab,
    actionLabel: defaultActionLabel(status, null, kind),
    todoId: null,
    ...(conv?.projId ? { projId: conv.projId } : {}),
    ...(msg.convId ? { convId: msg.convId } : {}),
    ...(msg.senderBotId ? { botId: msg.senderBotId } : {}),
  };
}

export function getSelectedTextInElement(container: HTMLElement | undefined): string {
  if (!container || typeof window === 'undefined') return '';
  const sel = window.getSelection?.();
  if (!sel || sel.isCollapsed) return '';
  const text = sel.toString();
  if (!text.trim()) return '';
  if (
    (sel.anchorNode && container.contains(sel.anchorNode)) ||
    (sel.focusNode && container.contains(sel.focusNode))
  ) {
    return text;
  }
  for (let i = 0; i < sel.rangeCount; i += 1) {
    const range = sel.getRangeAt(i);
    if (container.contains(range.startContainer) || container.contains(range.endContainer)) {
      return text;
    }
    if (
      range.startContainer !== range.endContainer &&
      range.commonAncestorContainer.contains(container)
    ) {
      const startPos = range.startContainer.compareDocumentPosition(container);
      const endPos = container.compareDocumentPosition(range.endContainer);
      if (
        (startPos & Node.DOCUMENT_POSITION_FOLLOWING) !== 0 &&
        (endPos & Node.DOCUMENT_POSITION_FOLLOWING) !== 0
      ) {
        return text;
      }
    }
  }
  return '';
}

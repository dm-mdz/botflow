import { t } from '../../lib/i18n/index.svelte';
import type { ChatMessage } from '../../bindings/chat_normalizers';
import { workspaceStore } from '../../bindings/workspace.svelte';

export interface ResolvedMessageQuote {
  msgId?: number;
  sender: string;
  snippet: string;
}

export interface ResolvedMultiQuoteItem extends ResolvedMessageQuote {
  msgId: number;
  unloaded?: boolean;
}

function formatSnippetText(content: string, maxLen = 84): string {
  const firstLine = (content || '')
    .split(/\r?\n/)
    .map((s) => s.trim())
    .find((s) => s.length > 0 && !s.startsWith('> '));
  const fallback =
    firstLine ||
    (content || '')
      .split(/\r?\n/)
      .map((s) => s.trim())
      .find((s) => s.length > 0) ||
    '';
  if (!fallback) return '';
  return fallback.length > maxLen ? `${fallback.slice(0, maxLen)}…` : fallback;
}

export type MessageQuoteGroupResult =
  | { kind: 'none' }
  | { kind: 'single'; quote: ResolvedMessageQuote }
  | { kind: 'multi'; quotes: ResolvedMultiQuoteItem[] };

export function resolvePrevSemanticMsgId(
  items: readonly Pick<ChatMessage, 'id' | 'msgKind' | 'isTurnTrace' | 'senderRole' | 'cardMeta'>[],
  index: number,
): number | undefined {
  for (let i = index - 1; i >= 0; i -= 1) {
    const m = items[i]!;
    const isTrace = m.msgKind === 'turn_trace' || m.isTurnTrace === true;
    const isHandoff =
      m.msgKind === 'session_handoff' ||
      (m.senderRole === 'system' && m.cardMeta?.kind === 'handoff');
    if (isTrace || isHandoff) continue;
    return m.id > 0 ? m.id : undefined;
  }
  return undefined;
}

function resolveRefSender(ref: ChatMessage): string {
  if (ref.senderRole === 'user') return t('我');
  if (ref.senderName && ref.senderName.trim() && ref.senderName.trim() !== 'Bot') return ref.senderName;
  if (ref.senderBotId) return workspaceStore.getBot(ref.senderBotId)?.name ?? ref.senderName ?? 'Bot';
  return ref.senderName || 'Bot';
}

interface VisibleMsgIndex {
  byId: Map<number, ChatMessage>;
  byUid: Map<string, ChatMessage>;
}

/**
 * BF-641 (P1-J3) / C-7: O(1) WeakMap quote index keyed by visibleMsgs array reference.
 * Eliminates O(N^2) per-bubble scan with 0 edits to ChatPane.svelte.
 */
const visibleMsgIndexCache = new WeakMap<readonly ChatMessage[], VisibleMsgIndex>();

function getVisibleMsgIndex(visibleMsgs: readonly ChatMessage[]): VisibleMsgIndex {
  const cached = visibleMsgIndexCache.get(visibleMsgs);
  if (cached) return cached;
  const byId = new Map<number, ChatMessage>();
  const byUid = new Map<string, ChatMessage>();
  for (const m of visibleMsgs) {
    const id = m.id;
    if (id > 0) byId.set(id, m);
    const uid = (m as ChatMessage & { msgUid?: string }).msgUid;
    if (typeof uid === 'string' && uid.trim()) byUid.set(uid.trim(), m);
  }
  const index: VisibleMsgIndex = { byId, byUid };
  visibleMsgIndexCache.set(visibleMsgs, index);
  return index;
}

export function resolveMessageQuoteGroup(
  msg: Pick<ChatMessage, 'senderRole' | 'replyToMsgId' | 'fedMsgIds'>,
  visibleMsgs: readonly ChatMessage[],
  prevSemanticMsgId?: number,
  legacyQuote?: { sender: string; snippet: string } | null,
): MessageQuoteGroupResult {
  const isUser = msg.senderRole === 'user';
  const rawIds =
    msg.fedMsgIds && msg.fedMsgIds.length > 0
      ? msg.fedMsgIds
      : msg.replyToMsgId && msg.replyToMsgId > 0
        ? [msg.replyToMsgId]
        : [];
  const { byId } = getVisibleMsgIndex(visibleMsgs);

  const items: ResolvedMultiQuoteItem[] = [];
  const seen = new Set<number>();
  for (const id of rawIds) {
    if (!Number.isInteger(id) || id <= 0 || seen.has(id)) continue;
    seen.add(id);
    const ref = byId.get(id);
    if (ref) {
      if (ref.status === 'WITHDRAWN') continue;
      const sender = resolveRefSender(ref);
      const snippet = formatSnippetText(ref.content, 84);
      if (snippet || sender) items.push({ msgId: ref.id, sender, snippet });
    } else if (rawIds.length >= 2) {
      items.push({ msgId: id, sender: '', snippet: t('历史消息 #{id}', { id }), unloaded: true });
    }
  }

  if (items.length >= 2) return { kind: 'multi', quotes: items };
  if (items.length === 1) {
    const only = items[0]!;
    if (!isUser && prevSemanticMsgId !== undefined && only.msgId === prevSemanticMsgId) {
      return { kind: 'none' };
    }
    if (isUser && legacyQuote && legacyQuote.snippet) {
      return {
        kind: 'single',
        quote: {
          ...only,
          sender: legacyQuote.sender || only.sender,
          snippet: legacyQuote.snippet,
        },
      };
    }
    return { kind: 'single', quote: only };
  }
  if (isUser && legacyQuote) {
    return {
      kind: 'single',
      quote: {
        ...(msg.replyToMsgId ? { msgId: msg.replyToMsgId } : {}),
        sender: legacyQuote.sender,
        snippet: legacyQuote.snippet,
      },
    };
  }
  return { kind: 'none' };
}

import type { HostPlatformKind } from '../rpc/host_bridge_types';
import type { ChatMessage, ConversationItem } from './chat_normalizers';
import type { ConvDraft } from './drafts.svelte';
import type { TurnStreamState } from './stream_types';

export const HOST_LRU_LIMITS = { desktop: 40, tablet: 12, phone: 8 } as const;
export const CHAT_CONV_HISTORY_LRU_LIMIT: number = HOST_LRU_LIMITS.desktop;
export const RECENT_BOT_CONV_GRACE_LIMIT = 48;
export const REPIN_TOP_PAGE_PRUNE_KEEP = 80;

export interface BatchConvMessagesEntry { convId: number; list: ChatMessage[]; hasMore?: boolean; lastTurnStatus?: string | null; }
export interface ProtectedConvSetInput {
  activeConvId: number; visibleConvIds: ReadonlySet<number>; streamsByConv: Readonly<Record<number, TurnStreamState>>;
  pendingSendByConv: ReadonlySet<number>; queuedByConv: Readonly<Record<number, ChatMessage[]>>;
  loadingOlderByConv: Readonly<Record<number, boolean>>; conversations: readonly ConversationItem[];
  cachedConvIds: readonly number[]; recentBotConvIds?: ReadonlySet<number>; getDraft: (convId: number) => ConvDraft | null | undefined;
}
export interface ChatBatchCommitState {
  messagesByConv: Readonly<Record<number, ChatMessage[]>>; queuedByConv: Readonly<Record<number, ChatMessage[]>>;
  hasMoreByConv: Readonly<Record<number, boolean>>; lastTurnStatusByConv: Readonly<Record<number, string>>; convLruOrder: readonly number[];
}
export interface ChatBatchCommitResult {
  messagesByConv: Record<number, ChatMessage[]>; queuedByConv: Record<number, ChatMessage[]>;
  hasMoreByConv?: Record<number, boolean>; lastTurnStatusByConv?: Record<number, string>; convLruOrder: number[]; evictedIds: number[];
}

export const getAdaptiveConvLruLimit = (platform?: HostPlatformKind | 'tablet' | 'phone' | string): number =>
  platform === 'phone' ? HOST_LRU_LIMITS.phone : platform === 'ipad' || platform === 'android_tablet' || platform === 'tablet' ? HOST_LRU_LIMITS.tablet : HOST_LRU_LIMITS.desktop;

export function pruneConvMessagesOnRepin(list: readonly ChatMessage[], maxKeep = REPIN_TOP_PAGE_PRUNE_KEEP): { next: ChatMessage[]; pruned: boolean } {
  const keep = Math.max(20, Math.floor(maxKeep));
  if (list.length <= keep) return { next: [...list], pruned: false };
  const cut = list.length - keep;
  return { next: [...list.slice(0, cut).filter((m) => m.msgStatus === 'streaming' || m.queueState === 'QUEUED'), ...list.slice(cut)], pruned: true };
}

export function omitConvKeys<T>(record: Readonly<Record<number, T>>, evictedIds: readonly number[]): Record<number, T> {
  const next = { ...record };
  for (const id of evictedIds) delete next[id];
  return next;
}

export function trimRecentBotConvs(prev: ReadonlySet<number>, incoming: readonly number[], max = RECENT_BOT_CONV_GRACE_LIMIT): Set<number> {
  const uniq: number[] = [];
  for (const id of [...prev, ...incoming]) {
    if (id <= 0) continue;
    const idx = uniq.indexOf(id);
    if (idx >= 0) uniq.splice(idx, 1);
    uniq.push(id);
  }
  const cap = Math.max(1, Math.floor(max));
  return new Set(uniq.length > cap ? uniq.slice(uniq.length - cap) : uniq);
}

export function buildProtectedConvSet(inp: ProtectedConvSetInput): Set<number> {
  const s = new Set<number>([inp.activeConvId, ...inp.visibleConvIds, ...inp.pendingSendByConv, ...(inp.recentBotConvIds ?? [])].filter((id) => id > 0));
  for (const st of Object.values(inp.streamsByConv)) if (st.active && st.convId > 0) s.add(st.convId);
  for (const [k, list] of Object.entries(inp.queuedByConv)) if (Number(k) > 0 && list.length > 0) s.add(Number(k));
  for (const [k, v] of Object.entries(inp.loadingOlderByConv)) if (Number(k) > 0 && v) s.add(Number(k));
  for (const c of inp.conversations) if (c.pinned && c.id > 0) s.add(c.id);
  for (const cid of inp.cachedConvIds) {
    const d = cid > 0 && !s.has(cid) ? inp.getDraft(cid) : null;
    if (d && (d.text.trim().length > 0 || d.attachments.length > 0 || Boolean(d.replyTo) || Boolean(d.quotes?.length))) s.add(cid);
  }
  return s;
}

export function evictColdConvHistories(
  order: readonly number[], cachedConvIds: readonly number[], protectedIds: ReadonlySet<number>, limit = CHAT_CONV_HISTORY_LRU_LIMIT,
): { nextOrder: number[]; evictedIds: number[] } {
  const cached = new Set(cachedConvIds.filter((id) => id > 0));
  const norm = [...Array.from(cached).filter((id) => !order.includes(id)), ...order.filter((id) => cached.has(id))];
  let cold = norm.filter((id) => !protectedIds.has(id)).length;
  if (cold <= limit) return { nextOrder: norm, evictedIds: [] };
  const evictedIds: number[] = [];
  const nextOrder: number[] = [];
  for (const id of norm) {
    if (cold > limit && !protectedIds.has(id)) {
      evictedIds.push(id);
      cold -= 1;
    } else nextOrder.push(id);
  }
  return { nextOrder, evictedIds };
}

export function commitConvMessagesBatch(
  state: ChatBatchCommitState, entries: readonly BatchConvMessagesEntry[], projectQueued: (list: ChatMessage[]) => ChatMessage[],
  getProtected: () => Omit<ProtectedConvSetInput, 'queuedByConv' | 'cachedConvIds'>, limit = CHAT_CONV_HISTORY_LRU_LIMIT,
): ChatBatchCommitResult | null {
  const valid = entries.filter((e) => e.convId > 0);
  if (valid.length === 0) return null;
  const messagesByConv = { ...state.messagesByConv };
  const queuedByConv = { ...state.queuedByConv };
  let hasMoreByConv: Record<number, boolean> | undefined;
  let lastTurnStatusByConv: Record<number, string> | undefined;
  let convLruOrder = [...state.convLruOrder];
  for (const e of valid) {
    messagesByConv[e.convId] = e.list;
    queuedByConv[e.convId] = projectQueued(e.list);
    if (e.hasMore !== undefined) hasMoreByConv = { ...(hasMoreByConv ?? state.hasMoreByConv), [e.convId]: e.hasMore };
    if (e.lastTurnStatus != null) lastTurnStatusByConv = { ...(lastTurnStatusByConv ?? state.lastTurnStatusByConv), [e.convId]: e.lastTurnStatus };
    convLruOrder = [...convLruOrder.filter((id) => id !== e.convId), e.convId];
  }
  const cachedConvIds = Object.keys(messagesByConv).map(Number).filter((id) => id > 0);
  const { nextOrder, evictedIds } = cachedConvIds.length <= limit
    ? { nextOrder: convLruOrder, evictedIds: [] as number[] }
    : evictColdConvHistories(convLruOrder, cachedConvIds, buildProtectedConvSet({ ...getProtected(), queuedByConv, cachedConvIds }), limit);
  if (evictedIds.length === 0) return { messagesByConv, queuedByConv, ...(hasMoreByConv ? { hasMoreByConv } : {}), ...(lastTurnStatusByConv ? { lastTurnStatusByConv } : {}), convLruOrder: nextOrder, evictedIds: [] };
  return { messagesByConv: omitConvKeys(messagesByConv, evictedIds), queuedByConv: omitConvKeys(queuedByConv, evictedIds), hasMoreByConv: omitConvKeys(hasMoreByConv ?? state.hasMoreByConv, evictedIds), lastTurnStatusByConv: omitConvKeys(lastTurnStatusByConv ?? state.lastTurnStatusByConv, evictedIds), convLruOrder: nextOrder, evictedIds };
}

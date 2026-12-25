import type { ConversationItem, ChatMessage } from './chat_normalizers';
import type { ConvDraft } from './drafts.svelte';
import type { TurnStreamState } from './stream_types';

export const CHAT_CONV_HISTORY_LRU_LIMIT = 60;
export const RECENT_BOT_CONV_GRACE_LIMIT = 48;

export interface BatchConvMessagesEntry {
  convId: number;
  list: ChatMessage[];
  hasMore?: boolean;
  lastTurnStatus?: string | null;
}

export interface ProtectedConvSetInput {
  activeConvId: number;
  visibleConvIds: ReadonlySet<number>;
  streamsByConv: Readonly<Record<number, TurnStreamState>>;
  pendingSendByConv: ReadonlySet<number>;
  queuedByConv: Readonly<Record<number, ChatMessage[]>>;
  loadingOlderByConv: Readonly<Record<number, boolean>>;
  conversations: readonly ConversationItem[];
  cachedConvIds: readonly number[];
  recentBotConvIds?: ReadonlySet<number>;
  getDraft: (convId: number) => ConvDraft | null | undefined;
}

export function isDirtyDraft(draft: ConvDraft | null | undefined): boolean {
  if (!draft) return false;
  return (
    draft.text.trim().length > 0 ||
    draft.attachments.length > 0 ||
    Boolean(draft.replyTo) ||
    Boolean(draft.quotes?.length)
  );
}

export function touchConvLru(order: readonly number[], convId: number): number[] {
  if (convId <= 0) return [...order];
  const next = order.filter((id) => id !== convId);
  next.push(convId);
  return next;
}

export function buildProtectedConvSet(input: ProtectedConvSetInput): Set<number> {
  const protectedSet = new Set<number>();

  if (input.activeConvId > 0) protectedSet.add(input.activeConvId);
  for (const cid of input.visibleConvIds) {
    if (cid > 0) protectedSet.add(cid);
  }
  for (const s of Object.values(input.streamsByConv)) {
    if (s.active && s.convId > 0) protectedSet.add(s.convId);
  }
  for (const cid of input.pendingSendByConv) {
    if (cid > 0) protectedSet.add(cid);
  }
  for (const [rawId, list] of Object.entries(input.queuedByConv)) {
    const cid = Number(rawId);
    if (cid > 0 && Array.isArray(list) && list.length > 0) protectedSet.add(cid);
  }
  for (const [rawId, loading] of Object.entries(input.loadingOlderByConv)) {
    const cid = Number(rawId);
    if (cid > 0 && loading === true) protectedSet.add(cid);
  }
  for (const conv of input.conversations) {
    if (conv.pinned === true && conv.id > 0) protectedSet.add(conv.id);
  }
  if (input.recentBotConvIds) {
    for (const cid of input.recentBotConvIds) {
      if (cid > 0) protectedSet.add(cid);
    }
  }
  for (const cid of input.cachedConvIds) {
    if (cid > 0 && !protectedSet.has(cid) && isDirtyDraft(input.getDraft(cid))) {
      protectedSet.add(cid);
    }
  }
  return protectedSet;
}

export function evictColdConvHistories(
  order: readonly number[],
  cachedConvIds: readonly number[],
  protectedIds: ReadonlySet<number>,
  limit = CHAT_CONV_HISTORY_LRU_LIMIT,
): { nextOrder: number[]; evictedIds: number[] } {
  const cachedSet = new Set<number>(cachedConvIds.filter((id) => id > 0));
  const normalized: number[] = [];
  const seen = new Set<number>();

  for (const id of cachedSet) {
    if (!order.includes(id)) {
      normalized.push(id);
      seen.add(id);
    }
  }
  for (const id of order) {
    if (cachedSet.has(id) && !seen.has(id)) {
      normalized.push(id);
      seen.add(id);
    }
  }

  let coldCount = 0;
  for (const id of normalized) {
    if (!protectedIds.has(id)) coldCount += 1;
  }

  if (coldCount <= limit) {
    return { nextOrder: normalized, evictedIds: [] };
  }

  const evictedIds: number[] = [];
  const nextOrder: number[] = [];
  for (const id of normalized) {
    if (coldCount > limit && !protectedIds.has(id)) {
      evictedIds.push(id);
      coldCount -= 1;
    } else {
      nextOrder.push(id);
    }
  }
  return { nextOrder, evictedIds };
}

export function omitConvKeys<T>(
  record: Readonly<Record<number, T>>,
  evictedIds: readonly number[],
): Record<number, T> {
  const next = { ...record };
  for (const id of evictedIds) delete next[id];
  return next;
}

export function trimRecentBotConvs(
  prev: ReadonlySet<number>,
  incoming: readonly number[],
  max = RECENT_BOT_CONV_GRACE_LIMIT,
): Set<number> {
  const safeMax = Math.max(1, Math.floor(max));
  const ordered: number[] = [];
  const seen = new Set<number>();
  for (const id of prev) {
    if (id > 0 && !seen.has(id)) {
      ordered.push(id);
      seen.add(id);
    }
  }
  for (const id of incoming) {
    if (id <= 0) continue;
    if (seen.has(id)) {
      const idx = ordered.indexOf(id);
      if (idx >= 0) ordered.splice(idx, 1);
    } else {
      seen.add(id);
    }
    ordered.push(id);
  }
  const sliced = ordered.length > safeMax ? ordered.slice(ordered.length - safeMax) : ordered;
  return new Set<number>(sliced);
}

export function mergeConvMessagesBatch(
  prev: Readonly<Record<number, ChatMessage[]>>,
  entries: readonly Pick<BatchConvMessagesEntry, 'convId' | 'list'>[],
): Record<number, ChatMessage[]> {
  const next: Record<number, ChatMessage[]> = { ...prev };
  for (const entry of entries) {
    if (entry.convId > 0) next[entry.convId] = entry.list;
  }
  return next;
}

export interface ChatBatchCommitState {
  messagesByConv: Readonly<Record<number, ChatMessage[]>>;
  queuedByConv: Readonly<Record<number, ChatMessage[]>>;
  hasMoreByConv: Readonly<Record<number, boolean>>;
  lastTurnStatusByConv: Readonly<Record<number, string>>;
  convLruOrder: readonly number[];
}

export interface ChatBatchCommitResult {
  messagesByConv: Record<number, ChatMessage[]>;
  queuedByConv: Record<number, ChatMessage[]>;
  hasMoreByConv?: Record<number, boolean>;
  lastTurnStatusByConv?: Record<number, string>;
  convLruOrder: number[];
  evictedIds: number[];
}

export function commitConvMessagesBatch(
  state: ChatBatchCommitState,
  entries: readonly BatchConvMessagesEntry[],
  projectQueued: (list: ChatMessage[]) => ChatMessage[],
  getProtectedInput: () => Omit<ProtectedConvSetInput, 'queuedByConv' | 'cachedConvIds'>,
  limit = CHAT_CONV_HISTORY_LRU_LIMIT,
): ChatBatchCommitResult | null {
  const valid = entries.filter((e) => e.convId > 0);
  if (valid.length === 0) return null;

  let nextMessages = mergeConvMessagesBatch(state.messagesByConv, valid);
  let nextQueued: Record<number, ChatMessage[]> = { ...state.queuedByConv };
  let nextHasMore: Record<number, boolean> | undefined;
  let nextLastTurnStatus: Record<number, string> | undefined;
  let nextOrder = [...state.convLruOrder];

  for (const entry of valid) {
    nextQueued[entry.convId] = projectQueued(entry.list);
    if (entry.hasMore !== undefined) {
      if (!nextHasMore) nextHasMore = { ...state.hasMoreByConv };
      nextHasMore[entry.convId] = entry.hasMore;
    }
    if (entry.lastTurnStatus !== undefined && entry.lastTurnStatus !== null) {
      if (!nextLastTurnStatus) nextLastTurnStatus = { ...state.lastTurnStatusByConv };
      nextLastTurnStatus[entry.convId] = entry.lastTurnStatus;
    }
    nextOrder = touchConvLru(nextOrder, entry.convId);
  }

  const cachedConvIds = Object.keys(nextMessages).map(Number).filter((id) => id > 0);
  if (cachedConvIds.length <= limit) {
    return {
      messagesByConv: nextMessages,
      queuedByConv: nextQueued,
      ...(nextHasMore ? { hasMoreByConv: nextHasMore } : {}),
      ...(nextLastTurnStatus ? { lastTurnStatusByConv: nextLastTurnStatus } : {}),
      convLruOrder: nextOrder,
      evictedIds: [],
    };
  }

  const protectedIds = buildProtectedConvSet({
    ...getProtectedInput(),
    queuedByConv: nextQueued,
    cachedConvIds,
  });
  const { nextOrder: evictedOrder, evictedIds } = evictColdConvHistories(
    nextOrder,
    cachedConvIds,
    protectedIds,
    limit,
  );
  if (evictedIds.length === 0) {
    return {
      messagesByConv: nextMessages,
      queuedByConv: nextQueued,
      ...(nextHasMore ? { hasMoreByConv: nextHasMore } : {}),
      ...(nextLastTurnStatus ? { lastTurnStatusByConv: nextLastTurnStatus } : {}),
      convLruOrder: evictedOrder,
      evictedIds: [],
    };
  }

  nextMessages = omitConvKeys(nextMessages, evictedIds);
  nextQueued = omitConvKeys(nextQueued, evictedIds);
  nextHasMore = omitConvKeys(nextHasMore ?? state.hasMoreByConv, evictedIds);
  nextLastTurnStatus = omitConvKeys(nextLastTurnStatus ?? state.lastTurnStatusByConv, evictedIds);
  return {
    messagesByConv: nextMessages,
    queuedByConv: nextQueued,
    hasMoreByConv: nextHasMore,
    lastTurnStatusByConv: nextLastTurnStatus,
    convLruOrder: evictedOrder,
    evictedIds,
  };
}

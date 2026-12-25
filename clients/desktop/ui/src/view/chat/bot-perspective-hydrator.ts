import { clientDiagRing } from '../../lib/client-diag-ring';
import { chatStore, type ConversationItem } from '../../stores/chat.svelte';
import {
  fetchChatHistoryPage,
  resolveLatestHistoryHasMore,
  resolveTerminalStreamMatchFromHistory,
} from '../../stores/chat_history';
import type { BatchConvMessagesEntry } from '../../stores/chat_lru';
import { mergeHistoryWithLiveStreamingInList } from '../../stores/chat_stream_sink';
import { streamStore } from '../../stores/stream.svelte';
import type { TurnStreamState } from '../../stores/stream_types';

export const BOT_PERSPECTIVE_ACTIVE_PRIORITY_LIMIT = 12;
export const BOT_PERSPECTIVE_INITIAL_HYDRATE_CAP = 16;
export const BOT_PERSPECTIVE_LOAD_MORE_HYDRATE_BATCH = 8;
export const BOT_PERSPECTIVE_HYDRATE_CONCURRENCY = 4;
export const BOT_PERSPECTIVE_RESUME_CAP = 3;
export const BOT_PERSPECTIVE_DM_HUMAN_LIMIT = 100;
export const BOT_PERSPECTIVE_OTHER_CONV_LIMIT = 40;

const lastBotHydratedAtByConv = new Map<number, number>();
chatStore.onHistoryCacheInvalidate((evicted) => {
  if (evicted === 'all') {
    lastBotHydratedAtByConv.clear();
  } else {
    for (const id of evicted) lastBotHydratedAtByConv.delete(id);
  }
});

export interface BotPerspectiveHydrateOptions {
  botId?: number;
  ttlMs?: number;
  maxConcurrency?: number;
  maxInitialConvs?: number;
  priorityCount?: number;
  getCachedCount: (convId: number) => number;
  hasActiveStream: (convId: number) => boolean;
  loadHistory: (convId: number, limit: number, ttlMs: number) => Promise<void>;
  fetchBatchPage?: (
    convId: number,
    limit: number,
    ttlMs: number,
  ) => Promise<BatchConvMessagesEntry | null>;
  commitBatch?: (entries: readonly BatchConvMessagesEntry[]) => void;
  isCancelled?: () => boolean;
}

export interface BotPerspectiveHydrateResult {
  loadedConvIds: number[];
  skippedEmptyConvIds: number[];
  pendingInitialConvIds: number[];
}

export interface DrainPendingBotHydrateOptions {
  ttlMs?: number;
  batchSize?: number;
  maxConcurrency?: number;
  getCachedCount: (convId: number) => number;
  loadHistory: (convId: number, limit: number, ttlMs: number) => Promise<void>;
  fetchBatchPage?: (
    convId: number,
    limit: number,
    ttlMs: number,
  ) => Promise<BatchConvMessagesEntry | null>;
  commitBatch?: (entries: readonly BatchConvMessagesEntry[]) => void;
  isCancelled?: () => boolean;
}

export interface DrainPendingBotHydrateResult {
  loadedConvIds: number[];
  remainingConvIds: number[];
}

export interface BotPerspectiveResumeSelectOptions {
  effectiveConvId: number;
  presenceActiveConvId?: number | null;
  getHotStream: (convId: number) => TurnStreamState | null;
  maxTargets?: number;
}

function isHumanToBotConvLocal(conv: ConversationItem | undefined): boolean {
  if (!conv || conv.isGroup) return false;
  if (conv.kind === 'dm_bot' || conv.memberBotIds.length >= 2) return false;
  return true;
}

function resolveHydrateLimit(conv: ConversationItem | undefined): number {
  return isHumanToBotConvLocal(conv)
    ? BOT_PERSPECTIVE_DM_HUMAN_LIMIT
    : BOT_PERSPECTIVE_OTHER_CONV_LIMIT;
}

function compareActiveFirst(a: ConversationItem, b: ConversationItem): number {
  const tsDiff = (b.lastMsgMs ?? 0) - (a.lastMsgMs ?? 0);
  if (tsDiff !== 0) return tsDiff;
  const seqDiff = (b.lastSeq ?? 0) - (a.lastSeq ?? 0);
  if (seqDiff !== 0) return seqDiff;
  return b.id - a.id;
}

export function collectPendingDissolvedConvIds(
  convs: readonly ConversationItem[],
  getCachedCount: (convId: number) => number,
): number[] {
  return convs
    .filter((c) => c.id > 0 && c.dissolved === true && c.lastSeq !== 0 && getCachedCount(c.id) === 0)
    .sort(compareActiveFirst)
    .map((c) => c.id);
}

export function mergePendingHydrateConvIds(
  current: readonly number[],
  incoming: readonly number[],
  getCachedCount: (convId: number) => number,
): number[] {
  const out: number[] = [];
  const seen = new Set<number>();
  for (const id of [...current, ...incoming]) {
    if (id <= 0 || seen.has(id) || getCachedCount(id) > 0) continue;
    seen.add(id);
    out.push(id);
  }
  return out;
}

export async function fetchBotHydratePage(
  convId: number,
  limit: number,
  ttlMs: number,
): Promise<BatchConvMessagesEntry | null> {
  if (convId <= 0) return null;
  if (ttlMs > 0 && chatStore.hasCachedHistory(convId)) {
    const loadedAt = lastBotHydratedAtByConv.get(convId);
    if (loadedAt !== undefined && Date.now() - loadedAt < ttlMs) return null;
  }
  try {
    const page = await fetchChatHistoryPage(convId, { limit });
    const hotBeforeSettle = streamStore.getHot(convId);
    const prevExisting = chatStore.getMessages(convId);
    const prevHasMore = Object.prototype.hasOwnProperty.call(chatStore.hasMoreByConv, convId)
      ? chatStore.hasMoreByConv[convId]
      : undefined;
    const nextItems = mergeHistoryWithLiveStreamingInList(
      prevExisting,
      page.items,
      hotBeforeSettle,
    );
    const settleTarget = resolveTerminalStreamMatchFromHistory(page, hotBeforeSettle);
    if (settleTarget) {
      streamStore.finishConv(convId, {
        finalMsgId: settleTarget.id,
        turnId: settleTarget.turnId,
        turnUid: settleTarget.turnUid,
        msgStatus: settleTarget.msgStatus,
      });
    }
    lastBotHydratedAtByConv.set(convId, Date.now());
    return {
      convId,
      list: nextItems,
      hasMore: resolveLatestHistoryHasMore({
        existing: prevExisting,
        prevHasMore,
        fetched: page.items,
        merged: nextItems,
        pageHasMore: page.hasMore,
        rawCount: page.rawCount,
        pageLimit: limit,
      }),
      lastTurnStatus: page.lastTurnStatus,
    };
  } catch {
    return null;
  }
}

async function runBoundedHydrateQueue(
  queue: readonly { convId: number; limit: number }[],
  opts: {
    ttlMs: number;
    maxConcurrency: number;
    loadHistory: (convId: number, limit: number, ttlMs: number) => Promise<void>;
    fetchBatchPage?: (
      convId: number,
      limit: number,
      ttlMs: number,
    ) => Promise<BatchConvMessagesEntry | null>;
    commitBatch?: (entries: readonly BatchConvMessagesEntry[]) => void;
    isCancelled?: () => boolean;
  },
): Promise<number[]> {
  if (queue.length === 0) return [];
  const concurrency = Math.max(1, Math.min(opts.maxConcurrency, queue.length));
  const loadedConvIds: number[] = [];

  if (opts.fetchBatchPage && opts.commitBatch) {
    for (let i = 0; i < queue.length; i += concurrency) {
      if (opts.isCancelled?.()) break;
      const wave = queue.slice(i, i + concurrency);
      const entries = await Promise.all(
        wave.map((item) => opts.fetchBatchPage!(item.convId, item.limit, opts.ttlMs).catch(() => null)),
      );
      if (opts.isCancelled?.()) break;
      const ready = entries.filter((e): e is BatchConvMessagesEntry => e !== null);
      if (ready.length > 0) opts.commitBatch(ready);
      for (const item of wave) loadedConvIds.push(item.convId);
    }
    return loadedConvIds;
  }

  let cursor = 0;
  const runWorker = async (): Promise<void> => {
    while (cursor < queue.length) {
      if (opts.isCancelled?.()) return;
      const item = queue[cursor++];
      if (!item) return;
      await opts.loadHistory(item.convId, item.limit, opts.ttlMs).catch(() => undefined);
      loadedConvIds.push(item.convId);
    }
  };
  await Promise.all(Array.from({ length: concurrency }, () => runWorker()));
  return loadedConvIds;
}

/**
 * Active-first bounded-concurrency 5911 history hydrator for Bot perspective.
 * - Skips confirmed empty conversations (lastSeq === 0 && cached === 0 && !activeStream).
 * - Hydrates ONLY top `maxInitialConvs` (default 16) active non-dissolved conversations immediately.
 * - Queues remaining cold active conversations and cold non-empty dissolved conversations in
 *   `pendingInitialConvIds` for on-demand Tier-2 drain (never fetching dissolved history on mount).
 */
export async function hydrateBotPerspectiveHistory(
  convs: readonly ConversationItem[],
  opts: BotPerspectiveHydrateOptions,
): Promise<BotPerspectiveHydrateResult> {
  const skippedEmptyConvIds: number[] = [];
  const activeCandidates: ConversationItem[] = [];
  const dissolvedCandidates: ConversationItem[] = [];

  for (const conv of convs) {
    if (conv.id <= 0) continue;
    const isConfirmedEmpty =
      conv.lastSeq === 0 &&
      opts.getCachedCount(conv.id) === 0 &&
      !opts.hasActiveStream(conv.id);
    if (isConfirmedEmpty) {
      skippedEmptyConvIds.push(conv.id);
      continue;
    }
    if (conv.dissolved === true) dissolvedCandidates.push(conv);
    else activeCandidates.push(conv);
  }

  const activeOrdered = [...activeCandidates].sort(compareActiveFirst);
  const dissolvedOrdered = [...dissolvedCandidates].sort(compareActiveFirst);
  const maxInitial = Math.max(1, opts.maxInitialConvs ?? BOT_PERSPECTIVE_INITIAL_HYDRATE_CAP);
  const initialBatch = activeOrdered.slice(0, maxInitial);
  const pendingInitialConvIds = [
    ...activeOrdered.slice(maxInitial),
    ...dissolvedOrdered,
  ]
    .filter((c) => opts.getCachedCount(c.id) === 0)
    .map((c) => c.id);

  if (initialBatch.length === 0) {
    return { loadedConvIds: [], skippedEmptyConvIds, pendingInitialConvIds };
  }

  const ttlMs = opts.ttlMs ?? 15_000;
  const startedAt = Date.now();
  const loadedConvIds = await runBoundedHydrateQueue(
    initialBatch.map((item) => ({ convId: item.id, limit: resolveHydrateLimit(item) })),
    {
      ttlMs,
      maxConcurrency: opts.maxConcurrency ?? BOT_PERSPECTIVE_HYDRATE_CONCURRENCY,
      loadHistory: opts.loadHistory,
      fetchBatchPage: opts.fetchBatchPage,
      commitBatch: opts.commitBatch,
      isCancelled: opts.isCancelled,
    },
  );

  if (loadedConvIds.length > 0) {
    clientDiagRing.record(
      'CLI_STRM',
      6,
      'BOT_HYDRATE',
      {
        ...(opts.botId ? { bot: opts.botId } : {}),
        count: loadedConvIds.length,
        ms: Math.max(0, Date.now() - startedAt),
      },
      { coalesceKey: `bot:${opts.botId ?? 0}` },
    );
  }

  return { loadedConvIds, skippedEmptyConvIds, pendingInitialConvIds };
}

/**
 * Drains up to `batchSize` (default 8) cold conversations from `pendingConvIds`
 * via first-page 5911 history fetch (NOT loadOlderHistory, since cold convs have no beforeSeq yet).
 */
export async function drainPendingBotHydrateBatch(
  pendingConvIds: readonly number[],
  convById: ReadonlyMap<number, ConversationItem>,
  opts: DrainPendingBotHydrateOptions,
): Promise<DrainPendingBotHydrateResult> {
  if (pendingConvIds.length === 0) {
    return { loadedConvIds: [], remainingConvIds: [] };
  }
  const batchSize = Math.max(1, opts.batchSize ?? BOT_PERSPECTIVE_LOAD_MORE_HYDRATE_BATCH);
  const nextBatch = pendingConvIds.slice(0, batchSize);
  const remainingConvIds = pendingConvIds.slice(batchSize);
  const coldQueue = nextBatch
    .filter((cid) => cid > 0 && opts.getCachedCount(cid) === 0)
    .map((cid) => ({ convId: cid, limit: resolveHydrateLimit(convById.get(cid)) }));
  if (coldQueue.length === 0) {
    return { loadedConvIds: [], remainingConvIds };
  }
  const loadedConvIds = await runBoundedHydrateQueue(coldQueue, {
    ttlMs: opts.ttlMs ?? 15_000,
    maxConcurrency: opts.maxConcurrency ?? BOT_PERSPECTIVE_HYDRATE_CONCURRENCY,
    loadHistory: opts.loadHistory,
    fetchBatchPage: opts.fetchBatchPage,
    commitBatch: opts.commitBatch,
    isCancelled: opts.isCancelled,
  });
  return { loadedConvIds, remainingConvIds };
}

/**
 * Selects strictly bounded 5929 stream resume targets for Bot perspective (hard cap <= 3),
 * decoupling passive push whitelist from active RPC probe fan-out.
 */
export function selectBotPerspectiveResumeTargets(
  convs: readonly ConversationItem[],
  opts: BotPerspectiveResumeSelectOptions,
): number[] {
  const cap = Math.max(1, opts.maxTargets ?? BOT_PERSPECTIVE_RESUME_CAP);
  const presenceConvId =
    opts.presenceActiveConvId && opts.presenceActiveConvId > 0 ? opts.presenceActiveConvId : 0;
  const effectiveConvId = opts.effectiveConvId > 0 ? opts.effectiveConvId : 0;

  const urgent: number[] = [];
  const secondary: number[] = [];
  const seen = new Set<number>();

  const pushUnique = (target: number[], cid: number): void => {
    if (cid <= 0 || seen.has(cid)) return;
    seen.add(cid);
    target.push(cid);
  };

  for (const conv of convs) {
    const cid = conv.id;
    if (cid <= 0) continue;
    const st = opts.getHotStream(cid);
    const needsHydrate = Boolean(
      st?.needsHydrate || st?.lightweightOnly || st?.backgroundDeferred,
    );
    const isActive = st?.active === true;
    if (needsHydrate || isActive || cid === presenceConvId) {
      pushUnique(urgent, cid);
    } else if (cid === effectiveConvId) {
      pushUnique(secondary, cid);
    }
  }

  if (presenceConvId > 0 && convs.some((c) => c.id === presenceConvId)) {
    pushUnique(urgent, presenceConvId);
  }
  if (effectiveConvId > 0 && convs.some((c) => c.id === effectiveConvId)) {
    pushUnique(secondary, effectiveConvId);
  }

  return [...urgent, ...secondary].slice(0, cap);
}

/**
 * Loads older history for up to `maxCount` (default 2) boundary conversations
 * in Bot perspective without bloating ChatPane.svelte.
 */
export async function loadOlderBotPerspectiveHistory(
  convIds: readonly number[],
  loadOlder: (convId: number, limit: number) => Promise<number>,
  limit = 60,
): Promise<number> {
  if (convIds.length === 0) return 0;
  const counts = await Promise.all(convIds.map((cid) => loadOlder(cid, limit)));
  return counts.reduce((sum, n) => sum + n, 0);
}

export function launchBotPerspectiveHydration(opts: {
  projId: number;
  botId: number;
  ttlMs: number;
  hostGen: number;
  getHostGen: () => number;
  getActiveConvs: () => readonly ConversationItem[];
  getAllBotConvs: () => readonly ConversationItem[];
  getCachedCount: (convId: number) => number;
  hasActiveStream: (convId: number) => boolean;
  loadHistoryFallback: (convId: number, limit: number, ttlMs: number) => Promise<void>;
  ensureDissolvedLoaded: (projId: number) => Promise<boolean>;
  getPendingIds: () => readonly number[];
  setPendingIds: (next: number[]) => void;
}): () => void {
  let cancelled = false;
  const isStale = (): boolean => cancelled || opts.getHostGen() !== opts.hostGen;
  void hydrateBotPerspectiveHistory(opts.getActiveConvs(), {
    botId: opts.botId,
    ttlMs: opts.ttlMs,
    isCancelled: isStale,
    getCachedCount: opts.getCachedCount,
    hasActiveStream: opts.hasActiveStream,
    loadHistory: opts.loadHistoryFallback,
    fetchBatchPage: fetchBotHydratePage,
    commitBatch: (entries) => {
      chatStore.setConvMessagesBatch(entries);
      chatStore.markRecentBotConvs(entries.map((e) => e.convId));
    },
  }).then((res) => {
    if (isStale()) return;
    if (res.loadedConvIds.length > 0) chatStore.markRecentBotConvs(res.loadedConvIds);
    opts.setPendingIds(
      mergePendingHydrateConvIds(opts.getPendingIds(), res.pendingInitialConvIds, opts.getCachedCount),
    );
  });
  void opts.ensureDissolvedLoaded(opts.projId).then(() => {
    if (isStale()) return;
    const dissolvedIds = collectPendingDissolvedConvIds(opts.getAllBotConvs(), opts.getCachedCount);
    if (dissolvedIds.length > 0) {
      opts.setPendingIds(
        mergePendingHydrateConvIds(opts.getPendingIds(), dissolvedIds, opts.getCachedCount),
      );
    }
  });
  return () => {
    cancelled = true;
  };
}

export interface BotPerspectiveDrainBatchResult {
  loadedConvIds: number[];
  remainingConvIds: number[];
  aborted: boolean;
}

export async function runBotPerspectiveDrainBatch(opts: {
  pendingIds: readonly number[];
  convs: readonly ConversationItem[];
  ttlMs: number;
  hostGen: number;
  getHostGen: () => number;
  loadHistoryFallback: (convId: number, limit: number, ttlMs: number) => Promise<void>;
}): Promise<BotPerspectiveDrainBatchResult> {
  const convById = new Map(opts.convs.map((c) => [c.id, c]));
  const res = await drainPendingBotHydrateBatch(opts.pendingIds, convById, {
    ttlMs: opts.ttlMs,
    getCachedCount: (cid) => chatStore.getMessages(cid).length,
    loadHistory: opts.loadHistoryFallback,
    fetchBatchPage: fetchBotHydratePage,
    commitBatch: (entries) => {
      chatStore.setConvMessagesBatch(entries);
      chatStore.markRecentBotConvs(entries.map((e) => e.convId));
    },
    isCancelled: () => opts.getHostGen() !== opts.hostGen,
  });
  if (opts.getHostGen() !== opts.hostGen) {
    return { loadedConvIds: [], remainingConvIds: [], aborted: true };
  }
  if (res.loadedConvIds.length > 0) chatStore.markRecentBotConvs(res.loadedConvIds);
  return { ...res, aborted: false };
}

export async function executeBotPerspectiveLoadMoreTop(opts: {
  hiddenCount: number;
  windowStep: number;
  pendingIds: readonly number[];
  loadingPending: boolean;
  convs: readonly ConversationItem[];
  ttlMs: number;
  hostGen: number;
  getHostGen: () => number;
  getCombinedCount: () => number;
  pickOldestConvIds: () => number[];
  loadHistoryFallback: (convId: number, limit: number, ttlMs: number) => Promise<void>;
  setLoadingPending: (loading: boolean) => void;
  setPendingIds: (next: number[]) => void;
  expandRenderLimit: (delta: number) => void;
}): Promise<number> {
  if (opts.hiddenCount > 0) {
    const revealed = Math.min(opts.windowStep, opts.hiddenCount);
    opts.expandRenderLimit(opts.windowStep);
    return revealed;
  }
  if (opts.pendingIds.length > 0) {
    if (opts.loadingPending) return 0;
    opts.setLoadingPending(true);
    const beforeTotal = opts.getCombinedCount();
    try {
      const res = await runBotPerspectiveDrainBatch({
        pendingIds: opts.pendingIds,
        convs: opts.convs,
        ttlMs: opts.ttlMs,
        hostGen: opts.hostGen,
        getHostGen: opts.getHostGen,
        loadHistoryFallback: opts.loadHistoryFallback,
      });
      if (res.aborted) return 0;
      opts.setPendingIds(res.remainingConvIds);
      const added = Math.max(0, opts.getCombinedCount() - beforeTotal);
      opts.expandRenderLimit(opts.windowStep);
      return added > 0 ? added : res.loadedConvIds.length;
    } finally {
      opts.setLoadingPending(false);
    }
  }
  const added = await loadOlderBotPerspectiveHistory(
    opts.pickOldestConvIds(),
    (cid, lim) => chatStore.loadOlderHistory(cid, lim),
  );
  if (added > 0) opts.expandRenderLimit(added);
  return added;
}

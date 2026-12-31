import { chatStore, type ConversationItem } from '../../bindings/chat.svelte';
import type { TurnStreamState } from '../../bindings/stream_types';
import { hydrateBotTimeline5938 } from './bot_perspective';

export const BOT_PERSPECTIVE_INITIAL_HYDRATE_CAP = 16;
export const BOT_PERSPECTIVE_LOAD_MORE_HYDRATE_BATCH = 8;
export const BOT_PERSPECTIVE_RESUME_CAP = 3;

export function selectBotPerspectiveResumeTargets(convs: readonly ConversationItem[], opts: { effectiveConvId: number; presenceActiveConvId?: number | null; getHotStream: (convId: number) => TurnStreamState | null; maxTargets?: number }): number[] {
  const cap = Math.max(1, opts.maxTargets ?? BOT_PERSPECTIVE_RESUME_CAP), urgent: number[] = [], secondary: number[] = [];
  const push = (arr: number[], cid: number): void => { if (cid > 0 && !urgent.includes(cid) && !secondary.includes(cid)) arr.push(cid); };
  for (const c of convs) {
    const st = opts.getHotStream(c.id);
    if (st?.active || st?.needsHydrate || st?.lightweightOnly || st?.backgroundDeferred || c.id === opts.presenceActiveConvId) push(urgent, c.id);
    else if (c.id === opts.effectiveConvId) push(secondary, c.id);
  }
  return [...urgent, ...secondary].slice(0, cap);
}
export function launchBotPerspectiveHydration(opts: {
  projId: number; botId: number; ttlMs: number; hostGen: number; getHostGen: () => number; getActiveConvs: () => readonly ConversationItem[];
  getAllBotConvs: () => readonly ConversationItem[]; getCachedCount: (convId: number) => number; hasActiveStream: (convId: number) => boolean;
  loadHistoryFallback: (convId: number, limit: number, ttlMs: number) => Promise<void>; ensureDissolvedLoaded: (projId: number) => Promise<boolean>;
  getPendingIds: () => readonly number[]; setPendingIds: (next: number[]) => void;
}): () => void {
  let cancelled = false;
  const isStale = (): boolean => cancelled || opts.getHostGen() !== opts.hostGen;
  void hydrateBotTimeline5938({ projId: opts.projId, botId: opts.botId, ttlMs: opts.ttlMs, isStale, activeConvs: opts.getActiveConvs(), getCachedCount: opts.getCachedCount, hasActiveStream: opts.hasActiveStream, loadHistoryFallback: opts.loadHistoryFallback });
  void opts.ensureDissolvedLoaded(opts.projId).then(() => {
    if (isStale()) return;
    const dissolved = opts.getAllBotConvs().filter((c) => c.dissolved && c.id > 0 && c.lastSeq !== 0 && opts.getCachedCount(c.id) === 0).map((c) => c.id);
    if (dissolved.length > 0) opts.setPendingIds(Array.from(new Set([...opts.getPendingIds(), ...dissolved])));
  });
  return () => { cancelled = true; };
}
export async function executeBotPerspectiveLoadMoreTop(opts: {
  hiddenCount: number; windowStep: number; pendingIds: readonly number[]; loadingPending: boolean; convs: readonly ConversationItem[];
  ttlMs: number; hostGen: number; getHostGen: () => number; getCombinedCount: () => number; pickOldestConvIds: () => number[];
  loadHistoryFallback: (convId: number, limit: number, ttlMs: number) => Promise<void>; setLoadingPending: (loading: boolean) => void; setPendingIds: (next: number[]) => void; expandRenderLimit: (delta: number) => void;
}): Promise<number> {
  if (opts.hiddenCount > 0) return (opts.expandRenderLimit(opts.windowStep), Math.min(opts.windowStep, opts.hiddenCount));
  if (opts.pendingIds.length > 0 && !opts.loadingPending) {
    opts.setLoadingPending(true);
    const batch = opts.pendingIds.slice(0, BOT_PERSPECTIVE_LOAD_MORE_HYDRATE_BATCH), rest = opts.pendingIds.slice(BOT_PERSPECTIVE_LOAD_MORE_HYDRATE_BATCH);
    try {
      await Promise.all(batch.map((cid) => opts.loadHistoryFallback(cid, 40, opts.ttlMs).catch(() => undefined)));
      if (opts.getHostGen() !== opts.hostGen) return 0;
      opts.setPendingIds(rest);
      opts.expandRenderLimit(opts.windowStep);
      return batch.length;
    } finally { opts.setLoadingPending(false); }
  }
  const added = (await Promise.all(opts.pickOldestConvIds().map((cid) => chatStore.loadOlderHistory(cid, 60)))).reduce((s, n) => s + n, 0);
  if (added > 0) opts.expandRenderLimit(added);
  return added;
}

/**
 * DOM-side capture & settle helpers for cross-shell reading anchor restoration (`F2`).
 * Delegates ALL persistent state to the canonical SSOT `bindings/reading_anchor`
 * (backed by `@botflow/core/state/chat/reading_anchor.ts`).
 */
import type { Snippet } from 'svelte';
import type { ChatTimelineMsg } from './chat_timeline_merge';
import {
  clampAnchorOffsetRatio,
  findAnchorIndexInItems,
  parseReadingAnchorMsgId,
  readingAnchorStore,
  resolveRestoredAnchorOffsetPx,
  type ReadingAnchorMode,
  type ReadingAnchorSnapshot,
} from '../../bindings/reading_anchor';
import { captureTopVisibleAnchor, computeFlowFirstVisibleIndex } from './virtual_list_helper';

export interface VirtualMessageListProps {
  items: readonly ChatTimelineMsg[];
  convId?: number;
  listKey?: string;
  viewportHeight?: number;
  hasMoreTop?: boolean;
  loadingMoreTop?: boolean;
  containerTestId?: string;
  containerClass?: string;
  onLoadMoreTop?: () => Promise<number> | number;
  onVisibleIndexChange?: (index: number) => void;
  onPinnedChange?: (pinned: boolean) => void;
  onFarFromBottomChange?: (far: boolean) => void;
  renderItem?: Snippet<[ChatTimelineMsg, number]>;
  emptySnippet?: Snippet;
  footerSnippet?: Snippet;
}

export {
  findAnchorIndexInItems,
  readingAnchorStore,
  resolveRestoredAnchorOffsetPx,
  type ReadingAnchorMode,
  type ReadingAnchorSnapshot,
};

export function captureReadingAnchorSnapshot(opts: {
  container: HTMLElement | undefined;
  flowEl: HTMLElement | undefined;
  convId: number;
  pinned: boolean;
  items: readonly { key: string; id?: number }[];
  fallbackIndex?: number;
}): ReadingAnchorSnapshot | null {
  const { container, flowEl, convId, pinned, items, fallbackIndex = 0 } = opts;
  if (!Number.isFinite(convId) || convId <= 0) return null;
  if (pinned) {
    return { convId, mode: 'pinned', anchorMsgId: 0, anchorMsgKey: '', anchorOffsetPx: 0, anchorOffsetRatio: 0, updatedAtMs: Date.now() };
  }
  if (items.length === 0) return null;
  if (container && (!container.isConnected || (container.clientHeight === 0 && container.getBoundingClientRect().height === 0))) {
    return null;
  }
  const topAnchor = container ? captureTopVisibleAnchor(container) : null;
  let msgKey = topAnchor?.msgKey ?? '';
  const topOffsetPx = topAnchor?.topOffsetPx ?? 0;
  let matchedItem = msgKey ? items.find((it) => it.key === msgKey) : undefined;
  if (!matchedItem) {
    const hasLaidOutFlowRow = Boolean(flowEl && Array.from(flowEl.querySelectorAll<HTMLElement>('[data-msg-index]')).some((r) => r.offsetHeight > 0));
    if (!hasLaidOutFlowRow) return null;
    const visIdx = container
      ? computeFlowFirstVisibleIndex(flowEl, items.length, container.scrollTop)
      : Math.max(0, Math.min(items.length - 1, fallbackIndex));
    matchedItem = items[Math.max(0, Math.min(items.length - 1, visIdx))];
    if (matchedItem) msgKey = matchedItem.key;
  }
  if (!matchedItem && !msgKey) return null;
  const anchorMsgId = matchedItem?.id && matchedItem.id > 0 ? matchedItem.id : parseReadingAnchorMsgId(msgKey);
  const viewH = container && container.clientHeight > 0 ? container.clientHeight : 0;
  return {
    convId,
    mode: 'reading',
    anchorMsgId,
    anchorMsgKey: msgKey || (anchorMsgId > 0 ? `msg:${anchorMsgId}` : ''),
    anchorOffsetPx: Math.round(topOffsetPx),
    anchorOffsetRatio: viewH > 0 ? clampAnchorOffsetRatio(topOffsetPx / viewH) : 0,
    updatedAtMs: Date.now(),
  };
}

export function persistReadingAnchorSnapshot(
  opts: Parameters<typeof captureReadingAnchorSnapshot>[0] & { fallbackIndex: number; lastSaved: ReadingAnchorSnapshot | null },
): ReadingAnchorSnapshot | null {
  if (opts.convId <= 0) return opts.lastSaved;
  const snap = captureReadingAnchorSnapshot(opts);
  if (snap) {
    readingAnchorStore.save(snap);
    return snap;
  }
  if (!opts.pinned && opts.lastSaved?.convId === opts.convId) {
    readingAnchorStore.save(opts.lastSaved);
    return opts.lastSaved;
  }
  if (!opts.pinned && opts.items.length > 0) {
    const it = opts.items[Math.max(0, Math.min(opts.items.length - 1, opts.fallbackIndex))];
    if (it) {
      const fb: ReadingAnchorSnapshot = { convId: opts.convId, mode: 'reading', anchorMsgId: Number(it.id) || 0, anchorMsgKey: it.key, anchorOffsetPx: 0, anchorOffsetRatio: 0, updatedAtMs: Date.now() };
      readingAnchorStore.save(fb);
      return fb;
    }
  }
  return opts.lastSaved;
}

export function escapeMsgKeySelector(raw: string): string {
  return typeof CSS !== 'undefined' && typeof CSS.escape === 'function' ? CSS.escape(raw) : raw.replace(/["\\]/g, '\\$&');
}

export function resolveRestoredAnchorStep(opts: {
  el: HTMLDivElement;
  target: ReadingAnchorSnapshot;
  items: readonly { key: string; id?: number }[];
}): { idx: number; msgKey: string; desiredOffsetPx: number; rowFound: boolean } | null {
  const idx = findAnchorIndexInItems(opts.items, opts.target);
  if (idx < 0) return null;
  const matched = opts.items[idx]!;
  const desiredOffsetPx = resolveRestoredAnchorOffsetPx(opts.target, opts.el.clientHeight);
  const row = opts.el.querySelector<HTMLElement>(`[data-msg-key="${escapeMsgKeySelector(matched.key)}"]`);
  return { idx, msgKey: matched.key, desiredOffsetPx, rowFound: Boolean(row) };
}

export function resolveInitialAnchorState(
  convId: number,
  items: readonly { key: string; id?: number }[],
): { saved: ReadingAnchorSnapshot | null; anchorIdx: number } {
  const saved = convId > 0 ? readingAnchorStore.getReadingAnchor(convId) : null;
  return { saved, anchorIdx: saved ? findAnchorIndexInItems(items, saved) : -1 };
}

export function scheduleTwoFrameSettle(cb: () => void): () => void {
  if (typeof globalThis.requestAnimationFrame !== 'function') return () => undefined;
  let raf1: number | null = null;
  let raf2: number | null = null;
  raf1 = globalThis.requestAnimationFrame(() => {
    raf1 = null;
    cb();
    raf2 = globalThis.requestAnimationFrame(() => {
      raf2 = null;
      cb();
    });
  });
  return () => {
    if (raf1 !== null && typeof globalThis.cancelAnimationFrame === 'function') globalThis.cancelAnimationFrame(raf1);
    if (raf2 !== null && typeof globalThis.cancelAnimationFrame === 'function') globalThis.cancelAnimationFrame(raf2);
    raf1 = null;
    raf2 = null;
  };
}

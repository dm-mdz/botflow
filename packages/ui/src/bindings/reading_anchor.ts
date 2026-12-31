/**
 * Thin bindings-layer SSOT bridge over `@botflow/core/state/chat` `chatReadingAnchorStore` (`F2`).
 * Bridges L1 pure state into UI components (`l3_shared` / `l3_compact`) with ZERO duplicate
 * in-memory state maps and 100% BF-ARCH-21 compliance.
 */
import {
  chatReadingAnchorStore,
  clampAnchorOffsetRatio,
  parseReadingAnchorMsgId,
  resolveReadingAnchorIndex,
  resolveRestoredAnchorOffsetPx,
  type ChatReadingAnchor,
} from '@botflow/core/state/chat';

export type ReadingAnchorMode = 'pinned' | 'reading';

export interface ReadingAnchorSnapshot {
  readonly convId: number;
  readonly mode: ReadingAnchorMode;
  readonly anchorMsgId: number;
  readonly anchorMsgKey: string;
  readonly anchorOffsetPx: number;
  readonly anchorOffsetRatio: number;
  readonly updatedAtMs: number;
}

function toSnapshot(anchor: ChatReadingAnchor | null): ReadingAnchorSnapshot | null {
  if (!anchor) return null;
  return {
    convId: anchor.convId,
    mode: anchor.pinnedToBottom ? 'pinned' : 'reading',
    anchorMsgId: anchor.pinnedToBottom ? 0 : anchor.msgId,
    anchorMsgKey: anchor.pinnedToBottom ? '' : anchor.msgKey,
    anchorOffsetPx: anchor.pinnedToBottom ? 0 : anchor.topOffsetPx,
    anchorOffsetRatio: anchor.pinnedToBottom ? 0 : anchor.offsetRatio,
    updatedAtMs: anchor.updatedAtMs,
  };
}

export const readingAnchorStore = {
  save(snapshot: ReadingAnchorSnapshot): void {
    chatReadingAnchorStore.save({
      convId: snapshot.convId,
      msgKey: snapshot.anchorMsgKey,
      msgId: snapshot.anchorMsgId,
      topOffsetPx: snapshot.anchorOffsetPx,
      offsetRatio: snapshot.anchorOffsetRatio,
      pinnedToBottom: snapshot.mode === 'pinned',
      nowMs: snapshot.updatedAtMs || Date.now(),
    });
  },

  get(convId: number): ReadingAnchorSnapshot | null {
    return toSnapshot(chatReadingAnchorStore.getRaw(convId));
  },

  getReadingAnchor(convId: number): ReadingAnchorSnapshot | null {
    return toSnapshot(chatReadingAnchorStore.get(convId));
  },

  clear(convId: number): void {
    chatReadingAnchorStore.clear(convId);
  },

  reset(): void {
    chatReadingAnchorStore.clearAll();
  },
};

export function findAnchorIndexInItems(
  items: readonly { key: string; id?: number }[],
  anchor: { anchorMsgKey?: string; anchorMsgId?: number } | null | undefined,
): number {
  if (!anchor || items.length === 0) return -1;
  return resolveReadingAnchorIndex(items, {
    convId: 1,
    msgKey: (anchor.anchorMsgKey ?? '').trim(),
    msgId: anchor.anchorMsgId ?? parseReadingAnchorMsgId(anchor.anchorMsgKey ?? ''),
    topOffsetPx: 0,
    offsetRatio: 0,
    pinnedToBottom: false,
    updatedAtMs: 0,
  });
}

export { clampAnchorOffsetRatio, parseReadingAnchorMsgId, resolveRestoredAnchorOffsetPx };

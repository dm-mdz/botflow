/**
 * L1 Chat domain: single-source persistent per-conversation reading anchor registry across
 * `CompactShell <-> WideShell` rotation unmount/remount (`F2` / `M06` / `TC-PH-01..04`).
 * Pure TS, zero DOM / Svelte / RPC dependencies.
 */

export interface ChatReadingAnchor {
  readonly convId: number;
  readonly msgKey: string;
  readonly msgId: number;
  readonly topOffsetPx: number;
  readonly offsetRatio: number;
  readonly pinnedToBottom: boolean;
  readonly updatedAtMs: number;
}

export interface SaveChatReadingAnchorInput {
  readonly convId: number;
  readonly msgKey: string;
  readonly msgId?: number;
  readonly topOffsetPx?: number;
  readonly offsetRatio?: number;
  readonly pinnedToBottom?: boolean;
  readonly nowMs?: number;
}

export interface ReadingAnchorItemLike {
  readonly key: string;
  readonly id?: number;
}

export function clampAnchorOffsetRatio(raw: number): number {
  if (!Number.isFinite(raw)) return 0;
  return Math.max(-0.5, Math.min(0.95, raw));
}

export function parseReadingAnchorMsgId(msgKey: string): number {
  const clean = String(msgKey ?? '').trim();
  if (!clean) return 0;
  const stripped = clean.startsWith('msg:') ? clean.slice(4) : clean;
  const parsed = Number(stripped);
  return Number.isFinite(parsed) && parsed > 0 ? Math.trunc(parsed) : 0;
}

/**
 * Returns true iff `msgKey` resolves to a valid item in `items` that is strictly NOT the tail row.
 */
export function isNonTailReadingAnchor(
  items: readonly ReadingAnchorItemLike[],
  msgKey: string,
): boolean {
  if (items.length <= 1) return false;
  const clean = String(msgKey ?? '').trim();
  if (!clean) return false;
  const targetId = parseReadingAnchorMsgId(clean);
  const idx = items.findIndex(
    (item) => item.key === clean || (targetId > 0 && item.id === targetId),
  );
  return idx >= 0 && idx < items.length - 1;
}

/**
 * Resolves the index in `items` to restore for a persisted non-tail `anchor`.
 * Returns `-1` when no non-tail anchor is active or the item is absent.
 */
export function resolveReadingAnchorIndex(
  items: readonly ReadingAnchorItemLike[],
  anchor: ChatReadingAnchor | null,
): number {
  if (!anchor || anchor.pinnedToBottom || items.length === 0) return -1;
  if (anchor.msgKey) {
    const byKey = items.findIndex((item) => item.key === anchor.msgKey);
    if (byKey >= 0) return byKey;
  }
  if (anchor.msgId > 0) {
    return items.findIndex((item) => item.id === anchor.msgId);
  }
  return -1;
}

export interface ReadingAnchorOffsetLike {
  readonly topOffsetPx?: number;
  readonly anchorOffsetPx?: number;
  readonly offsetRatio?: number;
  readonly anchorOffsetRatio?: number;
}

export function resolveRestoredAnchorOffsetPx(
  anchor: ReadingAnchorOffsetLike,
  clientHeight: number,
): number {
  const rawOffset = anchor.topOffsetPx ?? anchor.anchorOffsetPx ?? 0;
  const rawRatio = anchor.offsetRatio ?? anchor.anchorOffsetRatio ?? 0;
  if (!(clientHeight > 0)) {
    return Number.isFinite(rawOffset) ? Math.max(0, rawOffset) : 0;
  }
  const maxSafeOffset = Math.max(0, clientHeight - 28);
  const ratioPx = Math.round(clampAnchorOffsetRatio(rawRatio) * clientHeight);
  if (Number.isFinite(rawOffset) && rawOffset >= 0 && rawOffset <= maxSafeOffset) {
    return rawOffset;
  }
  return Math.max(0, Math.min(maxSafeOffset, ratioPx));
}

export interface ChatReadingAnchorStore {
  save(input: SaveChatReadingAnchorInput): ChatReadingAnchor | null;
  get(convId: number): ChatReadingAnchor | null;
  getRaw(convId: number): ChatReadingAnchor | null;
  clear(convId: number): void;
  clearAll(): void;
  size(): number;
}

export function createChatReadingAnchorStore(): ChatReadingAnchorStore {
  const byConv = new Map<number, ChatReadingAnchor>();

  return {
    save(input) {
      const convId = Math.trunc(Number(input.convId));
      if (!Number.isFinite(convId) || convId <= 0) return null;
      const nowMs =
        typeof input.nowMs === 'number' && Number.isFinite(input.nowMs)
          ? Math.trunc(input.nowMs)
          : Date.now();
      if (input.pinnedToBottom === true) {
        const pinned: ChatReadingAnchor = {
          convId,
          msgKey: String(input.msgKey ?? '').trim(),
          msgId:
            input.msgId && input.msgId > 0
              ? Math.trunc(input.msgId)
              : parseReadingAnchorMsgId(input.msgKey),
          topOffsetPx: 0,
          offsetRatio: 0,
          pinnedToBottom: true,
          updatedAtMs: nowMs,
        };
        byConv.set(convId, pinned);
        return pinned;
      }
      const cleanKey = String(input.msgKey ?? '').trim();
      const msgId =
        typeof input.msgId === 'number' && Number.isFinite(input.msgId) && input.msgId > 0
          ? Math.trunc(input.msgId)
          : parseReadingAnchorMsgId(cleanKey);
      if (!cleanKey && msgId <= 0) return null;
      const resolvedKey = cleanKey || `msg:${msgId}`;
      const topOffsetPx =
        typeof input.topOffsetPx === 'number' && Number.isFinite(input.topOffsetPx)
          ? Math.round(input.topOffsetPx * 10) / 10
          : 0;
      const offsetRatio = clampAnchorOffsetRatio(input.offsetRatio ?? 0);
      const entry: ChatReadingAnchor = {
        convId,
        msgKey: resolvedKey,
        msgId,
        topOffsetPx,
        offsetRatio,
        pinnedToBottom: false,
        updatedAtMs: nowMs,
      };
      byConv.set(convId, entry);
      return entry;
    },

    get(convId) {
      const entry = byConv.get(Math.trunc(Number(convId)));
      if (!entry || entry.pinnedToBottom) return null;
      return entry;
    },

    getRaw(convId) {
      return byConv.get(Math.trunc(Number(convId))) ?? null;
    },

    clear(convId) {
      byConv.delete(Math.trunc(Number(convId)));
    },

    clearAll() {
      byConv.clear();
    },

    size() {
      return byConv.size;
    },
  };
}

export const chatReadingAnchorStore: ChatReadingAnchorStore = createChatReadingAnchorStore();

export function saveChatReadingAnchor(input: SaveChatReadingAnchorInput): ChatReadingAnchor | null {
  return chatReadingAnchorStore.save(input);
}

export function getChatReadingAnchor(convId: number): ChatReadingAnchor | null {
  return chatReadingAnchorStore.get(convId);
}

export function clearAllChatReadingAnchors(): void {
  chatReadingAnchorStore.clearAll();
}

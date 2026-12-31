export type ListDropPosition = 'before' | 'after';
export type ListDragAxis = 'vertical' | 'horizontal';

export interface ListDropRectLike {
  top: number;
  height: number;
  left: number;
  width: number;
}

export interface ListDropResolution<T extends string | number> {
  targetId: T;
  position: ListDropPosition;
  nextIds: T[];
}

/**
 * Pure list reorder calculation: places `draggedId` immediately before or after `targetId`.
 * Returns `null` when either ID is missing, identical, or the resulting order is a no-op.
 */
export function computeListReorderedIds<T extends string | number>(
  ids: readonly T[],
  draggedId: T,
  targetId: T,
  position: ListDropPosition,
): T[] | null {
  if (draggedId === targetId) return null;
  if (!ids.includes(draggedId) || !ids.includes(targetId)) return null;
  const rest = ids.filter((id) => id !== draggedId);
  const targetIdx = rest.indexOf(targetId);
  if (targetIdx < 0) return null;
  const insertIdx = position === 'before' ? targetIdx : targetIdx + 1;
  const next = [...rest.slice(0, insertIdx), draggedId, ...rest.slice(insertIdx)];
  if (next.length === ids.length && next.every((id, i) => id === ids[i])) {
    return null;
  }
  return next;
}

/**
 * Resolves raw pointer half (`before` vs `after`) relative to `rect` along `axis`.
 * Falls back to `clientY > 0` / `clientX > 0` when rect is zero-sized (e.g. jsdom synthetic events).
 */
export function resolveRawPointerPosition(
  ev: Pick<DragEvent, 'clientX' | 'clientY'>,
  rect: ListDropRectLike | null | undefined,
  axis: ListDragAxis,
): ListDropPosition {
  if (axis === 'vertical') {
    if (rect && rect.height > 0) {
      return ev.clientY < rect.top + rect.height / 2 ? 'before' : 'after';
    }
    return ev.clientY > 0 ? 'after' : 'before';
  }
  if (rect && rect.width > 0) {
    return ev.clientX < rect.left + rect.width / 2 ? 'before' : 'after';
  }
  return ev.clientX > 0 ? 'after' : 'before';
}

/**
 * WYSIWYG drop resolver:
 * - Returns `null` for self-drop or out-of-list IDs (never shows a fake indicator).
 * - If `rawPosition` produces a real reorder, preserves it (keeps fine before/after control for non-adjacent moves).
 * - If `rawPosition` lands on the adjacent no-op half (e.g. dragging item[i] onto upper half of item[i+1]),
 *   automatically flips to the effective opposite side (`after`), eliminating the 50% dead zone while
 *   guaranteeing every lit indicator produces a real reorder matching the indicator edge.
 */
export function resolveEffectiveDrop<T extends string | number>(opts: {
  ids: readonly T[];
  draggedId: T;
  targetId: T;
  rawPosition: ListDropPosition;
}): ListDropResolution<T> | null {
  const { ids, draggedId, targetId, rawPosition } = opts;
  if (draggedId === targetId) return null;
  const direct = computeListReorderedIds(ids, draggedId, targetId, rawPosition);
  if (direct !== null) {
    return { targetId, position: rawPosition, nextIds: direct };
  }
  const flipped: ListDropPosition = rawPosition === 'before' ? 'after' : 'before';
  const alt = computeListReorderedIds(ids, draggedId, targetId, flipped);
  if (alt !== null) {
    return { targetId, position: flipped, nextIds: alt };
  }
  return null;
}

/**
 * Container trailing-whitespace fallback drop resolver:
 * - Resolves to `{ targetId: lastId, position: 'after', nextIds }` when `draggedId` is in `ids`
 *   and is not already the last item.
 * - Returns `null` if list has < 2 items, `draggedId` is absent, or `draggedId` is already last.
 */
export function resolveContainerTailDrop<T extends string | number>(
  ids: readonly T[],
  draggedId: T,
): ListDropResolution<T> | null {
  if (ids.length < 2 || !ids.includes(draggedId)) return null;
  const lastId = ids[ids.length - 1]!;
  if (draggedId === lastId) return null;
  const nextIds = computeListReorderedIds(ids, draggedId, lastId, 'after');
  if (!nextIds) return null;
  return { targetId: lastId, position: 'after', nextIds };
}

/**
 * Safely extracts bounding rect from a DragEvent target/currentTarget.
 */
export function resolveElementDropRect(target: EventTarget | null): ListDropRectLike | null {
  if (typeof HTMLElement !== 'undefined' && target instanceof HTMLElement) {
    const r = target.getBoundingClientRect();
    return { top: r.top, height: r.height, left: r.left, width: r.width };
  }
  if (
    target &&
    typeof target === 'object' &&
    typeof (target as { getBoundingClientRect?: unknown }).getBoundingClientRect === 'function'
  ) {
    const r = (target as HTMLElement).getBoundingClientRect();
    return { top: r.top, height: r.height, left: r.left, width: r.width };
  }
  return null;
}

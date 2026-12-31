export const REPIN_DIST_PX = 16;
export const SCROLL_BTN_THRESHOLD_PX = 180;
export const DOWNWARD_INTENT_MIN_DELTA_PX = 6;
export const UNPIN_GRACE_MS = 250;
export const PROGRAMMATIC_SCROLL_TOLERANCE_PX = 2;
export const WINDOW_ACTIVATION_THRESHOLD = 25;
export const DESKTOP_WINDOW_ACTIVATION_THRESHOLD = 48;
export const MAX_WINDOW_MOUNTED_ROWS = 25;
export const WINDOW_OVERSCAN_ROWS = 8;
export const DEFAULT_ROW_ESTIMATE_PX = 96;

export const resolveWindowActivationThreshold = (shellMode?: string | null): number =>
  shellMode === 'three_pane' ? DESKTOP_WINDOW_ACTIVATION_THRESHOLD : WINDOW_ACTIVATION_THRESHOLD;

export function readDomShellMode(el?: HTMLElement | null): string {
  const host = el?.closest?.('.bf-app') ?? (typeof document !== 'undefined' ? document.querySelector('.bf-app') : null);
  return host?.getAttribute('data-shell-mode') ?? '';
}

export const isFarFromBottom = (distanceFromBottomPx: number, pinned: boolean): boolean =>
  !pinned && Number.isFinite(distanceFromBottomPx) && distanceFromBottomPx >= SCROLL_BTN_THRESHOLD_PX;

export function computeContainerDistFromBottom(el: HTMLElement | undefined, fallbackScrollTop: number, topOverride?: number): number {
  const totalH = el && el.scrollHeight > 0 ? el.scrollHeight : 0;
  const viewH = el ? el.clientHeight : 0;
  const curTop = topOverride ?? (el ? el.scrollTop : fallbackScrollTop);
  return Math.max(0, totalH - (curTop + viewH));
}

export function buildVisibleRowSlice<T>(items: readonly T[], win: Pick<VirtualWindowSlice, 'start' | 'end'>): Array<{ item: T; index: number }> {
  if (items.length === 0) return [];
  const out: Array<{ item: T; index: number }> = [];
  const end = Math.min(items.length - 1, win.end);
  for (let i = Math.max(0, win.start); i <= end; i += 1) out.push({ item: items[i]!, index: i });
  return out;
}

export const shouldPinOnKeyboardGrow = (grew: boolean, pinned: boolean): boolean => grew && pinned;

export interface VirtualWindowSlice {
  readonly windowed: boolean; readonly start: number; readonly end: number;
  readonly topSpacerPx: number; readonly bottomSpacerPx: number; readonly totalEstPx: number;
}

function buildPrefixOffsets(
  items: readonly { key: string }[],
  heightCache: ReadonlyMap<string, number>,
): Float64Array {
  const offsets = new Float64Array(items.length + 1);
  for (let i = 0; i < items.length; i += 1) {
    const h = heightCache.get(items[i]!.key) ?? DEFAULT_ROW_ESTIMATE_PX;
    offsets[i + 1] = offsets[i]! + (h > 0 ? h : DEFAULT_ROW_ESTIMATE_PX);
  }
  return offsets;
}

function lowerBoundOffset(offsets: Float64Array, len: number, targetPx: number): number {
  let lo = 0;
  let hi = len - 1;
  while (lo < hi) {
    const mid = (lo + hi) >>> 1;
    if (offsets[mid + 1]! <= targetPx) lo = mid + 1;
    else hi = mid;
  }
  return lo;
}

export function computeVirtualWindow(
  items: readonly { key: string }[],
  heightCache: ReadonlyMap<string, number>,
  scrollTop: number,
  viewportH: number,
  pinned: boolean,
  anchorIndex = -1,
  activationThreshold = WINDOW_ACTIVATION_THRESHOLD,
): VirtualWindowSlice {
  const len = items.length;
  if (len <= activationThreshold) {
    return { windowed: false, start: 0, end: Math.max(0, len - 1), topSpacerPx: 0, bottomSpacerPx: 0, totalEstPx: 0 };
  }
  const offsets = buildPrefixOffsets(items, heightCache);
  const totalEstPx = offsets[len]!;
  let start = 0;
  let end = len - 1;
  if (pinned) {
    start = Math.max(0, end - MAX_WINDOW_MOUNTED_ROWS + 1);
  } else if (anchorIndex >= 0 && anchorIndex < len) {
    start = Math.max(0, anchorIndex - WINDOW_OVERSCAN_ROWS);
    end = Math.min(len - 1, start + MAX_WINDOW_MOUNTED_ROWS - 1);
    if (end - start + 1 < MAX_WINDOW_MOUNTED_ROWS) start = Math.max(0, end - MAX_WINDOW_MOUNTED_ROWS + 1);
  } else {
    const viewH = Math.max(480, viewportH);
    const topPx = Math.min(Math.max(0, scrollTop), Math.max(0, totalEstPx - viewH));
    const botPx = topPx + viewH;
    const firstVis = lowerBoundOffset(offsets, len, topPx);
    let lastVis = firstVis;
    while (lastVis < len - 1 && offsets[lastVis]! < botPx) lastVis += 1;
    start = Math.max(0, firstVis - WINDOW_OVERSCAN_ROWS);
    end = Math.min(len - 1, lastVis + WINDOW_OVERSCAN_ROWS);
    if (end - start + 1 > MAX_WINDOW_MOUNTED_ROWS) end = start + MAX_WINDOW_MOUNTED_ROWS - 1;
    else if (end - start + 1 < MAX_WINDOW_MOUNTED_ROWS) {
      end = Math.min(len - 1, start + MAX_WINDOW_MOUNTED_ROWS - 1);
      if (end - start + 1 < MAX_WINDOW_MOUNTED_ROWS) start = Math.max(0, end - MAX_WINDOW_MOUNTED_ROWS + 1);
    }
  }
  return {
    windowed: true,
    start,
    end,
    topSpacerPx: Math.round(offsets[start]!),
    bottomSpacerPx: Math.max(0, Math.round(totalEstPx - offsets[end + 1]!)),
    totalEstPx: Math.round(totalEstPx),
  };
}

export interface ViewportAnchor {
  readonly msgKey: string;
  readonly topOffsetPx: number;
}

const escapeAttrValue = (raw: string): string =>
  typeof CSS !== 'undefined' && typeof CSS.escape === 'function' ? CSS.escape(raw) : raw.replace(/["\\]/g, '\\$&');

/** BF-623 (S-2): Captures top-most visible message row relative to scroll container while detached (`!pinned`). */
export function captureTopVisibleAnchor(container: HTMLElement): ViewportAnchor | null {
  const cRect = container.getBoundingClientRect();
  const rows = container.querySelectorAll<HTMLElement>('[data-msg-key]');
  for (let i = 0; i < rows.length; i += 1) {
    const r = rows[i]!;
    const rect = r.getBoundingClientRect();
    if (rect.height > 0 || cRect.height > 0) {
      if (rect.bottom > cRect.top + 1) {
        const msgKey = r.getAttribute('data-msg-key');
        if (msgKey) return { msgKey, topOffsetPx: rect.top - cRect.top };
      }
    } else if (r.offsetHeight > 0 && r.offsetTop + r.offsetHeight > container.scrollTop + 1) {
      const msgKey = r.getAttribute('data-msg-key');
      if (msgKey) return { msgKey, topOffsetPx: r.offsetTop - container.scrollTop };
    }
  }
  return null;
}

/** BF-623 (S-2): Synchronously compensates `container.scrollTop` so anchored message stays <= 0.5px. */
export function hasMountedAnchorRow(container: HTMLElement, msgKey: string): boolean {
  const escaped = escapeAttrValue(msgKey);
  return container.querySelector(`[data-msg-key="${escaped}"]`) !== null;
}

export function restoreViewportAnchor(container: HTMLElement, anchor: ViewportAnchor): number {
  const escaped = escapeAttrValue(anchor.msgKey);
  const row = container.querySelector<HTMLElement>(`[data-msg-key="${escaped}"]`);
  if (!row) return 0;
  const rowRect = row.getBoundingClientRect();
  const cRect = container.getBoundingClientRect();
  const currentOffset =
    rowRect.height > 0 || cRect.height > 0
      ? rowRect.top - cRect.top
      : row.offsetTop - container.scrollTop;
  const drift = currentOffset - anchor.topOffsetPx;
  if (Math.abs(drift) > 0.5) {
    container.scrollTop = Math.max(0, container.scrollTop + drift);
  }
  return drift;
}

/** T4-M02: Synchronously restores reading anchor on window/spacer transition and re-checks residual drift. */
export function syncCommitReadingAnchor(opts: {
  container: HTMLElement;
  flowEl: HTMLElement | undefined;
  anchor: ViewportAnchor;
  heightCache: Map<string, number>;
  windowed: boolean;
}): { scrollTop: number; driftPx: number } {
  let driftPx = restoreViewportAnchor(opts.container, opts.anchor);
  if (opts.windowed) {
    measureFlowRowHeights(opts.flowEl, opts.heightCache);
    const residual = restoreViewportAnchor(opts.container, opts.anchor);
    if (Math.abs(residual) > 0.5) driftPx += residual;
  }
  return { scrollTop: opts.container.scrollTop, driftPx };
}

export interface FlowContainerListenerCallbacks {
  onViewportHeight: (height: number) => void;
  onImmediateUnpin: () => void;
  onDownwardIntent?: () => void;
  onTouchStart?: () => void;
  onTouchEnd?: () => void;
}

/** BF-623 (S-4): 0ms zero-threshold upward scroll unpin listener (wheel/touch/keyboard). */
export function attachFlowContainerListeners(
  el: HTMLElement,
  cb: FlowContainerListenerCallbacks,
): () => void {
  let viewportRaf: number | null = null;
  let pendingViewportH: number | null = null;
  let lastReportedH = el.clientHeight > 0 ? el.clientHeight : 0;
  let lastTouchY: number | null = null;

  if (lastReportedH > 0) cb.onViewportHeight(lastReportedH);

  const flushViewportHeight = (): void => {
    viewportRaf = null;
    const nextH = pendingViewportH;
    pendingViewportH = null;
    if (nextH !== null && nextH > 0 && Math.abs(nextH - lastReportedH) >= 0.5) {
      lastReportedH = nextH;
      cb.onViewportHeight(nextH);
    }
  };

  const ro =
    typeof ResizeObserver !== 'undefined'
      ? new ResizeObserver((entries) => {
          const h = entries[0]?.borderBoxSize && el.clientHeight > 0 ? el.clientHeight : (entries[0]?.contentRect.height ?? el.clientHeight);
          if (!(h > 0)) return;
          pendingViewportH = h;
          if ((typeof document !== 'undefined' && document.documentElement?.dataset?.hostPlatform === 'ios' && lastReportedH - h >= 80) || typeof globalThis.requestAnimationFrame !== 'function') {
            if (viewportRaf !== null && typeof globalThis.cancelAnimationFrame === 'function') globalThis.cancelAnimationFrame(viewportRaf);
            flushViewportHeight();
            return;
          }
          if (viewportRaf === null) {
            let syncInvoked = false;
            const id = globalThis.requestAnimationFrame(() => {
              syncInvoked = true;
              flushViewportHeight();
            });
            if (!syncInvoked) viewportRaf = id;
          }
        })
      : null;
  ro?.observe(el);

  const onWheel = (ev: WheelEvent): void => {
    if (ev.deltaY < 0) cb.onImmediateUnpin();
    else if (ev.deltaY > 0) cb.onDownwardIntent?.();
  };
  const onTouchStart = (ev: TouchEvent): void => { lastTouchY = ev.touches[0]?.clientY ?? null; cb.onTouchStart?.(); };
  const onTouchMove = (ev: TouchEvent): void => {
    const curY = ev.touches[0]?.clientY ?? null;
    if (curY === null) return;
    if (lastTouchY === null) { lastTouchY = curY; return; }
    if (curY - lastTouchY >= 4) { cb.onImmediateUnpin(); lastTouchY = curY; }
    else if (lastTouchY - curY >= 4) { cb.onDownwardIntent?.(); lastTouchY = curY; }
  };
  const onTouchEnd = (): void => { lastTouchY = null; cb.onTouchEnd?.(); };
  const onPointerDown = (ev: PointerEvent): void => { if (ev.button === 0) cb.onTouchStart?.(); };
  const onKeyDown = (ev: KeyboardEvent): void => {
    if (ev.key === 'PageUp' || ev.key === 'ArrowUp' || ev.key === 'Home') cb.onImmediateUnpin();
  };

  el.addEventListener('wheel', onWheel, { passive: true });
  el.addEventListener('touchstart', onTouchStart, { passive: true });
  el.addEventListener('touchmove', onTouchMove, { passive: true });
  el.addEventListener('touchend', onTouchEnd, { passive: true });
  el.addEventListener('touchcancel', onTouchEnd, { passive: true });
  el.addEventListener('pointerdown', onPointerDown, { passive: true });
  el.addEventListener('pointerup', onTouchEnd, { passive: true });
  el.addEventListener('pointercancel', onTouchEnd, { passive: true });
  el.addEventListener('contextmenu', onTouchEnd, { passive: true });
  el.addEventListener('dragstart', onTouchEnd, { passive: true });
  el.addEventListener('keydown', onKeyDown);
  if (typeof window !== 'undefined') {
    window.addEventListener('pointerup', onTouchEnd, { passive: true });
    window.addEventListener('pointercancel', onTouchEnd, { passive: true });
    window.addEventListener('blur', onTouchEnd, { passive: true });
  }

  return () => {
    if (viewportRaf !== null && typeof globalThis.cancelAnimationFrame === 'function') globalThis.cancelAnimationFrame(viewportRaf);
    viewportRaf = null; pendingViewportH = null; ro?.disconnect();
    el.removeEventListener('wheel', onWheel);
    el.removeEventListener('touchstart', onTouchStart);
    el.removeEventListener('touchmove', onTouchMove);
    el.removeEventListener('touchend', onTouchEnd);
    el.removeEventListener('touchcancel', onTouchEnd);
    el.removeEventListener('pointerdown', onPointerDown);
    el.removeEventListener('pointerup', onTouchEnd);
    el.removeEventListener('pointercancel', onTouchEnd);
    el.removeEventListener('contextmenu', onTouchEnd);
    el.removeEventListener('dragstart', onTouchEnd);
    el.removeEventListener('keydown', onKeyDown);
    if (typeof window !== 'undefined') {
      window.removeEventListener('pointerup', onTouchEnd);
      window.removeEventListener('pointercancel', onTouchEnd);
      window.removeEventListener('blur', onTouchEnd);
    }
  };
}

export function computeFlowFirstVisibleIndex(flowEl: HTMLElement | undefined, itemCount: number, currentTop: number): number {
  if (!flowEl || itemCount === 0) return 0;
  const rows = flowEl.querySelectorAll<HTMLElement>('[data-msg-index]');
  for (let i = 0; i < rows.length; i += 1) {
    const row = rows[i]!;
    if (row.offsetTop + row.offsetHeight > currentTop) {
      const idx = Number(row.getAttribute('data-msg-index'));
      return Number.isFinite(idx) ? idx : i;
    }
  }
  return Math.max(0, itemCount - 1);
}

/** O(log N) binary search over cached heights avoiding forced DOM layout queries on scroll ticks. */
export function computeCachedFirstVisibleIndex(
  items: readonly { key: string }[],
  heightCache: ReadonlyMap<string, number>,
  currentTop: number,
): number {
  if (items.length === 0 || currentTop <= 0) return 0;
  return lowerBoundOffset(buildPrefixOffsets(items, heightCache), items.length, currentTop);
}

export interface BatchedPinnedSnapResult {
  readonly moved: boolean; readonly prevTop: number; readonly nextTop: number; readonly targetTop: number;
}
/** BF-1119: Batches all DOM geometry reads before the single `scrollTop` write (0 post-write reflow). */
export function batchSnapPinnedToBottom(
  el: HTMLElement,
  computeTargetTop: (scrollHeight: number, clientHeight: number) => number,
): BatchedPinnedSnapResult {
  const scrollHeight = el.scrollHeight, clientHeight = el.clientHeight, prevTop = el.scrollTop;
  const targetTop = computeTargetTop(scrollHeight, clientHeight);
  const clamped = Math.max(0, targetTop);
  if (Math.abs(prevTop - clamped) <= 1) return { moved: false, prevTop, nextTop: prevTop, targetTop };
  el.scrollTop = clamped;
  const maxTop = scrollHeight > 0 ? Math.max(0, scrollHeight - clientHeight) : clamped;
  return { moved: true, prevTop, nextTop: scrollHeight > 0 ? Math.min(clamped, maxTop) : clamped, targetTop };
}

export function resolveFirstVisibleIndexAfterCommit(opts: {
  pinned: boolean; items: readonly { key: string }[]; heightCache: ReadonlyMap<string, number>;
  flowEl: HTMLElement | undefined; scrollTop: number; winStart: number;
}): number {
  const len = opts.items.length;
  if (len === 0) return 0;
  if (opts.heightCache.size > 0) return computeCachedFirstVisibleIndex(opts.items, opts.heightCache, opts.scrollTop);
  if (opts.pinned) return Math.max(0, Math.min(len - 1, opts.winStart > 0 ? opts.winStart : len - 1));
  return computeFlowFirstVisibleIndex(opts.flowEl, len, opts.scrollTop);
}

export function attachFlowResizePin(
  target: HTMLElement,
  onResize: () => void,
  opts?: { shouldCoalesceFrame?: () => boolean },
): () => void {
  if (typeof ResizeObserver === 'undefined') return () => undefined;
  let inCallback = false, lastHeight: number | null = null, rafId: number | null = null;
  const runNow = (): void => {
    if (inCallback) return;
    inCallback = true;
    try { onResize(); } finally { inCallback = false; }
  };
  const ro = new ResizeObserver((entries) => {
    if (inCallback) return;
    const entry = entries.length > 0 ? entries[entries.length - 1] : undefined;
    const nextH = entry?.borderBoxSize?.[0]?.blockSize ?? entry?.contentRect?.height;
    if (typeof nextH === 'number' && nextH > 0) {
      if (lastHeight !== null && Math.abs(nextH - lastHeight) < 0.5) return;
      lastHeight = nextH;
    }
    if (opts?.shouldCoalesceFrame?.() && entries.length > 0 && typeof globalThis.requestAnimationFrame === 'function') {
      if (rafId !== null) return;
      let syncFired = false;
      const id = globalThis.requestAnimationFrame(() => { syncFired = true; rafId = null; runNow(); });
      if (!syncFired) rafId = id;
      return;
    }
    runNow();
  });
  ro.observe(target);
  return () => {
    if (rafId !== null && typeof globalThis.cancelAnimationFrame === 'function') globalThis.cancelAnimationFrame(rafId);
    rafId = null; ro.disconnect();
  };
}

export function buildTailMutationSignature(
  items: readonly { key: string; content: string; thinking?: string; blocks?: readonly unknown[]; toolSteps?: readonly unknown[]; normalizedTools?: readonly unknown[]; phase?: string; phaseLabel?: string; streaming?: boolean }[],
): string {
  const len = items.length;
  if (len === 0) return '0';
  const last = items[len - 1]!;
  let activeSig = '';
  for (let i = len - 1; i >= 0; i -= 1) {
    const m = items[i]!;
    if (!m.streaming) continue;
    activeSig = `|s:${m.key}:${m.content.length}:${m.thinking?.length ?? 0}:${m.blocks?.length ?? 0}:${m.toolSteps?.length ?? 0}:${m.normalizedTools?.length ?? 0}:${m.phase ?? ''}:${m.phaseLabel ?? ''}`;
    break;
  }
  return `${len}:${items[0]?.key ?? ''}:${last.key}:${last.content.length}:${last.thinking?.length ?? 0}:${last.blocks?.length ?? 0}:${last.toolSteps?.length ?? 0}:${last.normalizedTools?.length ?? 0}:${last.phase ?? ''}:${last.phaseLabel ?? ''}:${last.streaming ? 1 : 0}${activeSig}`;
}

export function estimateOffsetForIndex(items: readonly { key: string }[], heightCache: ReadonlyMap<string, number>, index: number): number {
  let acc = 0;
  const end = Math.min(items.length, Math.max(0, index));
  for (let i = 0; i < end; i += 1) acc += heightCache.get(items[i]!.key) ?? DEFAULT_ROW_ESTIMATE_PX;
  return acc;
}

export function measureFlowRowHeights(flowEl: HTMLElement | undefined, heightCache: Map<string, number>): void {
  if (!flowEl) return;
  const rows = flowEl.querySelectorAll<HTMLElement>('[data-msg-key]');
  for (let i = 0; i < rows.length; i += 1) {
    const r = rows[i]!;
    const k = r.getAttribute('data-msg-key');
    const h = r.offsetHeight > 0 ? r.offsetHeight : Math.round(r.getBoundingClientRect().height);
    if (k && h > 0) heightCache.set(k, h);
  }
}

export function attachMediaLoadAnchorGuard(target: HTMLElement, onMediaResized: () => void): () => void {
  const onLoad = (ev: Event): void => {
    const tag = (ev.target as HTMLElement | null)?.tagName;
    if (tag === 'IMG' || tag === 'VIDEO' || tag === 'IFRAME') onMediaResized();
  };
  target.addEventListener('load', onLoad, true);
  return () => target.removeEventListener('load', onLoad, true);
}

export function computePrependShiftDeltaPx(items: readonly { key: string }[], prevFirstKey: string | null, heightCache: ReadonlyMap<string, number>): number {
  const nextFirstKey = items[0]?.key ?? null;
  if (!prevFirstKey || !nextFirstKey || nextFirstKey === prevFirstKey) return 0;
  const shifted = items.findIndex((it) => it.key === prevFirstKey);
  if (shifted <= 0) return 0;
  let deltaEst = 0;
  for (let i = 0; i < shifted; i += 1) deltaEst += heightCache.get(items[i]!.key) ?? DEFAULT_ROW_ESTIMATE_PX;
  return deltaEst;
}

export function resolveUserScrollTransition(opts: {
  container: HTMLElement; currentTop: number; prevTop: number; pinned: boolean;
  upwardIntentActive: boolean; pendingAnchor: ViewportAnchor | null;
  downwardIntentActive?: boolean; unpinnedAtMs?: number; nowMs?: number; deferAnchorCapture?: boolean;
}): { pinned: boolean; upwardIntentActive: boolean; pendingAnchor: ViewportAnchor | null; unpinnedAtMs: number } {
  let { pinned, upwardIntentActive, pendingAnchor } = opts;
  let unpinnedAtMs = opts.unpinnedAtMs ?? 0;
  const nowMs = opts.nowMs ?? Date.now();
  const dist = computeContainerDistFromBottom(opts.container, opts.currentTop, opts.currentTop);
  if (opts.currentTop < opts.prevTop - 0.5) {
    if (dist > 4 || !pinned) {
      pinned = false;
      upwardIntentActive = true;
      unpinnedAtMs = nowMs;
      if (!opts.deferAnchorCapture) pendingAnchor = captureTopVisibleAnchor(opts.container);
    }
  } else if (!pinned) {
    const downwardDelta = opts.currentTop - opts.prevTop;
    const outsideGrace = unpinnedAtMs <= 0 || nowMs - unpinnedAtMs >= UNPIN_GRACE_MS;
    const largeDeliberateDownward = downwardDelta >= 48;
    const genuineDownward = largeDeliberateDownward || (outsideGrace && (downwardDelta > DOWNWARD_INTENT_MIN_DELTA_PX || opts.downwardIntentActive === true));
    if (genuineDownward) upwardIntentActive = false;
    if (dist <= REPIN_DIST_PX && !upwardIntentActive && (outsideGrace || largeDeliberateDownward)) {
      pinned = true;
      pendingAnchor = null;
      unpinnedAtMs = 0;
    } else if (!opts.deferAnchorCapture && (Math.abs(downwardDelta) > 0.5 || !pendingAnchor)) {
      pendingAnchor = captureTopVisibleAnchor(opts.container);
    }
  }
  return { pinned, upwardIntentActive, pendingAnchor, unpinnedAtMs };
}

export function restorePrependScrollPosition(opts: {
  container: HTMLElement; items: readonly { key: string }[]; heightCache: ReadonlyMap<string, number>;
  windowed: boolean; anchorBefore: ViewportAnchor | null; anchorKeyBefore: string | null;
  prevScrollHeight: number; prevScrollTop: number;
}): { lastScrollTop: number; nextWindowScrollTop: number | null } {
  let nextWindowScrollTop: number | null = null;
  if (opts.windowed && opts.anchorKeyBefore) {
    const newIdx = opts.items.findIndex((it) => it.key === opts.anchorKeyBefore);
    if (newIdx >= 0) nextWindowScrollTop = Math.max(0, estimateOffsetForIndex(opts.items, opts.heightCache, Math.max(0, newIdx - 2)));
  }
  if (opts.anchorBefore) {
    restoreViewportAnchor(opts.container, opts.anchorBefore);
  } else {
    const delta = opts.container.scrollHeight - opts.prevScrollHeight;
    if (delta > 0) opts.container.scrollTop = opts.prevScrollTop + delta;
  }
  const lastScrollTop = opts.container.scrollTop;
  if (!opts.windowed || lastScrollTop > 0) nextWindowScrollTop = lastScrollTop;
  return { lastScrollTop, nextWindowScrollTop };
}

export const REPIN_DIST_PX = 16;
export const SCROLL_BTN_THRESHOLD_PX = 180;

export interface ViewportAnchor {
  readonly msgKey: string;
  readonly topOffsetPx: number;
}

function escapeAttrValue(raw: string): string {
  if (typeof CSS !== 'undefined' && typeof CSS.escape === 'function') {
    return CSS.escape(raw);
  }
  return raw.replace(/["\\]/g, '\\$&');
}

/**
 * BF-623 (S-2): Captures the top-most visible message row relative to the scroll container.
 * Used before any DOM mutation while detached (`!pinned`) so streaming growth or history prepend
 * preserves viewport position within <= 1px.
 */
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

/**
 * BF-623 (S-2): Synchronously compensates `container.scrollTop` after DOM commit so the
 * anchored message remains pixel-locked (<= 0.5px tolerance).
 */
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

export interface FlowContainerListenerCallbacks {
  onViewportHeight: (height: number) => void;
  onImmediateUnpin: () => void;
  onDownwardIntent?: () => void;
}

/**
 * BF-623 (S-4): 0ms zero-threshold upward scroll unpin listener.
 * Any upward wheel (`deltaY < 0`), downward finger pull (`touchY > lastTouchY`),
 * or upward keyboard navigation (`PageUp | ArrowUp | Home`) immediately releases pin.
 */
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
          const h = entries[0]?.contentRect.height ?? el.clientHeight;
          if (!(h > 0)) return;
          pendingViewportH = h;
          if (typeof globalThis.requestAnimationFrame !== 'function') {
            flushViewportHeight();
            return;
          }
          if (viewportRaf === null) {
            viewportRaf = globalThis.requestAnimationFrame(flushViewportHeight);
          }
        })
      : null;
  ro?.observe(el);

  const onWheel = (ev: WheelEvent): void => {
    if (ev.deltaY < 0) {
      cb.onImmediateUnpin();
    } else if (ev.deltaY > 0) {
      cb.onDownwardIntent?.();
    }
  };

  const onTouchStart = (ev: TouchEvent): void => {
    lastTouchY = ev.touches[0]?.clientY ?? null;
  };

  const onTouchMove = (ev: TouchEvent): void => {
    const curY = ev.touches[0]?.clientY ?? null;
    if (curY === null) return;
    if (lastTouchY === null) {
      lastTouchY = curY;
      return;
    }
    if (curY - lastTouchY >= 4) {
      cb.onImmediateUnpin();
      lastTouchY = curY;
    } else if (curY < lastTouchY) {
      cb.onDownwardIntent?.();
      lastTouchY = curY;
    }
  };

  const onTouchEnd = (): void => {
    lastTouchY = null;
  };

  const onKeyDown = (ev: KeyboardEvent): void => {
    if (ev.key === 'PageUp' || ev.key === 'ArrowUp' || ev.key === 'Home') {
      cb.onImmediateUnpin();
    }
  };

  el.addEventListener('wheel', onWheel, { passive: true });
  el.addEventListener('touchstart', onTouchStart, { passive: true });
  el.addEventListener('touchmove', onTouchMove, { passive: true });
  el.addEventListener('touchend', onTouchEnd, { passive: true });
  el.addEventListener('touchcancel', onTouchEnd, { passive: true });
  el.addEventListener('keydown', onKeyDown);

  return () => {
    if (viewportRaf !== null && typeof globalThis.cancelAnimationFrame === 'function') {
      globalThis.cancelAnimationFrame(viewportRaf);
    }
    viewportRaf = null;
    pendingViewportH = null;
    ro?.disconnect();
    el.removeEventListener('wheel', onWheel);
    el.removeEventListener('touchstart', onTouchStart);
    el.removeEventListener('touchmove', onTouchMove);
    el.removeEventListener('touchend', onTouchEnd);
    el.removeEventListener('touchcancel', onTouchEnd);
    el.removeEventListener('keydown', onKeyDown);
  };
}

export function computeFlowFirstVisibleIndex(
  flowEl: HTMLElement | undefined,
  itemCount: number,
  currentTop: number,
): number {
  if (!flowEl || itemCount === 0) return 0;
  const rows = flowEl.children;
  for (let i = 0; i < rows.length; i += 1) {
    const row = rows[i] as HTMLElement;
    if (row.offsetTop + row.offsetHeight > currentTop) return i;
  }
  return Math.max(0, itemCount - 1);
}

export function attachFlowResizePin(target: HTMLElement, onResize: () => void): () => void {
  if (typeof ResizeObserver === 'undefined') return () => undefined;
  let rafId: number | null = null;
  const ro = new ResizeObserver(() => {
    if (typeof globalThis.requestAnimationFrame !== 'function') {
      onResize();
      return;
    }
    if (rafId !== null) return;
    rafId = globalThis.requestAnimationFrame(() => {
      rafId = null;
      onResize();
    });
  });
  ro.observe(target);
  return () => {
    if (rafId !== null && typeof globalThis.cancelAnimationFrame === 'function') {
      globalThis.cancelAnimationFrame(rafId);
    }
    rafId = null;
    ro.disconnect();
  };
}

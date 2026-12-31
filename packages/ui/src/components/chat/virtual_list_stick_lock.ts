export const STREAM_STICK_GUARD_MS = 220;
export const STREAM_STICK_BAND_SLOP_PX = 4;
export const STREAM_LAG_RETAIN_DIST_PX = 48;

export interface PinnedStreamScrollLock {
  computePinnedTargetTop(opts: {
    scrollHeight: number; clientHeight: number; hasStreamingTail: boolean; itemCount: number;
  }): number;
  recordCommit(prevTop: number, targetTop: number, hasStreamingTail: boolean, nowMs?: number): void;
  shouldIgnorePinnedScroll(opts: {
    currentTop: number; distFromBottom: number; isProgrammaticCommit: boolean;
    upwardIntentActive: boolean; hasStreamingTail: boolean; nowMs?: number;
  }): boolean;
  isLayoutClampScroll(opts: { scrollHeight: number; clientHeight: number }): boolean;
  resolveEffectiveTopSpacerPx(opts: {
    rawTopSpacerPx: number; winStart: number; pinned: boolean; hasStreamingTail: boolean;
  }): number;
  scheduleCoalescedSnap(fn: () => void): void;
  cancelPendingSnap(): void;
  reset(): void;
}

export function createPinnedStreamScrollLock(): PinnedStreamScrollLock {
  let floorTop = 0, ceilingTop = 0, guardUntilMs = 0, lastPinnedCommittedTop = 0;
  let lockedTopSpacerPx: number | null = null, lockedWinStart = -1;
  let lastScrollHeight = 0, lastClientHeight = 0, lastItemCount = 0;
  let pendingSnapRaf: number | null = null;

  const cancelPendingSnap = (): void => {
    if (pendingSnapRaf !== null && typeof globalThis.cancelAnimationFrame === 'function') {
      globalThis.cancelAnimationFrame(pendingSnapRaf);
    }
    pendingSnapRaf = null;
  };

  return {
    computePinnedTargetTop(opts) {
      const maxTop = Math.max(0, opts.scrollHeight - opts.clientHeight);
      const monotonic =
        opts.hasStreamingTail && opts.itemCount >= lastItemCount &&
        opts.scrollHeight >= lastScrollHeight && opts.clientHeight === lastClientHeight;
      lastScrollHeight = opts.scrollHeight; lastClientHeight = opts.clientHeight; lastItemCount = opts.itemCount;
      return monotonic ? Math.max(maxTop, lastPinnedCommittedTop) : maxTop;
    },
    recordCommit(prevTop, targetTop, hasStreamingTail, nowMs = Date.now()) {
      if (nowMs > guardUntilMs) {
        const nearPrev = hasStreamingTail && prevTop > 0 && Math.abs(targetTop - prevTop) <= 600;
        floorTop = nearPrev ? Math.min(prevTop, targetTop) : targetTop;
        ceilingTop = nearPrev ? Math.max(prevTop, targetTop) : targetTop;
      } else {
        floorTop = Math.min(floorTop, targetTop);
        ceilingTop = Math.max(ceilingTop, targetTop);
      }
      guardUntilMs = nowMs + STREAM_STICK_GUARD_MS;
      lastPinnedCommittedTop = targetTop;
    },
    shouldIgnorePinnedScroll(opts) {
      if (opts.isProgrammaticCommit) return true;
      if (opts.upwardIntentActive || !opts.hasStreamingTail) return false;
      const nowMs = opts.nowMs ?? Date.now();
      if (nowMs <= guardUntilMs && opts.currentTop >= floorTop - STREAM_STICK_BAND_SLOP_PX && opts.currentTop <= ceilingTop + STREAM_STICK_BAND_SLOP_PX) {
        return true;
      }
      return opts.distFromBottom < STREAM_LAG_RETAIN_DIST_PX;
    },
    isLayoutClampScroll(opts) {
      const grewView = lastClientHeight > 0 && opts.clientHeight > lastClientHeight + 0.5;
      const shrankContent = lastScrollHeight > 0 && opts.scrollHeight < lastScrollHeight - 0.5;
      return grewView || shrankContent;
    },
    resolveEffectiveTopSpacerPx(opts) {
      if (opts.pinned && opts.hasStreamingTail) {
        if (lockedTopSpacerPx === null || lockedWinStart !== opts.winStart) {
          lockedTopSpacerPx = opts.rawTopSpacerPx; lockedWinStart = opts.winStart;
        }
        return lockedTopSpacerPx;
      }
      lockedTopSpacerPx = null; lockedWinStart = -1;
      return opts.rawTopSpacerPx;
    },
    scheduleCoalescedSnap(fn) {
      fn();
      if (pendingSnapRaf !== null || typeof globalThis.requestAnimationFrame !== 'function') return;
      let syncInvoked = false;
      const id = globalThis.requestAnimationFrame(() => { syncInvoked = true; pendingSnapRaf = null; fn(); });
      if (!syncInvoked) pendingSnapRaf = id;
    },
    cancelPendingSnap,
    reset() {
      cancelPendingSnap();
      floorTop = 0; ceilingTop = 0; guardUntilMs = 0; lastPinnedCommittedTop = 0;
      lockedTopSpacerPx = null; lockedWinStart = -1;
      lastScrollHeight = 0; lastClientHeight = 0; lastItemCount = 0;
    },
  };
}

import { isTouchTabletHost } from '../../rpc/host_bridge';

export type PullRefreshPhase = 'idle' | 'pulling' | 'armed' | 'refreshing';

export const PULL_ACTIVATE_PX = 8;
export const PULL_THRESHOLD_PX = 56;
export const PULL_MAX_PX = 88;
export const PULL_RESISTANCE = 0.45;
export const PULL_REFRESHING_PX = 36;

const EXCLUDED_TOUCH_SELECTOR = 'input, textarea, select, [contenteditable="true"], .bf-hm-grip';

export interface TouchPullRefreshOptions {
  onRefresh: () => Promise<void> | void;
  onStateChange: (phase: PullRefreshPhase, pullPx: number) => void;
  enabled?: () => boolean;
}

export function isTouchPullExcludedTarget(target: EventTarget | null): boolean {
  if (!target || typeof Element === 'undefined' || !(target instanceof Element)) {
    return false;
  }
  return Boolean(target.closest(EXCLUDED_TOUCH_SELECTOR));
}

export function computeTouchPullMetrics(dy: number): {
  pullPx: number;
  phase: PullRefreshPhase;
} {
  if (dy <= PULL_ACTIVATE_PX) {
    return { pullPx: 0, phase: 'idle' };
  }
  const pullPx = Math.min(PULL_MAX_PX, Math.round((dy - PULL_ACTIVATE_PX) * PULL_RESISTANCE));
  const phase: PullRefreshPhase = pullPx >= PULL_THRESHOLD_PX ? 'armed' : 'pulling';
  return { pullPx, phase };
}

export function attachTouchPullRefresh(
  node: HTMLElement,
  opts: TouchPullRefreshOptions,
): () => void {
  let tracking = false;
  let dragging = false;
  let refreshing = false;
  let disposed = false;
  let startX = 0;
  let startY = 0;
  let curPhase: PullRefreshPhase = 'idle';
  let curPullPx = 0;

  const isEnabled = (): boolean => (opts.enabled ? opts.enabled() : isTouchTabletHost());

  const emit = (nextPhase: PullRefreshPhase, nextPullPx: number): void => {
    if (curPhase === nextPhase && curPullPx === nextPullPx) return;
    curPhase = nextPhase;
    curPullPx = nextPullPx;
    opts.onStateChange(nextPhase, nextPullPx);
  };

  const resetGesture = (): void => {
    tracking = false;
    dragging = false;
    if (!refreshing) emit('idle', 0);
  };

  const onTouchStart = (ev: TouchEvent): void => {
    if (disposed || refreshing || !isEnabled()) return;
    if (ev.touches.length !== 1) {
      resetGesture();
      return;
    }
    if (node.scrollTop > 0 || isTouchPullExcludedTarget(ev.target)) return;
    const touch = ev.touches[0];
    if (!touch) return;
    tracking = true;
    dragging = false;
    startX = touch.clientX;
    startY = touch.clientY;
  };

  const onTouchMove = (ev: TouchEvent): void => {
    if (disposed || !tracking || refreshing) return;
    if (ev.touches.length !== 1) {
      resetGesture();
      return;
    }
    const touch = ev.touches[0];
    if (!touch) return;
    const dx = touch.clientX - startX;
    const dy = touch.clientY - startY;
    if (!dragging) {
      if (dy <= 0 || Math.abs(dx) > Math.abs(dy) || node.scrollTop > 0) {
        resetGesture();
        return;
      }
      if (dy <= PULL_ACTIVATE_PX) return;
      dragging = true;
    }
    if (dy <= 0 || node.scrollTop > 0) {
      resetGesture();
      return;
    }
    const { pullPx, phase } = computeTouchPullMetrics(dy);
    if (ev.cancelable) ev.preventDefault();
    emit(phase, pullPx);
  };

  const onTouchEnd = (): void => {
    if (disposed || !tracking) return;
    const shouldTrigger = dragging && curPhase === 'armed' && !refreshing;
    tracking = false;
    dragging = false;
    if (!shouldTrigger) {
      emit('idle', 0);
      return;
    }
    refreshing = true;
    emit('refreshing', PULL_REFRESHING_PX);
    void Promise.resolve()
      .then(() => opts.onRefresh())
      .catch(() => undefined)
      .finally(() => {
        refreshing = false;
        if (!disposed) emit('idle', 0);
      });
  };

  const onTouchCancel = (): void => {
    resetGesture();
  };

  node.addEventListener('touchstart', onTouchStart, { passive: true });
  node.addEventListener('touchmove', onTouchMove, { passive: false });
  node.addEventListener('touchend', onTouchEnd, { passive: true });
  node.addEventListener('touchcancel', onTouchCancel, { passive: true });

  return () => {
    disposed = true;
    tracking = false;
    dragging = false;
    node.removeEventListener('touchstart', onTouchStart);
    node.removeEventListener('touchmove', onTouchMove);
    node.removeEventListener('touchend', onTouchEnd);
    node.removeEventListener('touchcancel', onTouchCancel);
    emit('idle', 0);
  };
}

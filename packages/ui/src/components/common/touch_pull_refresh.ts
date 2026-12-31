import { hostBridge, isTouchTabletHost } from '../../app/host_platform_adapter';

export type PullRefreshPhase = 'idle' | 'pulling' | 'armed' | 'refreshing';

export const PULL_ACTIVATE_PX = 8;
export const PULL_THRESHOLD_PX = 56;
export const PULL_RUBBER_COEFF = 0.68;
export const PULL_RUBBER_DIM = 145;
export const PULL_REFRESHING_PX = 36;

const EXCLUDED_TOUCH_SELECTOR = 'input, textarea, select, [contenteditable="true"], .bf-hm-grip';

export interface TouchPullRefreshOptions {
  onRefresh: () => Promise<void> | void;
  onStateChange: (phase: PullRefreshPhase, pullPx: number) => void;
  enabled?: () => boolean;
}

function triggerPullHaptic(style: 'selection' | 'medium' | 'light'): void {
  try {
    void hostBridge.triggerHaptic?.(style)?.catch?.(() => undefined);
  } catch (err) {
    void err;
  }
}

export function isTouchPullExcludedTarget(target: EventTarget | null): boolean {
  if (!target || typeof Element === 'undefined' || !(target instanceof Element)) return false;
  return Boolean(target.closest(EXCLUDED_TOUCH_SELECTOR));
}

export function computeTouchPullMetrics(dy: number): { pullPx: number; phase: PullRefreshPhase } {
  if (dy <= PULL_ACTIVATE_PX) return { pullPx: 0, phase: 'idle' };
  const x = dy - PULL_ACTIVATE_PX;
  const pullPx = Math.round((PULL_RUBBER_DIM * PULL_RUBBER_COEFF * x) / (PULL_RUBBER_DIM + PULL_RUBBER_COEFF * x));
  return { pullPx, phase: pullPx >= PULL_THRESHOLD_PX ? 'armed' : 'pulling' };
}

export function attachTouchPullRefresh(node: HTMLElement, opts: TouchPullRefreshOptions): () => void {
  let tracking = false;
  let dragging = false;
  let refreshing = false;
  let disposed = false;
  let armedHapticFired = false;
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
    armedHapticFired = false;
    if (!refreshing) emit('idle', 0);
  };

  const onTouchStart = (ev: TouchEvent): void => {
    if (disposed || refreshing || !isEnabled()) return;
    if (ev.touches.length !== 1) return resetGesture();
    if (node.scrollTop > 0 || isTouchPullExcludedTarget(ev.target)) return;
    const touch = ev.touches[0];
    if (!touch) return;
    tracking = true;
    dragging = false;
    armedHapticFired = false;
    startX = touch.clientX;
    startY = touch.clientY;
  };

  const onTouchMove = (ev: TouchEvent): void => {
    if (disposed || !tracking || refreshing) return;
    if (ev.touches.length !== 1) return resetGesture();
    const touch = ev.touches[0];
    if (!touch) return;
    const dx = touch.clientX - startX;
    const dy = touch.clientY - startY;
    if (!dragging) {
      if (dy <= 0 || Math.abs(dx) > Math.abs(dy) || node.scrollTop > 0) return resetGesture();
      if (dy <= PULL_ACTIVATE_PX) return;
      dragging = true;
    }
    if (dy <= 0 || node.scrollTop > 0) return resetGesture();
    const { pullPx, phase } = computeTouchPullMetrics(dy);
    if (ev.cancelable) ev.preventDefault();
    if (phase === 'armed' && !armedHapticFired) {
      armedHapticFired = true;
      triggerPullHaptic('light');
    }
    emit(phase, pullPx);
  };

  const onTouchEnd = (): void => {
    if (disposed || !tracking) return;
    const shouldTrigger = dragging && curPhase === 'armed' && !refreshing;
    tracking = false;
    dragging = false;
    armedHapticFired = false;
    if (!shouldTrigger) return emit('idle', 0);
    refreshing = true;
    emit('refreshing', PULL_REFRESHING_PX);
    void Promise.resolve()
      .then(() => opts.onRefresh())
      .catch(() => undefined)
      .finally(() => {
        refreshing = false;
        if (!disposed) {
          emit('idle', 0);
        }
      });
  };

  node.addEventListener('touchstart', onTouchStart, { passive: true });
  node.addEventListener('touchmove', onTouchMove, { passive: false });
  node.addEventListener('touchend', onTouchEnd, { passive: true });
  node.addEventListener('touchcancel', resetGesture, { passive: true });

  return () => {
    disposed = true;
    tracking = false;
    dragging = false;
    armedHapticFired = false;
    node.removeEventListener('touchstart', onTouchStart);
    node.removeEventListener('touchmove', onTouchMove);
    node.removeEventListener('touchend', onTouchEnd);
    node.removeEventListener('touchcancel', resetGesture);
    emit('idle', 0);
  };
}

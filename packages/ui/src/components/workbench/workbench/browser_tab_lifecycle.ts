/**
 * Bounds observer and takeover idle-reminder lifecycle helpers for BrowserTab.svelte.
 */
import { overlayGate } from '../../../bindings/overlay_gate.svelte';
import { readBrowserAnchorRect } from './browser_tab_helpers';

export function attachBrowserBoundsSync(opts: {
  pid: number;
  el: HTMLDivElement | null;
  allowNative: () => boolean;
  onCleanup: () => void;
}): () => void {
  const readRect = () => readBrowserAnchorRect(opts.el);
  overlayGate.setBrowserTabVisible(opts.allowNative(), opts.pid, readRect());
  const pushBounds = (): void => {
    if (opts.allowNative()) overlayGate.updateBrowserBounds(opts.pid, readRect());
  };
  const ro = opts.el && typeof ResizeObserver !== 'undefined' ? new ResizeObserver(pushBounds) : null;
  if (opts.el && ro) ro.observe(opts.el);
  const mo = opts.el && typeof MutationObserver !== 'undefined' ? new MutationObserver(pushBounds) : null;
  if (opts.el?.parentElement && mo) {
    mo.observe(opts.el.parentElement, { childList: true, attributes: true, subtree: false });
  }
  if (typeof window !== 'undefined') {
    window.addEventListener('resize', pushBounds);
    window.addEventListener('scroll', pushBounds, true);
  }
  return () => {
    ro?.disconnect();
    mo?.disconnect();
    if (typeof window !== 'undefined') {
      window.removeEventListener('resize', pushBounds);
      window.removeEventListener('scroll', pushBounds, true);
    }
    overlayGate.setBrowserTabVisible(false, opts.pid);
    opts.onCleanup();
  };
}

export function attachTakeoverIdleWatcher(
  onReminderChange: (show: boolean) => void,
  timeoutMs = 900_000,
): () => void {
  let timer: ReturnType<typeof setTimeout> | null = null;
  const resetTimer = (): void => {
    onReminderChange(false);
    if (timer) clearTimeout(timer);
    timer = setTimeout(() => onReminderChange(true), timeoutMs);
  };
  resetTimer();
  if (typeof window !== 'undefined') {
    window.addEventListener('pointerdown', resetTimer);
    window.addEventListener('keydown', resetTimer);
  }
  return () => {
    if (timer) clearTimeout(timer);
    if (typeof window !== 'undefined') {
      window.removeEventListener('pointerdown', resetTimer);
      window.removeEventListener('keydown', resetTimer);
    }
  };
}

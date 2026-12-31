import { registerActiveWorkStallReporter } from '../rpc/rpc_diag_hooks';
import { clientDiagRing } from './client_diag_ring';

export const FRAME_SLOW_THRESHOLD_MS = 50;

export type ActiveWorkStallSource = 'stream_flush' | 'push_dispatch';

/**
 * WKWebView / active-work stall probe (zero timers, zero idle rAF).
 * Returns immediately with zero allocations when durationMs <= 50ms.
 */
export function reportActiveWorkStall(
  src: ActiveWorkStallSource,
  durationMs: number,
  nowMs?: number,
): void {
  if (!(durationMs > FRAME_SLOW_THRESHOLD_MS)) return;
  clientDiagRing.record(
    'CLI_JANK',
    4,
    'FRAME_SLOW',
    { src, ms: Math.round(durationMs) },
    { coalesceKey: src, nowMs },
  );
}

/**
 * Starts Chromium/Electron event-driven PerformanceObserver('longtask').
 * On iOS WKWebView (no longtask support), stays silent at idle and relies on
 * reportActiveWorkStall() invoked from stream_batcher & push_router.
 */
export function startFrameJankObserver(): () => void {
  if (typeof PerformanceObserver === 'undefined') {
    return () => {};
  }
  const supported = (PerformanceObserver as unknown as { supportedEntryTypes?: readonly string[] })
    .supportedEntryTypes;
  if (Array.isArray(supported) && !supported.includes('longtask')) {
    return () => {};
  }

  let observer: PerformanceObserver | null = null;
  try {
    observer = new PerformanceObserver((list) => {
      const entries = list.getEntries();
      for (let i = 0; i < entries.length; i += 1) {
        const dur = entries[i]!.duration;
        if (!(dur > FRAME_SLOW_THRESHOLD_MS)) continue;
        clientDiagRing.record(
          'CLI_JANK',
          4,
          'FRAME_SLOW',
          { src: 'longtask', ms: Math.round(dur) },
          { coalesceKey: 'longtask' },
        );
      }
    });
    observer.observe({ type: 'longtask', buffered: false } as PerformanceObserverInit);
  } catch {
    observer?.disconnect();
    observer = null;
  }

  return () => {
    try {
      observer?.disconnect();
    } catch (err) {
      void err;
    }
    observer = null;
  };
}

registerActiveWorkStallReporter(reportActiveWorkStall);

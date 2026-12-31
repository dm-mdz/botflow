import { clientDiagRing } from './client_diag_ring';
import { minuteClock } from '../bindings/minute_clock.svelte';

export const MEM_HIGH_THRESHOLD_BYTES = Math.round(1.5 * 1024 * 1024 * 1024); // 1.5 GiB V8 JS heap
export const MEM_WATCHDOG_INTERVAL_MS = 300_000; // 5 minutes

export interface MemWatchdogOptions {
  thresholdBytes?: number;
  minIntervalMs?: number;
  getUsedJsHeapBytes?: () => number | null;
  isHidden?: () => boolean;
}

interface ChromiumPerformanceMemory {
  usedJSHeapSize?: number;
}

function readDefaultUsedJsHeapBytes(): number | null {
  if (typeof performance === 'undefined') return null;
  const mem = (performance as Performance & { memory?: ChromiumPerformanceMemory }).memory;
  const used = mem?.usedJSHeapSize;
  return typeof used === 'number' && Number.isFinite(used) && used >= 0 ? used : null;
}

function isDefaultHidden(): boolean {
  return typeof document !== 'undefined' && document.hidden === true;
}

/**
 * BF-684 5-minute visible-only V8 JS Heap watchdog piggybacking on `minuteClock.onTick`
 * (zero extra timers). Records `CLI_IPC/4/MEM_HIGH` using strictly allowed diag keys.
 *
 * Scope note: `performance.memory.usedJSHeapSize` measures V8 JS Heap only (not Chromium
 * PartitionAlloc ArrayBufferPartition VMA) and is safely absent (no-op) on iPad WKWebView.
 */
export function startMemWatchdog(opts?: MemWatchdogOptions): () => void {
  const thresholdBytes = Math.max(1, opts?.thresholdBytes ?? MEM_HIGH_THRESHOLD_BYTES);
  const minIntervalMs = Math.max(0, opts?.minIntervalMs ?? MEM_WATCHDOG_INTERVAL_MS);
  const getUsedBytes = opts?.getUsedJsHeapBytes ?? readDefaultUsedJsHeapBytes;
  const isHidden = opts?.isHidden ?? isDefaultHidden;

  let lastCheckedAt = 0;
  let breachCount = 0;

  return minuteClock.onTick((nowMs) => {
    if (isHidden()) return;
    if (lastCheckedAt > 0 && nowMs - lastCheckedAt < minIntervalMs) return;
    lastCheckedAt = nowMs;

    const usedBytes = getUsedBytes();
    if (usedBytes === null || !Number.isFinite(usedBytes) || usedBytes < thresholdBytes) {
      return;
    }

    breachCount += 1;
    clientDiagRing.record(
      'CLI_IPC',
      4,
      'MEM_HIGH',
      {
        bytes: Math.round(usedBytes),
        count: breachCount,
        src: 'js_heap',
        state: 'high',
      },
      { coalesceKey: 'js_heap_high', nowMs },
    );
  });
}

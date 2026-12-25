export interface SyncRefreshSchedulerOptions {
  initialDebounceMs?: number;
  minCooldownMs?: number;
  isHidden?: () => boolean;
  now?: () => number;
  run: () => Promise<void>;
}

function isBrowserDocumentHidden(): boolean {
  return typeof document !== 'undefined' && document.hidden === true;
}

/**
 * Single-flight, cooldown-bounded, visibility-aware refresh scheduler (BF-684).
 *
 * Invariants:
 * - Zero overlapping `run()` invocations (`inFlight` mutex).
 * - Zero timer wakeups or RPCs while hidden; marks `dirty` and flushes once on resume.
 * - First cold-idle trigger fires after `initialDebounceMs`; subsequent bursts wait at least
 *   `minCooldownMs` after completion.
 * - Rejections from `run()` are caught and `dirty` is re-armed inside `finally`.
 * - `reset()` clears timers, cooldown history, and hidden state for host-switches / tests.
 */
export class SyncRefreshScheduler {
  private readonly initialDebounceMs: number;
  private readonly minCooldownMs: number;
  private readonly checkHidden: () => boolean;
  private readonly now: () => number;
  private readonly run: () => Promise<void>;

  private timer: ReturnType<typeof setTimeout> | null = null;
  private inFlight = false;
  private dirty = false;
  private hidden = false;
  private lastCompletedAt = 0;
  private disposed = false;
  private epoch = 0;

  constructor(opts: SyncRefreshSchedulerOptions) {
    this.initialDebounceMs = Math.max(0, opts.initialDebounceMs ?? 500);
    this.minCooldownMs = Math.max(0, opts.minCooldownMs ?? 2000);
    this.checkHidden = opts.isHidden ?? isBrowserDocumentHidden;
    this.now = opts.now ?? (() => Date.now());
    this.run = opts.run;
  }

  private effectiveHidden(): boolean {
    return this.hidden || this.checkHidden();
  }

  private clearTimer(): void {
    if (this.timer !== null) {
      clearTimeout(this.timer);
      this.timer = null;
    }
  }

  private armTimer(delayMs: number): void {
    this.clearTimer();
    const myEpoch = this.epoch;
    this.timer = setTimeout(() => {
      if (myEpoch !== this.epoch) return;
      void this.execute(myEpoch);
    }, Math.max(0, delayMs));
  }

  private computeDelayMs(): number {
    const elapsed =
      this.lastCompletedAt > 0
        ? Math.max(0, this.now() - this.lastCompletedAt)
        : this.minCooldownMs;
    const cooldownRemaining = Math.max(0, this.minCooldownMs - elapsed);
    return Math.max(this.initialDebounceMs, cooldownRemaining);
  }

  schedule(): void {
    if (this.disposed) return;
    if (this.effectiveHidden()) {
      this.clearTimer();
      this.dirty = true;
      return;
    }
    if (this.inFlight) {
      this.dirty = true;
      return;
    }
    this.armTimer(this.computeDelayMs());
  }

  private async execute(myEpoch: number): Promise<void> {
    this.timer = null;
    if (this.disposed || myEpoch !== this.epoch) return;
    if (this.effectiveHidden()) {
      this.dirty = true;
      return;
    }
    this.inFlight = true;
    this.dirty = false;
    try {
      await this.run();
    } catch {
      // Swallowed to prevent unhandledRejection inside timer callback; callers handle logging.
    } finally {
      if (myEpoch === this.epoch) {
        this.inFlight = false;
        this.lastCompletedAt = this.now();
        if (!this.disposed && this.dirty && !this.effectiveHidden()) {
          this.dirty = false;
          this.armTimer(Math.max(this.initialDebounceMs, this.minCooldownMs));
        }
      }
    }
  }

  setHidden(nextHidden: boolean): void {
    if (nextHidden) {
      this.hidden = true;
      if (this.timer !== null) {
        this.clearTimer();
        this.dirty = true;
      }
      return;
    }
    this.hidden = false;
    if (this.dirty && !this.inFlight && !this.disposed) {
      this.dirty = false;
      this.schedule();
    }
  }

  cancelPending(): void {
    this.clearTimer();
    this.dirty = false;
  }

  reset(): void {
    this.epoch += 1;
    this.clearTimer();
    this.inFlight = false;
    this.dirty = false;
    this.hidden = false;
    this.lastCompletedAt = 0;
    this.disposed = false;
  }

  dispose(): void {
    this.epoch += 1;
    this.disposed = true;
    this.clearTimer();
    this.dirty = false;
    this.inFlight = false;
  }
}

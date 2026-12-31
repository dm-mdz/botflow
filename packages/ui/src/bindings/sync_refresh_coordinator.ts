export interface SyncRefreshSchedulerOptions {
  initialDebounceMs?: number; minCooldownMs?: number;
  isHidden?: () => boolean; now?: () => number; run: () => Promise<void>;
}

const isDocHidden = (): boolean => typeof document !== 'undefined' && document.hidden === true;

/** Single-flight, cooldown-bounded, visibility-aware refresh scheduler (BF-684). */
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
    this.checkHidden = opts.isHidden ?? isDocHidden;
    this.now = opts.now ?? (() => Date.now());
    this.run = opts.run;
  }

  private effectiveHidden = (): boolean => this.hidden || this.checkHidden();
  private clearTimer(): void {
    if (this.timer !== null) clearTimeout(this.timer);
    this.timer = null;
  }
  private armTimer(delayMs: number): void {
    this.clearTimer();
    const myEpoch = this.epoch;
    this.timer = setTimeout(() => { if (myEpoch === this.epoch) void this.execute(myEpoch); }, Math.max(0, delayMs));
  }
  schedule(): void {
    if (this.disposed) return;
    if (this.effectiveHidden() || this.inFlight) {
      if (this.effectiveHidden()) this.clearTimer();
      this.dirty = true;
      return;
    }
    const elapsed = this.lastCompletedAt > 0 ? Math.max(0, this.now() - this.lastCompletedAt) : this.minCooldownMs;
    this.armTimer(Math.max(this.initialDebounceMs, Math.max(0, this.minCooldownMs - elapsed)));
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
    try { await this.run(); } catch (err) { void err; } finally {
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
    this.hidden = nextHidden;
    if (nextHidden && this.timer !== null) {
      this.clearTimer();
      this.dirty = true;
    } else if (!nextHidden && this.dirty && !this.inFlight && !this.disposed) {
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
    this.cancelPending();
    this.inFlight = this.hidden = this.disposed = false;
    this.lastCompletedAt = 0;
  }
  dispose(): void {
    this.epoch += 1;
    this.disposed = true;
    this.cancelPending();
    this.inFlight = false;
  }
}

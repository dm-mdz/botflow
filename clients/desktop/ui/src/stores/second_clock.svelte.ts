import { isTouchTabletHost } from '../rpc/host_bridge';

const SECOND_CLOCK_INTERVAL_MS = 1_000;
const FIRST_SUBSECOND_TICK_MS = 250;

/**
 * BF-670: Ref-counted shared 1-second reactive clock for active streaming UI panels.
 * - Zero timers and zero global listeners when subscriberCount === 0.
 * - Immediately refreshes `nowMs = Date.now()` on every `subscribe()` to avoid stale first frames.
 * - Automatically pauses when hidden/backgrounded and resumes with an immediate sync on foreground.
 */
class SecondClockStore {
  nowMs = $state<number>(Date.now());
  private subscribers = 0;
  private timer: ReturnType<typeof setInterval> | null = null;
  private firstTickTimer: ReturnType<typeof setTimeout> | null = null;
  private docHidden = false;
  private powerHidden = false;
  private tabletBgHidden = false;
  private windowBlurred = false;
  private listenersBound = false;

  get subscriberCount(): number {
    return this.subscribers;
  }

  get isRunning(): boolean {
    return this.timer !== null;
  }

  private isPaused(): boolean {
    return this.docHidden || this.powerHidden || this.tabletBgHidden || this.windowBlurred;
  }

  tickNow(): void {
    this.nowMs = Date.now();
  }

  setPowerHidden(hidden: boolean): void {
    const next = Boolean(hidden);
    if (this.powerHidden === next) return;
    this.powerHidden = next;
    this.syncRunningState();
  }

  private syncRunningState(): void {
    if (this.isPaused()) {
      this.stopTimer();
    } else if (this.subscribers > 0) {
      this.nowMs = Date.now();
      this.startTimer();
    }
  }

  private startTimer(): void {
    if (this.subscribers <= 0 || this.isPaused() || this.timer !== null) return;
    this.timer = setInterval(() => {
      this.nowMs = Date.now();
    }, SECOND_CLOCK_INTERVAL_MS);
  }

  private scheduleSubsecondTick(): void {
    if (this.subscribers <= 0 || this.isPaused() || this.firstTickTimer !== null) return;
    this.firstTickTimer = setTimeout(() => {
      this.firstTickTimer = null;
      if (this.subscribers > 0 && !this.isPaused()) {
        this.nowMs = Date.now();
      }
    }, FIRST_SUBSECOND_TICK_MS);
  }

  private stopTimer(): void {
    if (this.firstTickTimer !== null) {
      clearTimeout(this.firstTickTimer);
      this.firstTickTimer = null;
    }
    if (this.timer !== null) {
      clearInterval(this.timer);
      this.timer = null;
    }
  }

  private readonly onVisibilityChange = (): void => {
    this.docHidden = typeof document !== 'undefined' ? document.hidden : false;
    this.syncRunningState();
  };

  private readonly onPageShow = (ev?: PageTransitionEvent): void => {
    if (isTouchTabletHost() && ev?.persisted === true) {
      this.tabletBgHidden = false;
      this.docHidden = false;
      this.syncRunningState();
      return;
    }
    this.onVisibilityChange();
  };

  private readonly onWindowBlur = (): void => {
    if (isTouchTabletHost() && typeof document !== 'undefined' && !document.hidden) return;
    this.windowBlurred = true;
    this.syncRunningState();
  };

  private readonly onWindowFocus = (): void => {
    this.windowBlurred = false;
    this.docHidden = typeof document !== 'undefined' ? document.hidden : false;
    this.syncRunningState();
  };

  private readonly onBackgroundSuspend = (): void => {
    this.tabletBgHidden = true;
    this.syncRunningState();
  };

  private readonly onResumeVisible = (): void => {
    this.tabletBgHidden = false;
    this.docHidden = false;
    this.windowBlurred = false;
    this.syncRunningState();
  };

  private bindListeners(): void {
    if (this.listenersBound) return;
    this.listenersBound = true;
    if (typeof document !== 'undefined') {
      document.addEventListener('visibilitychange', this.onVisibilityChange);
    }
    if (typeof window !== 'undefined') {
      window.addEventListener('blur', this.onWindowBlur);
      window.addEventListener('focus', this.onWindowFocus);
      window.addEventListener('pageshow', this.onPageShow);
      window.addEventListener('bf-tablet-background', this.onBackgroundSuspend);
      window.addEventListener('bf-tablet-resume', this.onResumeVisible);
    }
  }

  private unbindListeners(): void {
    if (!this.listenersBound) return;
    this.listenersBound = false;
    this.tabletBgHidden = false;
    this.windowBlurred = false;
    if (typeof document !== 'undefined') {
      document.removeEventListener('visibilitychange', this.onVisibilityChange);
    }
    if (typeof window !== 'undefined') {
      window.removeEventListener('blur', this.onWindowBlur);
      window.removeEventListener('focus', this.onWindowFocus);
      window.removeEventListener('pageshow', this.onPageShow);
      window.removeEventListener('bf-tablet-background', this.onBackgroundSuspend);
      window.removeEventListener('bf-tablet-resume', this.onResumeVisible);
    }
  }

  subscribe(): () => void {
    this.nowMs = Date.now();
    this.subscribers += 1;
    if (this.subscribers === 1) {
      this.docHidden = typeof document !== 'undefined' ? document.hidden : false;
      this.tabletBgHidden = false;
      this.windowBlurred =
        !isTouchTabletHost() &&
        typeof document !== 'undefined' &&
        typeof document.hasFocus === 'function'
          ? !document.hasFocus()
          : false;
      this.bindListeners();
      this.startTimer();
    }
    this.scheduleSubsecondTick();
    let disposed = false;
    return () => {
      if (disposed) return;
      disposed = true;
      this.subscribers = Math.max(0, this.subscribers - 1);
      if (this.subscribers === 0) {
        this.stopTimer();
        this.unbindListeners();
      }
    };
  }
}

export const secondClock = new SecondClockStore();

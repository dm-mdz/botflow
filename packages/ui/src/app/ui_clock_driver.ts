import { isTouchTabletHost } from '../rpc/host_bridge';
import {
  attachMinuteClockDriver,
  minuteClock,
  type MinuteClockDriver,
} from '../bindings/minute_clock.svelte';
import {
  attachSecondClockDriver,
  secondClock,
  type SecondClockDriver,
} from '../bindings/second_clock.svelte';

export const MINUTE_CLOCK_INTERVAL_MS = 60_000;
export const SECOND_CLOCK_INTERVAL_MS = 1_000;
export const FIRST_SUBSECOND_TICK_MS = 250;

export interface UiClockDriverHandle {
  install(opts?: { autoStartMinuteClock?: boolean }): void;
  dispose(): void;
  isInstalled(): boolean;
}

function readLifecycleStateFromEvent(ev: Event): string {
  const detail = (ev as CustomEvent<{ state?: string } | string>).detail;
  const raw = typeof detail === 'string' ? detail : detail?.state;
  return String(raw ?? '').trim().toLowerCase();
}

function createMinuteClockPlatformDriver(): MinuteClockDriver {
  let alignTimer: ReturnType<typeof setTimeout> | null = null;
  let intervalTimer: ReturnType<typeof setInterval> | null = null;
  let visibilityBound = false;
  let running = false;
  let bgSuspended = false;

  const clearTimers = (): void => {
    if (alignTimer !== null) {
      clearTimeout(alignTimer);
      alignTimer = null;
    }
    if (intervalTimer !== null) {
      clearInterval(intervalTimer);
      intervalTimer = null;
    }
  };

  const scheduleAligned = (): void => {
    clearTimers();
    if (
      bgSuspended ||
      (typeof document !== 'undefined' &&
        (document.hidden || document.visibilityState === 'hidden'))
    ) {
      return;
    }
    const now = Date.now();
    const delayToNextMinute = Math.max(
      1000,
      MINUTE_CLOCK_INTERVAL_MS - (now % MINUTE_CLOCK_INTERVAL_MS),
    );
    alignTimer = setTimeout(() => {
      alignTimer = null;
      if (!running || bgSuspended) return;
      minuteClock.tickNow(Date.now());
      intervalTimer = setInterval(() => {
        if (!running || bgSuspended) return;
        if (typeof document !== 'undefined' && document.hidden) return;
        minuteClock.tickNow(Date.now());
      }, MINUTE_CLOCK_INTERVAL_MS);
    }, delayToNextMinute);
  };

  const handleVisibilityChange = (): void => {
    if (typeof document === 'undefined') return;
    if (document.hidden || document.visibilityState === 'hidden') {
      clearTimers();
      return;
    }
    bgSuspended = false;
    if (running) {
      minuteClock.syncNow(Date.now());
      scheduleAligned();
    }
  };

  const handleTabletBackground = (): void => {
    bgSuspended = true;
    clearTimers();
  };

  const handleTabletResume = (): void => {
    bgSuspended = false;
    if (running) {
      minuteClock.syncNow(Date.now());
      scheduleAligned();
    }
  };

  const handleVisibleWindowResume = (): void => {
    if (typeof document !== 'undefined' && (document.hidden || document.visibilityState === 'hidden')) return;
    handleTabletResume();
  };

  const handleLifecycleState = (ev: Event): void => {
    const st = readLifecycleStateFromEvent(ev);
    if (st === 'inactive' || st === 'paused') handleTabletBackground();
    else if (st === 'resumed' || st === 'active') handleTabletResume();
  };

  const start = (): void => {
    if (running) return;
    running = true;
    bgSuspended = false;
    if (!visibilityBound) {
      if (typeof document !== 'undefined') document.addEventListener('visibilitychange', handleVisibilityChange);
      if (typeof window !== 'undefined') {
        window.addEventListener('bf-tablet-background', handleTabletBackground);
        window.addEventListener('bf-tablet-resume', handleTabletResume);
        window.addEventListener('bf-lifecycle-state', handleLifecycleState);
        window.addEventListener('focus', handleVisibleWindowResume);
        window.addEventListener('pageshow', handleVisibleWindowResume);
      }
      visibilityBound = true;
    }
    scheduleAligned();
  };

  const stop = (): void => {
    running = false;
    bgSuspended = false;
    clearTimers();
    if (visibilityBound) {
      if (typeof document !== 'undefined') document.removeEventListener('visibilitychange', handleVisibilityChange);
      if (typeof window !== 'undefined') {
        window.removeEventListener('bf-tablet-background', handleTabletBackground);
        window.removeEventListener('bf-tablet-resume', handleTabletResume);
        window.removeEventListener('bf-lifecycle-state', handleLifecycleState);
        window.removeEventListener('focus', handleVisibleWindowResume);
        window.removeEventListener('pageshow', handleVisibleWindowResume);
      }
      visibilityBound = false;
    }
  };

  return { start, stop };
}

interface SecondClockWindowHandlers {
  onVisibilityChange: () => void;
  onWindowBlur: () => void;
  onWindowFocus: () => void;
  onPageShow: (ev?: Event) => void;
  onBackgroundSuspend: () => void;
  onResumeVisible: () => void;
  onLifecycleState: (ev: Event) => void;
}

function toggleSecondClockListeners(bind: boolean, h: SecondClockWindowHandlers): void {
  const docOp = bind ? 'addEventListener' : 'removeEventListener';
  if (typeof document !== 'undefined') {
    document[docOp]('visibilitychange', h.onVisibilityChange);
  }
  if (typeof window !== 'undefined') {
    window[docOp]('blur', h.onWindowBlur);
    window[docOp]('focus', h.onWindowFocus);
    window[docOp]('pageshow', h.onPageShow);
    window[docOp]('bf-tablet-background', h.onBackgroundSuspend);
    window[docOp]('bf-tablet-resume', h.onResumeVisible);
    window[docOp]('bf-lifecycle-state', h.onLifecycleState);
  }
}

function createSecondClockPlatformDriver(): SecondClockDriver {
  let timer: ReturnType<typeof setInterval> | null = null;
  let firstTickTimer: ReturnType<typeof setTimeout> | null = null;
  let docHidden = false;
  let powerHidden = false;
  let tabletBgHidden = false;
  let lifecycleInactive = false;
  let windowBlurred = false;
  let listenersBound = false;
  const isPaused = (): boolean => docHidden || powerHidden || tabletBgHidden || lifecycleInactive || windowBlurred;
  const stopTimer = (): void => {
    if (firstTickTimer !== null) {
      clearTimeout(firstTickTimer);
      firstTickTimer = null;
    }
    if (timer !== null) {
      clearInterval(timer);
      timer = null;
    }
  };
  const startTimer = (): void => {
    if (secondClock.subscriberCount <= 0 || isPaused() || timer !== null) return;
    timer = setInterval(() => secondClock.tickNow(), SECOND_CLOCK_INTERVAL_MS);
  };
  const scheduleSubsecondTick = (): void => {
    if (secondClock.subscriberCount !== 1 || isPaused() || firstTickTimer !== null) return;
    firstTickTimer = setTimeout(() => {
      firstTickTimer = null;
      if (secondClock.subscriberCount > 0 && !isPaused()) secondClock.tickNow();
    }, FIRST_SUBSECOND_TICK_MS);
  };
  const syncRunningState = (): void => {
    if (isPaused()) stopTimer();
    else if (secondClock.subscriberCount > 0) {
      secondClock.tickNow();
      startTimer();
    }
  };
  const onVisibilityChange = (): void => {
    docHidden = typeof document !== 'undefined' ? document.hidden : false;
    if (!docHidden) lifecycleInactive = false;
    syncRunningState();
  };
  const onPageShow = (ev?: Event): void => {
    if (isTouchTabletHost() && (ev as PageTransitionEvent | undefined)?.persisted === true) {
      tabletBgHidden = false;
      lifecycleInactive = false;
      docHidden = false;
      syncRunningState();
      return;
    }
    onVisibilityChange();
  };
  const onWindowBlur = (): void => {
    if (isTouchTabletHost() && typeof document !== 'undefined' && !document.hidden) return;
    windowBlurred = true;
    syncRunningState();
  };
  const onWindowFocus = (): void => {
    windowBlurred = false;
    lifecycleInactive = false;
    docHidden = typeof document !== 'undefined' ? document.hidden : false;
    syncRunningState();
  };
  const onBackgroundSuspend = (): void => {
    tabletBgHidden = true;
    syncRunningState();
  };
  const onResumeVisible = (): void => {
    tabletBgHidden = false;
    lifecycleInactive = false;
    docHidden = false;
    windowBlurred = false;
    syncRunningState();
  };
  const onLifecycleState = (ev: Event): void => {
    const st = readLifecycleStateFromEvent(ev);
    if (st === 'inactive' || st === 'paused') {
      lifecycleInactive = true;
      syncRunningState();
    } else if (st === 'resumed' || st === 'active') {
      lifecycleInactive = false;
      syncRunningState();
    }
  };
  const handlers: SecondClockWindowHandlers = {
    onVisibilityChange, onWindowBlur, onWindowFocus, onPageShow,
    onBackgroundSuspend, onResumeVisible, onLifecycleState,
  };
  const bindListeners = (): void => {
    if (listenersBound) return;
    listenersBound = true;
    toggleSecondClockListeners(true, handlers);
  };
  const unbindListeners = (): void => {
    if (!listenersBound) return;
    listenersBound = false;
    tabletBgHidden = false;
    windowBlurred = false;
    toggleSecondClockListeners(false, handlers);
  };
  return {
    onFirstSubscriber(): void {
      docHidden = typeof document !== 'undefined' ? document.hidden : false;
      tabletBgHidden = false;
      windowBlurred = !isTouchTabletHost() && typeof document !== 'undefined' && typeof document.hasFocus === 'function' ? !document.hasFocus() : false;
      bindListeners();
      startTimer();
    },
    onSubscriberAdded(): void { scheduleSubsecondTick(); },
    onLastSubscriber(): void {
      stopTimer();
      unbindListeners();
    },
    setPowerHidden(hidden: boolean): void {
      const next = Boolean(hidden);
      if (powerHidden === next) return;
      powerHidden = next;
      syncRunningState();
    },
    setLifecycleInactive(inactive: boolean): void {
      const next = Boolean(inactive);
      if (lifecycleInactive === next) return;
      lifecycleInactive = next;
      syncRunningState();
    },
    isRunning(): boolean { return timer !== null; },
  };
}

export function createUiClockDriver(): UiClockDriverHandle {
  const minuteDriver = createMinuteClockPlatformDriver();
  const secondDriver = createSecondClockPlatformDriver();
  let installed = false;

  return {
    install(opts?: { autoStartMinuteClock?: boolean }): void {
      if (!installed) {
        installed = true;
        attachMinuteClockDriver(minuteDriver);
        attachSecondClockDriver(secondDriver);
      }
      if (opts?.autoStartMinuteClock && typeof window !== 'undefined' && typeof document !== 'undefined') {
        minuteClock.start();
      }
    },
    dispose(): void {
      if (!installed) return;
      installed = false;
      minuteDriver.stop();
      secondDriver.onLastSubscriber();
      attachMinuteClockDriver(null);
      attachSecondClockDriver(null);
    },
    isInstalled(): boolean {
      return installed;
    },
  };
}

let activeDriver: UiClockDriverHandle | null = null;

export function installUiClockDriver(opts?: { autoStartMinuteClock?: boolean }): () => void {
  if (!activeDriver) {
    activeDriver = createUiClockDriver();
  }
  activeDriver.install(opts);
  const handle = activeDriver;
  return () => {
    if (activeDriver === handle) {
      activeDriver.dispose();
      activeDriver = null;
    }
  };
}

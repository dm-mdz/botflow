import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { createAppCoreCoordinator, mountAppLifecycle } from '../app/app_lifecycle';
import { rpcClient } from '../rpc/client';
import { controlPrimaryRedirector } from '../bindings/control_primary_redirector.svelte';
import { secondClock } from '../bindings/second_clock.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { mockHostBridge, resetTestHarness } from './test_harness';

function setDocHidden(hidden: boolean): () => void {
  const prev = Object.getOwnPropertyDescriptor(document, 'hidden');
  Object.defineProperty(document, 'hidden', { configurable: true, get: () => hidden });
  return () => {
    if (prev) Object.defineProperty(document, 'hidden', prev);
    else delete (document as unknown as { hidden?: boolean }).hidden;
  };
}

describe('BF-719: pageshow hidden startup, blur vs doc/RPC split, secondClock powerHidden, and single foreground resume edge', () => {
  let restoreDoc: () => void = () => {};

  beforeEach(() => {
    resetTestHarness();
    vi.restoreAllMocks();
    secondClock.setPowerHidden(false);
    restoreDoc = setDocHidden(false);
  });

  afterEach(() => {
    restoreDoc();
    secondClock.setPowerHidden(false);
    vi.useRealTimers();
    vi.restoreAllMocks();
  });

  it('Win hidden startup (document.hidden=true, needsInitialPair=false) + pageshow(persisted=false) keeps hidden classes, defers bootstrapCoreData, keeps secondClock stopped, and flushes ONCE on first reveal', () => {
    vi.useFakeTimers();
    restoreDoc();
    restoreDoc = setDocHidden(true);

    mockHostBridge({ isControlOnly: false, hostPlatform: 'desktop', windowChromeStyle: 'win' });
    const connectSpy = vi.spyOn(rpcClient, 'connectPush').mockImplementation(() => undefined);
    const rpcHiddenSpy = vi.spyOn(rpcClient, 'setDocumentHidden');
    const streamHiddenSpy = vi.spyOn(streamStore, 'setDocumentHidden');
    const resumeSpy = vi.spyOn(controlPrimaryRedirector, 'onForegroundResume').mockImplementation(() => undefined);
    const coordinator = createAppCoreCoordinator({ onSyncedProject: () => undefined });
    const bootSpy = vi.spyOn(coordinator, 'bootstrapCoreData').mockResolvedValue();

    const unsubClock = secondClock.subscribe();
    const hiddenEvents: boolean[] = [];
    const unmount = mountAppLifecycle({
      coordinator,
      needsInitialPair: false,
      getAppEl: () => undefined,
      getActiveProjId: () => 0,
      onToggleSidebar: () => undefined,
      onOpenWorkbenchTab: () => undefined,
      onApplyResponsiveWidth: () => undefined,
      onWindowHiddenChange: (h) => hiddenEvents.push(h),
    });

    try {
      expect(connectSpy).toHaveBeenCalledTimes(1);
      expect(bootSpy).toHaveBeenCalledTimes(0);
      expect(document.documentElement.classList.contains('bf-window-hidden')).toBe(true);
      expect(document.documentElement.classList.contains('bf-doc-hidden')).toBe(true);
      expect(rpcHiddenSpy).toHaveBeenLastCalledWith(true);
      expect(streamHiddenSpy).toHaveBeenLastCalledWith(true);
      expect(secondClock.isRunning).toBe(false);
      expect(resumeSpy).toHaveBeenCalledTimes(0);

      // HTML5 initial pageshow(persisted=false) while still hidden MUST NOT clear hidden state or start timers/bootstrap
      const psEv = new Event('pageshow') as PageTransitionEvent;
      Object.defineProperty(psEv, 'persisted', { value: false });
      window.dispatchEvent(psEv);

      expect(document.documentElement.classList.contains('bf-window-hidden')).toBe(true);
      expect(document.documentElement.classList.contains('bf-doc-hidden')).toBe(true);
      expect(secondClock.isRunning).toBe(false);
      expect(bootSpy).toHaveBeenCalledTimes(0);
      expect(resumeSpy).toHaveBeenCalledTimes(0);

      // First real hidden -> visible transition flushes bootstrapCoreData & onForegroundResume EXACTLY ONCE
      restoreDoc();
      restoreDoc = setDocHidden(false);
      document.dispatchEvent(new Event('visibilitychange'));
      window.dispatchEvent(new Event('focus'));
      window.dispatchEvent(psEv);

      expect(document.documentElement.classList.contains('bf-window-hidden')).toBe(false);
      expect(document.documentElement.classList.contains('bf-doc-hidden')).toBe(false);
      expect(secondClock.isRunning).toBe(true);
      expect(bootSpy).toHaveBeenCalledTimes(1);
      expect(resumeSpy).toHaveBeenCalledTimes(1);
      expect(hiddenEvents.at(-1)).toBe(false);
    } finally {
      unsubClock();
      unmount();
      coordinator.dispose();
    }
  });

  it('screen locked (powerHidden=true) + visible pageshow/focus keeps secondClock STOPPED and doc/RPC paused until unlock', () => {
    vi.useFakeTimers();
    let powerCb: ((hidden: boolean) => void) | null = null;
    mockHostBridge({
      isControlOnly: false,
      hostPlatform: 'desktop',
      windowChromeStyle: 'linux',
      onPowerVisibility: (cb) => {
        powerCb = cb;
        return () => { powerCb = null; };
      },
    });
    const resumeSpy = vi.spyOn(controlPrimaryRedirector, 'onForegroundResume').mockImplementation(() => undefined);
    const coordinator = createAppCoreCoordinator({ onSyncedProject: () => undefined });
    const unsubClock = secondClock.subscribe();
    const unmount = mountAppLifecycle({
      coordinator,
      needsInitialPair: true,
      getAppEl: () => undefined,
      getActiveProjId: () => 0,
      onToggleSidebar: () => undefined,
      onOpenWorkbenchTab: () => undefined,
      onApplyResponsiveWidth: () => undefined,
      onWindowHiddenChange: () => undefined,
    });

    try {
      expect(secondClock.isRunning).toBe(true);
      powerCb!(true);
      expect(secondClock.isRunning).toBe(false);
      expect(document.documentElement.classList.contains('bf-doc-hidden')).toBe(true);
      expect(document.documentElement.classList.contains('bf-window-hidden')).toBe(true);

      // Visible focus + pageshow while powerHidden=true MUST NOT restart secondClock or clear hidden
      const beforeNow = secondClock.nowMs;
      window.dispatchEvent(new Event('focus'));
      const psEv = new Event('pageshow') as PageTransitionEvent;
      Object.defineProperty(psEv, 'persisted', { value: false });
      window.dispatchEvent(psEv);
      vi.advanceTimersByTime(3_000);

      expect(secondClock.isRunning).toBe(false);
      expect(secondClock.nowMs).toBe(beforeNow);
      expect(document.documentElement.classList.contains('bf-doc-hidden')).toBe(true);
      expect(resumeSpy).toHaveBeenCalledTimes(0);

      // Unlock restores secondClock & fires onForegroundResume ONCE
      powerCb!(false);
      expect(secondClock.isRunning).toBe(true);
      expect(document.documentElement.classList.contains('bf-doc-hidden')).toBe(false);
      expect(resumeSpy).toHaveBeenCalledTimes(1);
    } finally {
      unsubClock();
      unmount();
      coordinator.dispose();
    }
  });

  it('Desktop blur-only pauses visual CSS & secondClock while keeping bf-doc-hidden=false & RPC live; lock->unlock while blurred resumes doc/RPC once while keeping bf-window-hidden until focus', () => {
    vi.useFakeTimers();
    let powerCb: ((hidden: boolean) => void) | null = null;
    mockHostBridge({
      isControlOnly: false,
      hostPlatform: 'desktop',
      windowChromeStyle: 'mac',
      onPowerVisibility: (cb) => {
        powerCb = cb;
        return () => { powerCb = null; };
      },
    });
    const rpcHiddenSpy = vi.spyOn(rpcClient, 'setDocumentHidden');
    const resumeSpy = vi.spyOn(controlPrimaryRedirector, 'onForegroundResume').mockImplementation(() => undefined);
    const coordinator = createAppCoreCoordinator({ onSyncedProject: () => undefined });
    const unsubClock = secondClock.subscribe();
    const hiddenEvents: boolean[] = [];
    const unmount = mountAppLifecycle({
      coordinator,
      needsInitialPair: true,
      getAppEl: () => undefined,
      getActiveProjId: () => 0,
      onToggleSidebar: () => undefined,
      onOpenWorkbenchTab: () => undefined,
      onApplyResponsiveWidth: () => undefined,
      onWindowHiddenChange: (h) => hiddenEvents.push(h),
    });

    try {
      // Blur while visible: bf-window-hidden=true + secondClock stopped, bf-doc-hidden=false + RPC live
      window.dispatchEvent(new Event('blur'));
      expect(document.documentElement.classList.contains('bf-window-hidden')).toBe(true);
      expect(document.documentElement.classList.contains('bf-doc-hidden')).toBe(false);
      expect(rpcHiddenSpy).toHaveBeenLastCalledWith(false);
      expect(secondClock.isRunning).toBe(false);
      expect(hiddenEvents.at(-1)).toBe(true);
      expect(resumeSpy).toHaveBeenCalledTimes(0);

      // Lock -> unlock while still blurred
      powerCb!(true);
      expect(document.documentElement.classList.contains('bf-doc-hidden')).toBe(true);
      expect(rpcHiddenSpy).toHaveBeenLastCalledWith(true);

      powerCb!(false);
      expect(document.documentElement.classList.contains('bf-doc-hidden')).toBe(false);
      expect(rpcHiddenSpy).toHaveBeenLastCalledWith(false);
      expect(document.documentElement.classList.contains('bf-window-hidden')).toBe(true);
      expect(secondClock.isRunning).toBe(false);
      expect(resumeSpy).toHaveBeenCalledTimes(1);

      // Focus clears visualHidden & restarts secondClock without duplicate onForegroundResume
      window.dispatchEvent(new Event('focus'));
      expect(document.documentElement.classList.contains('bf-window-hidden')).toBe(false);
      expect(secondClock.isRunning).toBe(true);
      expect(resumeSpy).toHaveBeenCalledTimes(1);
    } finally {
      unsubClock();
      unmount();
      coordinator.dispose();
    }
  });

  it('single foreground resume edge: sequential bf-tablet-resume + visibilitychange + pageshow(persisted=true) + focus fires onForegroundResume & bootstrapCoreData EXACTLY ONCE', () => {
    restoreDoc();
    restoreDoc = setDocHidden(true);
    mockHostBridge({ isControlOnly: true, hostPlatform: 'ipad', windowChromeStyle: 'mac' });
    vi.spyOn(rpcClient, 'connectPush').mockImplementation(() => undefined);
    const resumeSpy = vi.spyOn(controlPrimaryRedirector, 'onForegroundResume').mockImplementation(() => undefined);
    const coordinator = createAppCoreCoordinator({ onSyncedProject: () => undefined });
    const bootSpy = vi.spyOn(coordinator, 'bootstrapCoreData').mockResolvedValue();

    const unmount = mountAppLifecycle({
      coordinator,
      needsInitialPair: false,
      getAppEl: () => undefined,
      getActiveProjId: () => 0,
      onToggleSidebar: () => undefined,
      onOpenWorkbenchTab: () => undefined,
      onApplyResponsiveWidth: () => undefined,
      onWindowHiddenChange: () => undefined,
    });

    try {
      window.dispatchEvent(new Event('bf-tablet-background'));
      expect(bootSpy).toHaveBeenCalledTimes(0);
      expect(resumeSpy).toHaveBeenCalledTimes(0);

      restoreDoc();
      restoreDoc = setDocHidden(false);
      window.dispatchEvent(new Event('bf-tablet-resume'));
      document.dispatchEvent(new Event('visibilitychange'));
      const psEv = new Event('pageshow') as PageTransitionEvent;
      Object.defineProperty(psEv, 'persisted', { value: true });
      window.dispatchEvent(psEv);
      window.dispatchEvent(new Event('focus'));

      expect(resumeSpy).toHaveBeenCalledTimes(1);
      expect(bootSpy).toHaveBeenCalledTimes(1);
      expect(document.documentElement.classList.contains('bf-doc-hidden')).toBe(false);
      expect(document.documentElement.classList.contains('bf-window-hidden')).toBe(false);
    } finally {
      unmount();
      coordinator.dispose();
    }
  });

  it('S5a #40527 desktop blur-gap: blur -> unmount (1->0) -> focus -> remount (0->1) advances nowMs, while still-blurred remount stays paused until focus', () => {
    vi.useFakeTimers();
    mockHostBridge({ isControlOnly: false, hostPlatform: 'desktop', windowChromeStyle: 'mac' });
    let focused = true;
    const hasFocusSpy = vi.spyOn(document, 'hasFocus').mockImplementation(() => focused);

    try {
      // 1) Blur while subscribed -> unmount (1->0) -> focus happens during 0-subscriber gap -> remount (0->1) MUST run!
      const unsub1 = secondClock.subscribe();
      expect(secondClock.isRunning).toBe(true);
      focused = false;
      window.dispatchEvent(new Event('blur'));
      expect(secondClock.isRunning).toBe(false);
      unsub1();
      expect(secondClock.subscriberCount).toBe(0);

      // Focus occurs while 0 subscribers are bound
      focused = true;
      window.dispatchEvent(new Event('focus'));

      const unsub2 = secondClock.subscribe();
      expect(secondClock.isRunning).toBe(true);
      const t0 = secondClock.nowMs;
      vi.advanceTimersByTime(1_050);
      expect(secondClock.nowMs).toBeGreaterThan(t0);
      unsub2();

      // 2) Still-blurred remount (document.hasFocus() === false) stays paused until focus fires
      focused = false;
      const unsub3 = secondClock.subscribe();
      expect(secondClock.isRunning).toBe(false);
      const frozenAt = secondClock.nowMs;
      vi.advanceTimersByTime(2_000);
      expect(secondClock.nowMs).toBe(frozenAt);

      focused = true;
      window.dispatchEvent(new Event('focus'));
      expect(secondClock.isRunning).toBe(true);
      vi.advanceTimersByTime(1_050);
      expect(secondClock.nowMs).toBeGreaterThan(frozenAt);
      unsub3();
    } finally {
      hasFocusSpy.mockRestore();
    }
  });

  it('S5a #40527 tablet bg-gap: bf-tablet-background -> unmount (1->0) -> bf-tablet-resume -> remount (0->1) advances nowMs', () => {
    vi.useFakeTimers();
    mockHostBridge({ isControlOnly: true, hostPlatform: 'ipad', windowChromeStyle: 'mac' });

    const unsub1 = secondClock.subscribe();
    expect(secondClock.isRunning).toBe(true);
    window.dispatchEvent(new Event('bf-tablet-background'));
    expect(secondClock.isRunning).toBe(false);
    unsub1();
    expect(secondClock.subscriberCount).toBe(0);

    // Resume happens while 0 subscribers are bound
    window.dispatchEvent(new Event('bf-tablet-resume'));

    const unsub2 = secondClock.subscribe();
    expect(secondClock.isRunning).toBe(true);
    const t0 = secondClock.nowMs;
    vi.advanceTimersByTime(1_050);
    expect(secondClock.nowMs).toBeGreaterThan(t0);
    unsub2();
  });

  it('S5a #40527 powerHidden preserved across 1->0->1 subscriber gap until unlock', () => {
    vi.useFakeTimers();
    mockHostBridge({ isControlOnly: false, hostPlatform: 'desktop', windowChromeStyle: 'linux' });
    const hasFocusSpy = vi.spyOn(document, 'hasFocus').mockReturnValue(true);

    try {
      const unsub1 = secondClock.subscribe();
      expect(secondClock.isRunning).toBe(true);
      secondClock.setPowerHidden(true);
      expect(secondClock.isRunning).toBe(false);
      unsub1();
      expect(secondClock.subscriberCount).toBe(0);

      // Remount while screen is still locked MUST keep secondClock stopped
      const unsub2 = secondClock.subscribe();
      expect(secondClock.isRunning).toBe(false);
      const frozenAt = secondClock.nowMs;
      vi.advanceTimersByTime(2_000);
      expect(secondClock.nowMs).toBe(frozenAt);

      // Unlocking immediately resumes timer and advances nowMs
      secondClock.setPowerHidden(false);
      expect(secondClock.isRunning).toBe(true);
      vi.advanceTimersByTime(1_050);
      expect(secondClock.nowMs).toBeGreaterThan(frozenAt);
      unsub2();
    } finally {
      secondClock.setPowerHidden(false);
      hasFocusSpy.mockRestore();
    }
  });
});

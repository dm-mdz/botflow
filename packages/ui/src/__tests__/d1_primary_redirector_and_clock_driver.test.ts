import { afterEach, describe, expect, it, vi } from 'vitest';
import {
  FOLLOWER_POLL_MS as ROOT_FOLLOWER_POLL_MS,
  createFollowerPollController as createFromRoot,
} from '@botflow/core';
import {
  FOLLOWER_POLL_MS,
  createFollowerPollController,
} from '@botflow/core/state/cluster';
import {
  FIRST_SUBSECOND_TICK_MS,
  MINUTE_CLOCK_INTERVAL_MS,
  SECOND_CLOCK_INTERVAL_MS,
  createUiClockDriver,
  installUiClockDriver,
} from '../app/ui_clock_driver';
import { minuteClock } from '../bindings/minute_clock.svelte';
import { secondClock } from '../bindings/second_clock.svelte';

describe('SCOPE-D1-1 (T2 Hard-Lock TMR-01): @botflow/core/state/cluster primary_redirector event-driven lifecycle (0 setInterval, 0 chained setTimeout)', () => {
  afterEach(() => {
    vi.useRealTimers();
    vi.restoreAllMocks();
  });

  it('re-exports FOLLOWER_POLL_MS (20_000) and createFollowerPollController via @botflow/core barrels with 0 setInterval, 0 setTimeout, and idempotent event-driven start/sync/triggerNow', () => {
    vi.useFakeTimers();
    expect(FOLLOWER_POLL_MS).toBe(20_000);
    expect(ROOT_FOLLOWER_POLL_MS).toBe(20_000);
    expect(createFromRoot).toBe(createFollowerPollController);

    const intervalSpy = vi.spyOn(globalThis, 'setInterval');
    const timeoutSpy = vi.spyOn(globalThis, 'setTimeout');
    let eligible = false;
    let ticks = 0;

    const ctrl = createFollowerPollController({
      isEligible: () => eligible,
      isHidden: () => false,
      onPollTick: () => {
        ticks += 1;
      },
    });

    ctrl.start();
    expect(ctrl.isRunning()).toBe(false);
    ctrl.triggerNow();
    vi.advanceTimersByTime(60_000);
    expect(ticks).toBe(0);

    eligible = true;
    ctrl.sync();
    ctrl.start();
    ctrl.sync();
    expect(ctrl.isRunning()).toBe(true);
    expect(intervalSpy).toHaveBeenCalledTimes(0);
    expect(timeoutSpy).toHaveBeenCalledTimes(0);

    // Pure timer advance NEVER polls in T2 (BF-ARCH-20 == 0, TMR-01 retired)
    vi.advanceTimersByTime(60_000);
    expect(ticks).toBe(0);

    // Explicit event-driven triggers execute synchronously when eligible & visible
    ctrl.triggerNow();
    expect(ticks).toBe(1);
    ctrl.triggerNow();
    expect(ticks).toBe(2);
    expect(intervalSpy).toHaveBeenCalledTimes(0);
    expect(timeoutSpy).toHaveBeenCalledTimes(0);

    // Losing eligibility disarms controller with zero further invocations
    eligible = false;
    ctrl.sync();
    ctrl.triggerNow();
    expect(ticks).toBe(2);
    expect(ctrl.isRunning()).toBe(false);

    ctrl.stop();
    expect(ctrl.isRunning()).toBe(false);
  });

  it('pauses immediately on setHidden(true) or hidden hook, resumes without timers, supports restart(), and leaks 0 ticks after stop()', () => {
    vi.useFakeTimers();
    const intervalSpy = vi.spyOn(globalThis, 'setInterval');
    const timeoutSpy = vi.spyOn(globalThis, 'setTimeout');
    let hookHidden = false;
    let ticks = 0;

    const ctrl = createFollowerPollController({
      isEligible: () => true,
      isHidden: () => hookHidden,
      onPollTick: () => {
        ticks += 1;
      },
    });

    ctrl.start();
    expect(ctrl.isRunning()).toBe(true);
    expect(intervalSpy).toHaveBeenCalledTimes(0);
    expect(timeoutSpy).toHaveBeenCalledTimes(0);

    ctrl.setHidden(true);
    expect(ctrl.isRunning()).toBe(false);
    ctrl.triggerNow();
    vi.advanceTimersByTime(60_000);
    expect(ticks).toBe(0);

    ctrl.setHidden(false);
    expect(ctrl.isRunning()).toBe(true);
    expect(intervalSpy).toHaveBeenCalledTimes(0);
    ctrl.triggerNow();
    expect(ticks).toBe(1);

    // Hidden hook flips -> triggerNow disarms without calling onPollTick
    hookHidden = true;
    ctrl.triggerNow();
    expect(ticks).toBe(1);
    expect(ctrl.isRunning()).toBe(false);

    hookHidden = false;
    ctrl.restart();
    expect(ctrl.isRunning()).toBe(true);
    ctrl.triggerNow();
    expect(ticks).toBe(2);

    // stop() is idempotent and leaves zero active timers or triggers
    ctrl.stop();
    ctrl.stop();
    expect(ctrl.isRunning()).toBe(false);
    ctrl.triggerNow();
    vi.advanceTimersByTime(120_000);
    expect(ticks).toBe(2);
    expect(intervalSpy).toHaveBeenCalledTimes(0);
    expect(timeoutSpy).toHaveBeenCalledTimes(0);
  });

  it('isolates both synchronous throws and async rejections via onPollError without breaking subsequent event-driven triggers', async () => {
    vi.useFakeTimers();
    const intervalSpy = vi.spyOn(globalThis, 'setInterval');
    const errors: unknown[] = [];
    let callCount = 0;

    const ctrl = createFollowerPollController({
      isEligible: () => true,
      isHidden: () => false,
      onPollTick: () => {
        callCount += 1;
        if (callCount === 1) throw new Error('sync_probe_boom');
        if (callCount === 2) return Promise.reject(new Error('async_probe_boom'));
        return undefined;
      },
      onPollError: (err) => {
        errors.push(err);
      },
    });

    ctrl.start();
    ctrl.triggerNow();
    expect(callCount).toBe(1);
    expect(errors).toHaveLength(1);
    expect((errors[0] as Error).message).toBe('sync_probe_boom');

    ctrl.triggerNow();
    await Promise.resolve();
    expect(callCount).toBe(2);
    expect(errors).toHaveLength(2);
    expect((errors[1] as Error).message).toBe('async_probe_boom');

    // Controller remains alive and completes the 3rd event trigger normally with 0 timers
    ctrl.triggerNow();
    expect(callCount).toBe(3);
    expect(ctrl.isRunning()).toBe(true);
    expect(intervalSpy).toHaveBeenCalledTimes(0);

    ctrl.stop();
    expect(ctrl.isRunning()).toBe(false);
  });
});

describe('SCOPE-D1-2: app/ui_clock_driver preserves 60s/1s/250ms cadences, visibility suspend, and clean teardown', () => {
  afterEach(() => {
    minuteClock.stop();
    vi.useRealTimers();
    vi.restoreAllMocks();
    installUiClockDriver({ autoStartMinuteClock: false });
  });

  it('drives 60s aligned minuteClock and 1s+250ms ref-counted secondClock with zero leaks on dispose', () => {
    vi.useFakeTimers();
    const baseMs = 1_760_100_000_000;
    vi.setSystemTime(baseMs);

    expect(MINUTE_CLOCK_INTERVAL_MS).toBe(60_000);
    expect(SECOND_CLOCK_INTERVAL_MS).toBe(1_000);
    expect(FIRST_SUBSECOND_TICK_MS).toBe(250);

    const driver = createUiClockDriver();
    driver.install({ autoStartMinuteClock: true });
    expect(driver.isInstalled()).toBe(true);
    expect(minuteClock.isRunning).toBe(true);

    const minTicks: number[] = [];
    const offMin = minuteClock.onTick((ts) => minTicks.push(ts));
    vi.advanceTimersByTime(60_000);
    expect(minTicks).toHaveLength(1);
    vi.advanceTimersByTime(60_000);
    expect(minTicks).toHaveLength(2);

    const unsubSec = secondClock.subscribe();
    expect(secondClock.isRunning).toBe(true);
    const t0 = secondClock.nowMs;
    vi.advanceTimersByTime(250);
    expect(secondClock.nowMs).toBe(t0 + 250);
    vi.advanceTimersByTime(750);
    expect(secondClock.nowMs).toBe(t0 + 1_000);
    vi.advanceTimersByTime(1_000);
    expect(secondClock.nowMs).toBe(t0 + 2_000);

    // Teardown clears all timers and detaches cleanly
    driver.dispose();
    expect(driver.isInstalled()).toBe(false);
    expect(secondClock.isRunning).toBe(false);

    const afterDisposeMinCount = minTicks.length;
    const afterDisposeSecNow = secondClock.nowMs;
    vi.advanceTimersByTime(120_000);
    expect(minTicks.length).toBe(afterDisposeMinCount);
    expect(secondClock.nowMs).toBe(afterDisposeSecNow);

    unsubSec();
    offMin();
  });
});

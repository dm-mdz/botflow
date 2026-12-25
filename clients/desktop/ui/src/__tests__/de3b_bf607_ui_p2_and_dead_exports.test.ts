import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { VoiceMicTester } from '../lib/voice-input-devices';
import { routerStore } from '../stores/router.svelte';
import ActivityRail from '../view/sidebar/ActivityRail.svelte';
import { resetTestHarness, seedDefaultWorkspace } from './test_harness';

describe('BF-607 (3B): P2-W9-01 VoiceMicTester error callback & P2-W91-01 ActivityRail zero-idle-timer', () => {
  afterEach(() => {
    cleanup();
    resetTestHarness();
    vi.useRealTimers();
  });

  it('P2-W9-01: VoiceMicTester invokes onError and stops tracks when AudioContext setup throws', async () => {
    const stopTrack = vi.fn();
    const fakeStream = {
      getAudioTracks: () => [{ stop: stopTrack }],
      getTracks: () => [{ stop: stopTrack }],
    } as unknown as MediaStream;

    const origMediaDevices = navigator.mediaDevices;
    const origAudioCtx = window.AudioContext;
    Object.defineProperty(navigator, 'mediaDevices', {
      value: { getUserMedia: vi.fn().mockResolvedValue(fakeStream) },
      configurable: true,
    });
    Object.defineProperty(window, 'AudioContext', {
      value: class BrokenAudioContext {
        constructor() {
          throw new Error('audio_ctx_init_failed');
        }
      },
      configurable: true,
    });

    try {
      const tester = new VoiceMicTester();
      const onError = vi.fn();
      const onLevel = vi.fn();
      const ok = await tester.start({}, { onLevel, onError });
      expect(ok).toBe(false);
      expect(stopTrack).toHaveBeenCalledTimes(1);
      expect(onError).toHaveBeenCalledTimes(1);
      expect(onError.mock.calls[0]?.[0]).toBeTruthy();
    } finally {
      Object.defineProperty(navigator, 'mediaDevices', {
        value: origMediaDevices,
        configurable: true,
      });
      Object.defineProperty(window, 'AudioContext', {
        value: origAudioCtx,
        configurable: true,
      });
    }
  });

  it('P2-W91-01: ActivityRail stays static when idle (no 4.2s setInterval) and switches on hover or active project change', async () => {
    vi.useFakeTimers();
    const setIntSpy = vi.spyOn(globalThis, 'setInterval');
    seedDefaultWorkspace();
    routerStore.projId = 1;

    const view = render(ActivityRail, { activeProjId: 1 });
    expect(setIntSpy).not.toHaveBeenCalled();
    const brandBtn = screen.getByTestId('rail-project-avatar-btn');
    expect(brandBtn.getAttribute('title')).toContain('Alpha');

    // Advancing idle time by 20s must NOT auto-rotate away from active project Alpha
    await vi.advanceTimersByTimeAsync(20_000);
    expect(brandBtn.getAttribute('title')).toContain('Alpha');

    // Hovering switches once to the next project's lead avatar
    const brandWrap = brandBtn.parentElement!;
    await fireEvent.mouseEnter(brandWrap);
    expect(brandBtn.getAttribute('title')).toContain('Beta');

    // Leaving and waiting idle does not auto-rotate
    await fireEvent.mouseLeave(brandWrap);
    await vi.advanceTimersByTimeAsync(20_000);
    expect(brandBtn.getAttribute('title')).toContain('Beta');

    // Switching active project (1 -> 2 -> 1) syncs directly to the new active project lead
    await view.rerender({ activeProjId: 2 });
    expect(brandBtn.getAttribute('title')).toContain('Beta');
    await view.rerender({ activeProjId: 1 });
    expect(brandBtn.getAttribute('title')).toContain('Alpha');
  });
});

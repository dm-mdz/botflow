import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { VoiceSessionController } from '../components/chat/voice_session_controller';
import { routerStore } from '../bindings/router.svelte';
import ActivityRail from '../shells/wide/sidebar/ActivityRail.svelte';
import { mockRpcTransport, resetTestHarness, seedDefaultWorkspace } from './test_harness';

describe('BF-607 (3B) & BF-838: VoiceMicTester error callback & visibility-paused 4.2s ActivityRail brand carousel (0 setInterval)', () => {
  afterEach(() => {
    cleanup();
    document.documentElement.classList.remove('bf-window-hidden', 'bf-doc-hidden');
    Object.defineProperty(document, 'hidden', { value: false, configurable: true });
    Object.defineProperty(document, 'visibilityState', { value: 'visible', configurable: true });
    resetTestHarness();
    vi.useRealTimers();
    vi.restoreAllMocks();
  });

  it('P2-W9-01: VoiceSessionController surfaces error and resets cleanly when voice.session.start fails', async () => {
    mockRpcTransport(async () => ({ ok: false, error: { code: -206007, name: 'BF_VOICE_E_MIC_BUSY', message: 'busy' } }));
    const onError = vi.fn();
    const ctrl = new VoiceSessionController({ onError });
    await expect(ctrl.start({ convId: 0 })).rejects.toThrow(/占用/);
    expect(ctrl.isRecording).toBe(false);
    expect(onError).not.toHaveBeenCalled();
  });

  // T1-FE-S3A P2 (51163d05 parity, supersedes BF-838 4.2s auto-carousel):
  // 0 setInterval calls (BF-ARCH-20), 0 background auto-rotation over 20s, 0 hover flip;
  // brand avatar switches ONLY when activeProjId changes (1 -> 2 -> 1).
  it('T1-FE-S3A P2 (51163d05 parity): ActivityRail runs 0 setInterval, 0 auto-rotation over 20s, 0 hover flip & syncs only on activeProjId change', async () => {
    vi.useFakeTimers();
    const setIntSpy = vi.spyOn(globalThis, 'setInterval');
    seedDefaultWorkspace();
    routerStore.projId = 1;

    const view = render(ActivityRail, { activeProjId: 1 });
    expect(setIntSpy).not.toHaveBeenCalled();
    const brandBtn = screen.getByTestId('rail-project-avatar-btn');
    expect(brandBtn.getAttribute('title')).toContain('Alpha');

    // Foreground idle for 20s triggers ZERO background auto-rotation
    await vi.advanceTimersByTimeAsync(20_000);
    expect(brandBtn.getAttribute('title')).toContain('Alpha');
    expect(setIntSpy).not.toHaveBeenCalled();

    // Hovering displays tooltip WITHOUT flipping active project slide
    const brandWrap = brandBtn.parentElement!;
    await fireEvent.mouseEnter(brandWrap);
    expect(brandBtn.getAttribute('title')).toContain('Alpha');
    await vi.advanceTimersByTimeAsync(20_000);
    expect(brandBtn.getAttribute('title')).toContain('Alpha');
    await fireEvent.mouseLeave(brandWrap);

    // Switching active project (1 -> 2 -> 1) syncs directly to the active project lead
    await view.rerender({ activeProjId: 2 });
    expect(brandBtn.getAttribute('title')).toContain('Beta');
    await view.rerender({ activeProjId: 1 });
    expect(brandBtn.getAttribute('title')).toContain('Alpha');
    expect(setIntSpy).not.toHaveBeenCalled();
  });
});

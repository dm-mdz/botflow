import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import {
  int16ToPcm16leBase64,
  normalizeNativeMicLevel,
  VoiceRecorderController,
} from '../lib/voice-recorder';
import {
  isTouchTabletHost,
  type NativeMicChunkPayload,
} from '../rpc/host_bridge';
import { draftsStore } from '../stores/drafts.svelte';
import { overlayGate } from '../stores/overlay_gate.svelte';
import { routerStore } from '../stores/router.svelte';
import { voiceAsrConfigStore } from '../stores/voice_asr_config.svelte';
import { workspaceStore } from '../stores/workspace.svelte';
import ComposerBar from '../view/chat/ComposerBar.svelte';
import {
  readKeyboardInsetPx,
  resolveComposerMaxHeightPx,
} from '../view/chat/composer-autosize';
import {
  applyTranscriptForConv,
  dismissTouchComposerFocus,
  installWindowFocusAutoFocus,
  restoreConvDraftFocus,
} from '../view/chat/composer-focus';
import { mockRpcTransport } from './test_harness';

async function readText(relPath: string): Promise<string> {
  const fsId: string = 'node:fs';
  const fsMod = (await import(/* @vite-ignore */ fsId)) as {
    readFileSync: (p: string, enc: 'utf-8') => string;
  };
  return fsMod.readFileSync(relPath, 'utf-8');
}

describe('BF-620: iPad touch voice, keyboard avoidance & smooth 0..100 waveform (desktop zero regression)', () => {
  const origBfHost = window.bfHost;

  beforeEach(() => {
    window.bfHost = undefined;
    document.documentElement.style.removeProperty('--bf-kb-inset');
    delete document.documentElement.dataset.kbOpen;
    draftsStore.clearAll();
    workspaceStore.bots = [];
    routerStore.activePane = 'chat';
    voiceAsrConfigStore.loaded = true;
    voiceAsrConfigStore.enabled = true;
    voiceAsrConfigStore.language = 'zh';
    voiceAsrConfigStore.formatBullets = false;
    mockRpcTransport(async () => ({ ok: true, result: { items: [] } }));
  });

  afterEach(() => {
    window.bfHost = origBfHost;
    document.documentElement.style.removeProperty('--bf-kb-inset');
    delete document.documentElement.dataset.kbOpen;
    mockRpcTransport(null);
    vi.useRealTimers();
    vi.restoreAllMocks();
  });

  it('Part 1a: isTouchTabletHost & focus helpers suppress auto-focus on iPad while preserving Desktop 100%', () => {
    const ta = document.createElement('textarea');
    ta.value = 'hello';
    document.body.appendChild(ta);
    const focusSpy = vi.spyOn(ta, 'focus');
    const selSpy = vi.spyOn(ta, 'setSelectionRange');

    try {
      // Desktop host -> auto-focus enabled
      window.bfHost = { hostPlatform: 'desktop' };
      expect(isTouchTabletHost()).toBe(false);

      restoreConvDraftFocus({
        shouldFocus: true,
        restoredText: 'hello',
        getTextarea: () => ta,
        isStillCurrent: () => true,
        isOverlayOpen: () => false,
        afterTick: (fn) => fn(),
      });
      expect(focusSpy).toHaveBeenCalledTimes(1);

      let draft = 'hello';
      applyTranscriptForConv({
        targetConvId: 10,
        currentConvId: 10,
        text: 'world',
        getDraftText: () => draft,
        setDraftText: (_, v) => { draft = v; },
        getTextarea: () => ta,
        isOverlayOpen: () => false,
        afterTick: (fn) => fn(),
      });
      expect(draft).toBe('hello world');
      expect(focusSpy).toHaveBeenCalledTimes(2);

      // Window focus auto-focuses on desktop
      ta.blur();
      const detachDesk = installWindowFocusAutoFocus({
        getTextarea: () => ta,
        isActive: () => true,
        isDisabled: () => false,
        isOverlayOpen: () => false,
      });
      window.dispatchEvent(new Event('focus'));
      detachDesk();
      expect(focusSpy).toHaveBeenCalledTimes(3);

      // Switch to iPad host -> ALL programmatic auto-focus suppressed!
      focusSpy.mockClear();
      selSpy.mockClear();
      ta.blur();
      window.bfHost = { isControlOnly: true, hostPlatform: 'ipad' };
      expect(isTouchTabletHost()).toBe(true);

      restoreConvDraftFocus({
        shouldFocus: true,
        restoredText: 'hello world',
        getTextarea: () => ta,
        isStillCurrent: () => true,
        isOverlayOpen: () => false,
        afterTick: (fn) => fn(),
      });
      expect(focusSpy).not.toHaveBeenCalled();
      expect(selSpy).not.toHaveBeenCalled();

      let ipadDraft = '你好';
      const afterApply = vi.fn();
      applyTranscriptForConv({
        targetConvId: 20,
        currentConvId: 20,
        text: '世界',
        getDraftText: () => ipadDraft,
        setDraftText: (_, v) => { ipadDraft = v; },
        getTextarea: () => ta,
        isOverlayOpen: () => false,
        afterTick: (fn) => fn(),
        onAfterApply: afterApply,
      });
      expect(ipadDraft).toBe('你好世界');
      expect(afterApply).toHaveBeenCalledTimes(1);
      expect(focusSpy).not.toHaveBeenCalled();
      expect(selSpy).not.toHaveBeenCalled();

      const detachIpad = installWindowFocusAutoFocus({
        getTextarea: () => ta,
        isActive: () => true,
        isDisabled: () => false,
        isOverlayOpen: () => false,
      });
      window.dispatchEvent(new Event('focus'));
      detachIpad();
      expect(focusSpy).not.toHaveBeenCalled();

      // dismissTouchComposerFocus blurs focused textarea on iPad, no-op on desktop
      ta.focus();
      expect(document.activeElement).toBe(ta);
      expect(dismissTouchComposerFocus(ta)).toBe(true);
      expect(document.activeElement).not.toBe(ta);

      window.bfHost = { hostPlatform: 'desktop' };
      ta.focus();
      expect(dismissTouchComposerFocus(ta)).toBe(false);
      expect(document.activeElement).toBe(ta);
    } finally {
      ta.remove();
    }
  });

  it('Part 1b & Part 3: ComposerBar on iPad blurs focused textarea on Mic tap, suppresses overlay-close focus, and lights up speaking wave on native 50ms RMS meter ticks', async () => {
    const chunkListeners: Array<(p: NativeMicChunkPayload) => void> = [];
    const micStart = vi.fn().mockImplementation(async (cb: (p: NativeMicChunkPayload) => void) => {
      chunkListeners.push(cb);
      return { ok: true };
    });
    const micStop = vi.fn().mockResolvedValue({ ok: true });
    window.bfHost = {
      isControlOnly: true,
      hostPlatform: 'ipad',
      nativeMicStart: micStart,
      nativeMicStop: micStop,
    };

    const view = render(ComposerBar, { convId: 6201 });
    await tick();
    const ta = screen.getByTestId('composer-textarea') as HTMLTextAreaElement;
    const box = screen.getByTestId('composer-bar');
    const voiceBtn = screen.getByTestId('composer-voice-btn');

    // Overlay close must NOT auto-focus textarea on iPad
    const release = overlayGate.acquire('test-ipad-overlay');
    await tick();
    release();
    await tick();
    expect(document.activeElement).not.toBe(ta);

    // User explicitly taps/focuses textarea, then taps Mic -> textarea blurs to dismiss soft keyboard
    ta.focus();
    expect(document.activeElement).toBe(ta);
    const blurSpy = vi.spyOn(ta, 'blur');

    await fireEvent.click(voiceBtn);
    await waitFor(() => {
      expect(micStart).toHaveBeenCalledTimes(1);
      expect(box.getAttribute('data-voice-phase')).toBe('listening');
    });
    expect(blurSpy).toHaveBeenCalledTimes(1);
    expect(document.activeElement).not.toBe(ta);

    // Native ~50ms meter-only RMS tick (0.45 normalized -> 45 on 0..100 scale >= SPEAKING_HIGH 12)
    const emit = chunkListeners[0];
    expect(emit).toBeDefined();
    emit?.({ pcm16leBase64: '', sampleRate: 16000, rmsLevel: 0.45, elapsedMs: 50, meterOnly: true });
    await tick();
    expect(box.getAttribute('data-voice-phase')).toBe('speaking');
    expect(voiceBtn.classList.contains('is-active-level')).toBe(true);

    await fireEvent.click(voiceBtn);
    await waitFor(() => {
      expect(micStop).toHaveBeenCalledTimes(1);
      expect(box.getAttribute('data-voice-phase')).toBe('idle');
    });
    view.unmount();
  });

  it('Part 2: Keyboard inset CSS var (--bf-kb-inset) adapts composer maxHeight and matches tablet CSS/Swift contracts', async () => {
    Object.defineProperty(window, 'innerHeight', { value: 768, configurable: true });
    expect(readKeyboardInsetPx()).toBe(0);
    expect(resolveComposerMaxHeightPx()).toBe(176); // floor(768 * 0.28) = 215 -> clamped to 176

    // Simulate native keyboard open (380pt on iPad landscape -> 388pt remaining -> floor(388 * 0.28) = 108px)
    document.documentElement.style.setProperty('--bf-kb-inset', '380px');
    expect(readKeyboardInsetPx()).toBe(380);
    expect(resolveComposerMaxHeightPx()).toBe(108);

    document.documentElement.style.setProperty('--bf-kb-inset', '0px');
    expect(readKeyboardInsetPx()).toBe(0);
    expect(resolveComposerMaxHeightPx()).toBe(176);

    const appCss = await readText('src/view/app.css');
    const tokensCss = await readText('src/view/tokens.css');
    expect(tokensCss).toContain('--bf-kb-inset: 0px;');
    expect(appCss).toContain('padding-bottom: var(--bf-kb-inset, 0px);');
  });

  it('Part 3b: normalizeNativeMicLevel & VoiceRecorderController handle 50ms meterOnly ticks + 200ms 16kHz PCM chunks cleanly', async () => {
    expect(normalizeNativeMicLevel(0)).toBe(0);
    expect(normalizeNativeMicLevel(0.42)).toBe(42);
    expect(normalizeNativeMicLevel(1)).toBe(100);
    expect(normalizeNativeMicLevel(undefined, 0.09)).toBe(98);
    expect(normalizeNativeMicLevel(Number.NaN, 0.18)).toBe(100);

    vi.useFakeTimers();
    const listeners: Array<(p: NativeMicChunkPayload) => void> = [];
    window.bfHost = {
      isControlOnly: true,
      hostPlatform: 'ipad',
      nativeMicStart: vi.fn().mockImplementation(async (cb: (p: NativeMicChunkPayload) => void) => {
        listeners.push(cb);
        return { ok: true };
      }),
      nativeMicStop: vi.fn().mockResolvedValue({ ok: true }),
    };

    const levels: number[] = [];
    const segs: number[] = [];
    const ctrl = new VoiceRecorderController({
      onLevel: (lvl) => levels.push(lvl),
      onSegment: (seg) => { segs.push(seg.durationMs); },
    });
    await ctrl.start();
    const emit = listeners[0]!;

    // 3x 50ms meterOnly ticks must emit smooth 0..100 levels without altering PCM buffer
    emit({ pcm16leBase64: '', sampleRate: 16000, rmsLevel: 0.25, elapsedMs: 50, meterOnly: true });
    vi.advanceTimersByTime(55);
    emit({ pcm16leBase64: '', sampleRate: 16000, rmsLevel: 0.62, elapsedMs: 105, meterOnly: true });
    vi.advanceTimersByTime(55);
    emit({ pcm16leBase64: '', sampleRate: 16000, rmsLevel: 0.84, elapsedMs: 160, meterOnly: true });
    expect(levels).toEqual([25, 62, 84]);
    expect(ctrl.bufferedSamples).toBe(0);

    // 2x 200ms 16kHz PCM chunks still accumulate 6400 samples (400ms) cleanly
    const samples = new Int16Array(3200);
    for (let i = 0; i < samples.length; i += 1) samples[i] = Math.round(Math.sin(i * 0.12) * 14000);
    const b64 = int16ToPcm16leBase64(samples);
    vi.advanceTimersByTime(55);
    emit({ pcm16leBase64: b64, sampleRate: 16000, rmsLevel: 0.71, elapsedMs: 215, meterOnly: false });
    vi.advanceTimersByTime(200);
    emit({ pcm16leBase64: b64, sampleRate: 16000, rmsLevel: 0.68, elapsedMs: 415, meterOnly: false });
    expect(levels).toEqual([25, 62, 84, 71, 68]);
    expect(ctrl.bufferedSamples).toBe(6400);

    await ctrl.stop();
    expect(segs).toEqual([400]);
  });
});

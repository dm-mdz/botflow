// @vitest-environment jsdom
import { readFileSync } from 'node:fs';
import path from 'node:path';
import { cleanup, render, screen } from '@testing-library/svelte';
import { createRawSnippet } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { prefsStore } from '../bindings/prefs.svelte';
import ModalShell from '../components/common/ModalShell.svelte';
import ControlOnlyPairModal from '../components/modals/ControlOnlyPairModal.svelte';
import { hostBridge, type NativeAsrEventPayload } from '../rpc/host_bridge';

function createMockMatchMedia(initialMatches: boolean) {
  let matches = initialMatches;
  const listeners = new Set<(ev: MediaQueryListEvent) => void>();
  const mql = {
    media: '(prefers-color-scheme: dark)',
    get matches() {
      return matches;
    },
    onchange: null,
    addEventListener: vi.fn((type: string, cb: (ev: MediaQueryListEvent) => void) => {
      if (type === 'change') listeners.add(cb);
    }),
    removeEventListener: vi.fn((type: string, cb: (ev: MediaQueryListEvent) => void) => {
      if (type === 'change') listeners.delete(cb);
    }),
    addListener: vi.fn(),
    removeListener: vi.fn(),
    dispatchEvent: vi.fn(),
  } as unknown as MediaQueryList;
  return {
    mql,
    emit(nextDark: boolean) {
      matches = nextDark;
      const ev = { matches: nextDark, media: '(prefers-color-scheme: dark)' } as MediaQueryListEvent;
      for (const cb of [...listeners]) cb(ev);
    },
    listenerCount: () => listeners.size,
  };
}

describe('T4-FE-WA-3: T4-ISS-10 CSS, T4-ISS-11 ModalShell KB Avoidance, T4-ISS-12 3-State Auto Theme & T4-ISS-14 hostBridge.asr*', () => {
  const origMatchMedia = window.matchMedia;
  const origRaf = window.requestAnimationFrame;
  const origCancelRaf = window.cancelAnimationFrame;

  beforeEach(() => {
    cleanup();
    delete (window as unknown as { bfHost?: unknown }).bfHost;
    delete document.documentElement.dataset.desktop;
    delete document.documentElement.dataset.desktopMaterial;
    delete document.documentElement.dataset.hostPlatform;
    delete document.documentElement.dataset.theme;
  });

  afterEach(() => {
    cleanup();
    delete (window as unknown as { bfHost?: unknown }).bfHost;
    window.matchMedia = origMatchMedia;
    window.requestAnimationFrame = origRaf;
    window.cancelAnimationFrame = origCancelRaf;
    vi.restoreAllMocks();
  });

  it('T4-ISS-10 (V-T4-FE-08): app.css disables padding-bottom transition on ios, ipad, and android', () => {
    const appCss = readFileSync(path.resolve(process.cwd(), 'src/styles/app.css'), 'utf8');
    expect(appCss).toMatch(
      /html\[data-host-platform='android'\] \.bf-app,\s*html\[data-host-platform='ios'\] \.bf-app,\s*html\[data-host-platform='ipad'\] \.bf-app\s*\{\s*transition:\s*none;\s*\}/s,
    );
  });

  it('T4-ISS-11 (V-T4-FE-09): ModalShell consumes --bf-kb-inset, shrinks mobile max-height, and runs rAF focusin scrollIntoView with unmount cleanup', () => {
    const modalSource = readFileSync(
      path.resolve(process.cwd(), 'src/components/common/ModalShell.svelte'),
      'utf8',
    );
    expect(modalSource).toContain('padding-bottom: calc(var(--space-4) + var(--bf-kb-inset, 0px));');
    expect(modalSource).toContain('height: calc(100dvh - var(--bf-kb-inset, 0px));');
    expect(modalSource).toContain('max-height: calc(100dvh - var(--bf-kb-inset, 0px));');
    expect(modalSource).toContain('overflow: hidden;');
    expect(modalSource).not.toContain('env(safe-area-inset-top, 0px) - 24px');

    const pendingRafs = new Map<number, FrameRequestCallback>();
    let nextRafId = 1;
    window.requestAnimationFrame = vi.fn((cb: FrameRequestCallback) => {
      const id = nextRafId++;
      pendingRafs.set(id, cb);
      return id;
    });
    window.cancelAnimationFrame = vi.fn((id: number) => {
      pendingRafs.delete(id);
    });
    const flushRafs = () => {
      const entries = [...pendingRafs.entries()];
      pendingRafs.clear();
      for (const [, cb] of entries) cb(16);
    };

    const children = createRawSnippet(() => ({
      render: () => '<div><input data-testid="modal-kb-input" type="text" /></div>',
    }));
    const view = render(ModalShell, {
      open: true,
      title: 'KB Test Modal',
      onClose: vi.fn(),
      children,
    });
    // Flush BF-1060#5a open-focus rAF before testing focusin scrollIntoView rAF
    flushRafs();

    const input = screen.getByTestId('modal-kb-input') as HTMLInputElement;
    const scrollSpy = vi.fn();
    input.scrollIntoView = scrollSpy;

    input.focus();
    input.dispatchEvent(new FocusEvent('focusin', { bubbles: true }));
    expect(scrollSpy).not.toHaveBeenCalled();
    expect(pendingRafs.size).toBe(1);

    flushRafs();
    expect(scrollSpy).toHaveBeenCalledTimes(1);
    expect(scrollSpy).toHaveBeenCalledWith({ block: 'nearest', behavior: 'instant' });

    // Keyboard inset resize re-scrolls currently focused input inside modal
    scrollSpy.mockClear();
    window.dispatchEvent(new CustomEvent('bf-keyboard-inset', { detail: { height: 320 } }));
    expect(pendingRafs.size).toBe(1);
    flushRafs();
    expect(scrollSpy).toHaveBeenCalledWith({ block: 'nearest', behavior: 'instant' });

    // Unmount cleans up listeners & cancels pending focusin scrollIntoView rAF (flush BF-1060#5a restore-focus rAF)
    scrollSpy.mockClear();
    window.dispatchEvent(new CustomEvent('bf-keyboard-inset', { detail: { height: 330 } }));
    expect(pendingRafs.size).toBe(1);
    view.unmount();
    flushRafs();
    expect(scrollSpy).not.toHaveBeenCalled();
    expect(pendingRafs.size).toBe(0);
    window.dispatchEvent(new CustomEvent('bf-keyboard-inset', { detail: { height: 340 } }));
    expect(pendingRafs.size).toBe(0);
    expect(scrollSpy).not.toHaveBeenCalled();
  });

  it('T4-ISS-11 (V-T4-FE-09): ControlOnlyPairModal applies --bf-kb-inset CSS shrink and rAF focusin scrollIntoView', () => {
    const css = readFileSync(
      path.resolve(process.cwd(), 'src/components/modals/control_only_pair_modal.css'),
      'utf8',
    );
    expect(css).toContain('padding: 20px 20px calc(20px + var(--bf-kb-inset, 0px));');
    expect(css).toContain('max-height: min(calc(100dvh - var(--bf-kb-inset, 0px) - env(safe-area-inset-top, 0px) - 24px), 660px);');

    const pendingRafs = new Map<number, FrameRequestCallback>();
    let nextRafId = 1;
    window.requestAnimationFrame = vi.fn((cb: FrameRequestCallback) => {
      const id = nextRafId++;
      pendingRafs.set(id, cb);
      return id;
    });
    window.cancelAnimationFrame = vi.fn((id: number) => {
      pendingRafs.delete(id);
    });
    const flushRafs = () => {
      const entries = [...pendingRafs.entries()];
      pendingRafs.clear();
      for (const [, cb] of entries) cb(16);
    };

    const view = render(ControlOnlyPairModal, { open: true, onPaired: vi.fn() });
    const accountInput = screen.getByTestId('control-only-account-input') as HTMLInputElement;
    const scrollSpy = vi.fn();
    accountInput.scrollIntoView = scrollSpy;

    accountInput.focus();
    accountInput.dispatchEvent(new FocusEvent('focusin', { bubbles: true }));
    expect(pendingRafs.size).toBe(1);
    flushRafs();
    expect(scrollSpy).toHaveBeenCalledWith({ block: 'center', behavior: 'instant' });

    view.unmount();
  });

  it('T4-ISS-12 (V-T4-FE-10): prefsStore forwards raw 3-state system/light/dark to setWindowTheme, tracks live matchMedia, and never mis-tags mobile hosts as desktop electron', () => {
    const media = createMockMatchMedia(false);
    window.matchMedia = vi.fn(() => media.mql);

    // 1) Desktop Electron host
    const desktopSetTheme = vi.fn(async () => undefined);
    window.bfHost = {
      windowChromeStyle: 'mac',
      setWindowTheme: desktopSetTheme,
    };
    prefsStore.set('theme', 'system');
    expect(document.documentElement.dataset.desktop).toBe('electron');
    expect(document.documentElement.dataset.theme).toBe('light');
    expect(desktopSetTheme).toHaveBeenLastCalledWith('system');

    // Live OS switch -> dark
    media.emit(true);
    expect(document.documentElement.dataset.theme).toBe('dark');
    expect(desktopSetTheme).toHaveBeenLastCalledWith('system');

    // Explicit light stops auto tracking
    prefsStore.set('theme', 'light');
    expect(document.documentElement.dataset.theme).toBe('light');
    expect(desktopSetTheme).toHaveBeenLastCalledWith('light');
    expect(media.listenerCount()).toBe(0);
    media.emit(false);
    expect(document.documentElement.dataset.theme).toBe('light');

    // 2) Mobile HarmonyOS host: must NOT set data-desktop='electron', MUST forward raw 'system'
    const mobileSetTheme = vi.fn(async () => undefined);
    window.bfHost = {
      hostPlatform: 'harmonyos',
      isControlOnly: true,
      setWindowTheme: mobileSetTheme,
    };
    prefsStore.set('theme', 'system');
    expect(document.documentElement.dataset.hostPlatform).toBe('harmonyos');
    expect(document.documentElement.dataset.desktop).toBeUndefined();
    expect(document.documentElement.dataset.desktopMaterial).toBeUndefined();
    expect(document.documentElement.dataset.theme).toBe('light');
    expect(mobileSetTheme).toHaveBeenLastCalledWith('system');

    // Live mobile OS dark switch updates data-theme immediately
    media.emit(true);
    expect(document.documentElement.dataset.theme).toBe('dark');
    expect(mobileSetTheme).toHaveBeenLastCalledWith('system');
  });

  it('T4-ISS-14: hostBridge.asr* degrades gracefully when unsupported and forwards probe/start/stop/cancel/onAsrEvent cleanly', async () => {
    // Unsupported fallback (Win/Linux/plain web)
    const fallbackProbe = await hostBridge.asrProbe!();
    expect(fallbackProbe).toMatchObject({
      supported: false,
      engine: 'none',
      supportsStreamingPartial: false,
      supportsOffline: false,
      reason: 'UNSUPPORTED_ON_HOST',
    });
    expect(await hostBridge.asrStart!({ locale: 'zh-CN' })).toMatchObject({
      ok: false,
      code: 'UNAVAILABLE',
    });
    expect(await hostBridge.asrStop!('s1')).toMatchObject({ ok: false });
    expect(await hostBridge.asrCancel!('s1')).toMatchObject({ ok: false });
    const noopUnsub = hostBridge.onAsrEvent!(() => undefined);
    expect(typeof noopUnsub).toBe('function');
    noopUnsub();

    // Supported native host (e.g. macOS SpeechAnalyzer / HarmonyOS Core Speech Kit)
    let emittedCb: ((ev: NativeAsrEventPayload) => void) | null = null;
    const unsubSpy = vi.fn(() => { emittedCb = null; });
    const startSpy = vi.fn(async () => ({
      ok: true,
      sessionId: 'asr-sess-1',
      engine: 'apple_speech_analyzer' as const,
    }));
    const stopSpy = vi.fn(async () => ({ ok: true }));
    const cancelSpy = vi.fn(async () => ({ ok: true }));
    window.bfHost = {
      hostPlatform: 'desktop',
      windowChromeStyle: 'mac',
      asrProbe: async () => ({
        supported: true,
        engine: 'apple_speech_analyzer',
        platform: 'macos',
        supportsStreamingPartial: true,
        supportsOffline: true,
      }),
      asrStart: startSpy,
      asrStop: stopSpy,
      asrCancel: cancelSpy,
      onAsrEvent: (cb) => {
        emittedCb = cb;
        return unsubSpy;
      },
    };

    const probe = await hostBridge.asrProbe!();
    expect(probe).toEqual({
      supported: true,
      engine: 'apple_speech_analyzer',
      platform: 'macos',
      supportsStreamingPartial: true,
      supportsOffline: true,
    });
    const started = await hostBridge.asrStart!({ locale: 'zh-CN', preferOffline: true });
    expect(started).toEqual({ ok: true, sessionId: 'asr-sess-1', engine: 'apple_speech_analyzer' });
    expect(startSpy).toHaveBeenCalledWith({ locale: 'zh-CN', preferOffline: true });

    const received: NativeAsrEventPayload[] = [];
    const unsub = hostBridge.onAsrEvent!((ev) => received.push(ev));
    emittedCb!({ sessionId: 'asr-sess-1', kind: 'partial', seq: 1, utteranceId: 'u1', text: '测试' });
    emittedCb!({ sessionId: 'asr-sess-1', kind: 'final', seq: 2, utteranceId: 'u1', text: '测试语音' });
    expect(received).toHaveLength(2);
    expect(received[1]?.text).toBe('测试语音');

    expect(await hostBridge.asrStop!('asr-sess-1')).toEqual({ ok: true });
    expect(stopSpy).toHaveBeenCalledWith('asr-sess-1');
    expect(await hostBridge.asrCancel!('asr-sess-1')).toEqual({ ok: true });
    expect(cancelSpy).toHaveBeenCalledWith('asr-sess-1');
    unsub();
    expect(unsubSpy).toHaveBeenCalledTimes(1);
  });
});

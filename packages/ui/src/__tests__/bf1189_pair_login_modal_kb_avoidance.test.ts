// @vitest-environment jsdom
import { readFileSync } from 'node:fs';
import path from 'node:path';
import { cleanup, render, screen } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { accountStore } from '../bindings/account.svelte';
import AccountLoginModal from '../components/modals/AccountLoginModal.svelte';
import ControlOnlyPairModal from '../components/modals/ControlOnlyPairModal.svelte';

function installScrollableGeometry(opts: {
  container: HTMLElement;
  input: HTMLElement;
  initialClientH: number;
  scrollH: number;
  inputOffsetTop: number;
  inputH?: number;
}) {
  let clientH = opts.initialClientH;
  let scrollTopVal = 0;
  const inputH = opts.inputH ?? 44;

  Object.defineProperty(opts.container, 'clientHeight', { configurable: true, get: () => clientH });
  Object.defineProperty(opts.container, 'scrollHeight', { configurable: true, get: () => opts.scrollH });
  Object.defineProperty(opts.container, 'scrollTop', {
    configurable: true,
    get: () => scrollTopVal,
    set: (v: number) => {
      const maxTop = Math.max(0, opts.scrollH - clientH);
      scrollTopVal = Math.max(0, Math.min(Number(v) || 0, maxTop));
    },
  });

  opts.container.getBoundingClientRect = () =>
    ({ top: 0, bottom: clientH, left: 0, right: 393, width: 393, height: clientH, x: 0, y: 0, toJSON: () => ({}) }) as DOMRect;
  opts.input.getBoundingClientRect = () => {
    const top = opts.inputOffsetTop - scrollTopVal;
    return { top, bottom: top + inputH, left: 18, right: 375, width: 357, height: inputH, x: 18, y: top, toJSON: () => ({}) } as DOMRect;
  };

  return {
    setClientH: (h: number) => { clientH = h; },
    getScrollTop: () => scrollTopVal,
    getInputViewportRect: () => opts.input.getBoundingClientRect(),
  };
}

describe('P0 BF-1189: ControlOnlyPairModal & AccountLoginModal iOS/Mobile Keyboard & Chinese IME Avoidance', () => {
  const origRaf = window.requestAnimationFrame;
  const origCancelRaf = window.cancelAnimationFrame;
  const origVV = window.visualViewport;

  beforeEach(() => {
    cleanup();
    vi.useFakeTimers();
    accountStore.enrolled = false;
    accountStore.accounts = [];
    accountStore.mobileVaultAccounts = [];
  });

  afterEach(() => {
    cleanup();
    vi.useRealTimers();
    window.requestAnimationFrame = origRaf;
    window.cancelAnimationFrame = origCancelRaf;
    Object.defineProperty(window, 'visualViewport', { configurable: true, value: origVV });
    vi.restoreAllMocks();
  });

  it('enforces keyboard-open, portrait, and short phone landscape CSS shrinkage + >=48px bottom breathing room for BOTH Pair & Login modals', () => {
    const pairCss = readFileSync(path.resolve(process.cwd(), 'src/components/modals/control_only_pair_modal.css'), 'utf8');
    expect(pairCss).toContain("html[data-kb-open='true'] .bf-pair-overlay");
    expect(pairCss).toContain('align-items: flex-start;');
    expect(pairCss).toContain('padding-bottom: 64px;');
    expect(pairCss).toContain('@media (max-height: 500px)');
    expect(pairCss).toContain('height: calc(100dvh - var(--bf-kb-inset, 0px));');

    const loginCss = readFileSync(path.resolve(process.cwd(), 'src/components/modals/account_login_modal.css'), 'utf8');
    expect(loginCss).toContain('.bf-alm-shell');
    expect(loginCss).toContain('overflow-y: auto;');
    expect(loginCss).toContain("html[data-kb-open='true'] .bf-alm-shell");
    expect(loginCss).toContain('max-height: calc(100dvh - var(--bf-kb-inset, 0px));');
    expect(loginCss).toContain("html[data-kb-open='true'] .bf-alm-body");
    expect(loginCss).toContain('@media (max-height: 500px)');
    expect(loginCss).toContain('.bf-alm-input { font-size: 16px; }');
  });

  it('scrolls ControlOnlyPairModal card container cleanly above keyboard in portrait & 175px phone landscape, and re-adjusts on Chinese IME 2nd-stage height expansion', () => {
    const vvListeners = new Set<() => void>();
    Object.defineProperty(window, 'visualViewport', {
      configurable: true,
      value: {
        addEventListener: (_t: string, cb: () => void) => vvListeners.add(cb),
        removeEventListener: (_t: string, cb: () => void) => vvListeners.delete(cb),
      },
    });
    window.requestAnimationFrame = vi.fn((cb: FrameRequestCallback) => {
      cb(16);
      return 1;
    });
    window.cancelAnimationFrame = vi.fn();

    const view = render(ControlOnlyPairModal, { open: true, onPaired: vi.fn() });
    const card = view.container.querySelector('.bf-pair-card') as HTMLDivElement;
    const passphraseInput = screen.getByTestId('control-only-passphrase-input') as HTMLInputElement;

    // 1) iPhone portrait: card height 502px above keyboard, scrollHeight 860px, passphrase near bottom at y=620px
    const geom = installScrollableGeometry({
      container: card,
      input: passphraseInput,
      initialClientH: 502,
      scrollH: 860,
      inputOffsetTop: 620,
    });

    passphraseInput.focus();
    passphraseInput.dispatchEvent(new FocusEvent('focusin', { bubbles: true }));
    const rectPortrait = geom.getInputViewportRect();
    expect(rectPortrait.top).toBeGreaterThanOrEqual(16);
    // Input bottom + submit button room (72px) must fit cleanly inside 502px viewport
    expect(rectPortrait.bottom + 72).toBeLessThanOrEqual(502);

    // 2) Chinese IME candidate bar expands (+56px) -> card shrinks 502 -> 446px -> bf-keyboard-inset & 120ms/280ms settle advance scrollTop
    const topBeforeIme = geom.getScrollTop();
    geom.setClientH(446);
    window.dispatchEvent(new CustomEvent('bf-keyboard-inset', { detail: { insetPx: 406 } }));
    vi.advanceTimersByTime(120);
    expect(geom.getScrollTop()).toBeGreaterThan(topBeforeIme);
    const rectAfterIme = geom.getInputViewportRect();
    expect(rectAfterIme.bottom + 72).toBeLessThanOrEqual(446);

    // 3) Phone landscape (175px above keyboard) via bf-orientation-settled & visualViewport resize
    geom.setClientH(175);
    window.dispatchEvent(new CustomEvent('bf-orientation-settled', { detail: { orientation: 'landscape' } }));
    for (const cb of vvListeners) cb();
    vi.advanceTimersByTime(280);
    const rectLandscape = geom.getInputViewportRect();
    expect(rectLandscape.top).toBeGreaterThanOrEqual(0);
    expect(rectLandscape.bottom).toBeLessThanOrEqual(175);

    view.unmount();
    expect(vvListeners.size).toBe(0);
  });

  it('scrolls AccountLoginModal .bf-alm-body container on focusin, bf-keyboard-inset & bf-orientation-settled', () => {
    window.requestAnimationFrame = vi.fn((cb: FrameRequestCallback) => {
      cb(16);
      return 1;
    });
    window.cancelAnimationFrame = vi.fn();

    const view = render(AccountLoginModal, { open: true, onClose: vi.fn() });
    const body = view.container.querySelector('.bf-alm-body') as HTMLDivElement;
    const passInput = screen.getByTestId('account-modal-passphrase-input') as HTMLInputElement;
    const geom = installScrollableGeometry({
      container: body,
      input: passInput,
      initialClientH: 360,
      scrollH: 640,
      inputOffsetTop: 420,
    });

    passInput.focus();
    passInput.dispatchEvent(new FocusEvent('focusin', { bubbles: true }));
    expect(geom.getScrollTop()).toBeGreaterThan(0);
    expect(geom.getInputViewportRect().bottom + 72).toBeLessThanOrEqual(360);

    // Chinese IME shrinks viewport 360 -> 300px
    const prevTop = geom.getScrollTop();
    geom.setClientH(300);
    window.dispatchEvent(new CustomEvent('bf-keyboard-inset', { detail: { insetPx: 380 } }));
    vi.advanceTimersByTime(280);
    expect(geom.getScrollTop()).toBeGreaterThan(prevTop);
    expect(geom.getInputViewportRect().bottom + 72).toBeLessThanOrEqual(300);

    view.unmount();
  });

  it('QA R2 P1 (BF1189_SHORT_LANDSCAPE_TOP_CLIP): ultra-short landscape (clientH=76px < fieldH+72) never clips focused input above top edge', () => {
    window.requestAnimationFrame = vi.fn((cb: FrameRequestCallback) => {
      cb(16);
      return 1;
    });
    window.cancelAnimationFrame = vi.fn();

    const view = render(AccountLoginModal, { open: true, onClose: vi.fn() });
    const body = view.container.querySelector('.bf-alm-body') as HTMLDivElement;
    const passInput = screen.getByTestId('account-modal-passphrase-input') as HTMLInputElement;
    const geom = installScrollableGeometry({
      container: body,
      input: passInput,
      initialClientH: 76,
      scrollH: 520,
      inputOffsetTop: 260,
      inputH: 44,
    });

    passInput.focus();
    passInput.dispatchEvent(new FocusEvent('focusin', { bubbles: true }));
    vi.advanceTimersByTime(280);
    const rect = geom.getInputViewportRect();
    expect(rect.top).toBeGreaterThanOrEqual(0);
    expect(rect.bottom).toBeLessThanOrEqual(76);

    view.unmount();
  });

  it('negative/boundary: ignores non-editable focus & outside inputs, and cancels all rAF + 120ms/280ms settle timers cleanly on unmount', () => {
    const pendingRafs = new Map<number, FrameRequestCallback>();
    let rafSeq = 1;
    window.requestAnimationFrame = vi.fn((cb: FrameRequestCallback) => {
      const id = rafSeq++;
      pendingRafs.set(id, cb);
      return id;
    });
    window.cancelAnimationFrame = vi.fn((id: number) => {
      pendingRafs.delete(id);
    });

    const view = render(ControlOnlyPairModal, { open: true, onPaired: vi.fn() });
    const card = view.container.querySelector('.bf-pair-card') as HTMLDivElement;
    const loginBtn = screen.getByTestId('control-only-login-btn') as HTMLButtonElement;
    const accountInput = screen.getByTestId('control-only-account-input') as HTMLInputElement;
    const outsideInput = document.createElement('input');
    document.body.appendChild(outsideInput);

    try {
      // 1) Non-editable button focus must NOT schedule rAF or settle timers
      loginBtn.focus();
      loginBtn.dispatchEvent(new FocusEvent('focusin', { bubbles: true }));
      expect(pendingRafs.size).toBe(0);

      // 2) Outside input focus must NOT trigger modal scroll on bf-keyboard-inset
      outsideInput.focus();
      window.dispatchEvent(new CustomEvent('bf-keyboard-inset', { detail: { insetPx: 340 } }));
      expect(pendingRafs.size).toBe(0);

      // 3) Focusing inside modal schedules rAF + 120ms/280ms timers; unmounting cancels ALL of them with 0 post-unmount writes
      const scrollSpy = vi.fn();
      accountInput.scrollIntoView = scrollSpy;
      const topSpy = vi.spyOn(card, 'scrollTop', 'set');
      accountInput.focus();
      accountInput.dispatchEvent(new FocusEvent('focusin', { bubbles: true }));
      expect(pendingRafs.size).toBe(1);

      view.unmount();
      expect(pendingRafs.size).toBe(0);
      vi.advanceTimersByTime(500);
      window.dispatchEvent(new CustomEvent('bf-keyboard-inset', { detail: { insetPx: 360 } }));
      window.dispatchEvent(new CustomEvent('bf-orientation-settled', { detail: { orientation: 'landscape' } }));
      expect(scrollSpy).not.toHaveBeenCalled();
      expect(topSpy).not.toHaveBeenCalled();
    } finally {
      outsideInput.remove();
    }
  });
});

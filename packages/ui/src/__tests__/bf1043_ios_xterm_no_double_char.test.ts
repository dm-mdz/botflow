import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { mountTerminalView } from '../components/workbench/workbench/term_xterm';
import { mockHostBridge, resetTestHarness } from './test_harness';

function createFakeXtermHarness(opts?: { xtermAsyncEmitInput?: boolean }) {
  const dataListeners = new Set<(d: string) => void>();
  let taEl: HTMLTextAreaElement | null = null;
  const emitFromXterm = (d: string): void => {
    for (const cb of dataListeners) cb(d);
  };
  const fakeTerm = {
    cols: 80,
    rows: 24,
    options: { theme: {} },
    loadAddon: vi.fn(),
    attachCustomKeyEventHandler: vi.fn(),
    open: vi.fn((el: HTMLElement) => {
      const ta = document.createElement('textarea');
      ta.className = 'xterm-helper-textarea';
      if (opts?.xtermAsyncEmitInput) {
        // Simulates real @xterm/xterm CompositionHelper/InputHandler: handles `input` in setTimeout(..., 0)
        ta.addEventListener('input', (ev) => {
          const ie = ev as InputEvent;
          if (ie.inputType === 'insertText' && typeof ie.data === 'string' && ie.data) {
            const ch = ie.data;
            setTimeout(() => {
              emitFromXterm(ch);
              ta.value = '';
            }, 0);
          }
        });
      }
      el.appendChild(ta);
      taEl = ta;
    }),
    focus: vi.fn(),
    write: vi.fn(),
    clear: vi.fn(),
    reset: vi.fn(),
    onData: vi.fn((cb: (d: string) => void) => {
      dataListeners.add(cb);
      return { dispose: () => dataListeners.delete(cb) };
    }),
    dispose: vi.fn(),
  };

  const host = document.createElement('div');
  document.body.appendChild(host);
  const mounted = mountTerminalView(host, {
    forceRealXterm: true,
    createTerminal: () => fakeTerm as never,
    createFitAddon: () => ({ fit: vi.fn(), activate: vi.fn(), dispose: vi.fn() }) as never,
  });
  const received: string[] = [];
  mounted.xterm.onData((d) => received.push(d));
  return {
    host,
    ta: taEl!,
    mounted,
    received,
    emitFromXterm,
    cleanup() {
      mounted.dispose();
      host.remove();
    },
  };
}

function dispatchInput(ta: HTMLTextAreaElement, inputType: string, data?: string): void {
  if (typeof data === 'string') ta.value = data;
  const ev = new Event('input');
  Object.defineProperty(ev, 'inputType', { value: inputType });
  if (data !== undefined) Object.defineProperty(ev, 'data', { value: data });
  ta.dispatchEvent(ev);
}

describe('BF-1043 (P1): iOS WKWebView xterm.js zero double-char soft-keyboard input', () => {
  beforeEach(() => {
    resetTestHarness();
    vi.useFakeTimers();
    mockHostBridge({ isControlOnly: true, hostPlatform: 'ios' });
  });

  afterEach(() => {
    vi.useRealTimers();
    vi.restoreAllMocks();
  });

  it('1) emits single char "B" ONCE (never "BB") when xterm.js handles insertText asynchronously in setTimeout(0)', () => {
    const h = createFakeXtermHarness({ xtermAsyncEmitInput: true });
    dispatchInput(h.ta, 'insertText', 'B');
    // Microtasks alone must NOT prematurely emit before xterm.js setTimeout(0)
    expect(h.received).toEqual([]);
    // xterm.js setTimeout(0) fires
    vi.advanceTimersByTime(1);
    expect(h.received).toEqual(['B']);
    // 32ms macrotask recovery fires and sees dataSeq !== seqBefore -> 100% NO-OP
    vi.advanceTimersByTime(50);
    expect(h.received).toEqual(['B']);
    expect(h.received.join('')).toBe('B');
    h.cleanup();
  });

  it('2) typing full string "BF_APPLE_B6_OK" char-by-char produces exact "BF_APPLE_B6_OK" with 0 duplicated chars', () => {
    const h = createFakeXtermHarness({ xtermAsyncEmitInput: true });
    const expected = 'BF_APPLE_B6_OK';
    for (const ch of expected) {
      dispatchInput(h.ta, 'insertText', ch);
      vi.advanceTimersByTime(10);
    }
    vi.advanceTimersByTime(60);
    expect(h.received.join('')).toBe(expected);
    h.cleanup();
  });

  it('3) genuinely dropped insertLineBreak (xterm emits nothing) still recovers "\\r" ONCE after 32ms', () => {
    const h = createFakeXtermHarness({ xtermAsyncEmitInput: false });
    dispatchInput(h.ta, 'insertLineBreak');
    vi.advanceTimersByTime(20);
    expect(h.received).toEqual([]);
    vi.advanceTimersByTime(20);
    expect(h.received).toEqual(['\r']);
    vi.advanceTimersByTime(100);
    expect(h.received).toEqual(['\r']);
    h.cleanup();
  });

  it('4) compositionend("中文") + immediate input(insertFromComposition) emits "中文" ONCE (both when xterm drops it and when xterm handles it)', () => {
    // 4a: xterm drops composition -> recovery emits ONCE (insertFromComposition deduped)
    const h1 = createFakeXtermHarness({ xtermAsyncEmitInput: false });
    h1.ta.dispatchEvent(new CompositionEvent('compositionstart'));
    h1.ta.value = '中文';
    h1.ta.dispatchEvent(new CompositionEvent('compositionend', { data: '中文' }));
    dispatchInput(h1.ta, 'insertFromComposition', '中文');
    vi.advanceTimersByTime(60);
    expect(h1.received).toEqual(['中文']);
    h1.cleanup();

    // 4b: xterm handles composition in setTimeout(0) -> recovery is NO-OP -> total emitted ONCE
    const h2 = createFakeXtermHarness({ xtermAsyncEmitInput: false });
    h2.ta.dispatchEvent(new CompositionEvent('compositionstart'));
    h2.ta.value = '中文';
    h2.ta.dispatchEvent(new CompositionEvent('compositionend', { data: '中文' }));
    dispatchInput(h2.ta, 'insertFromComposition', '中文');
    setTimeout(() => h2.emitFromXterm('中文'), 0);
    vi.advanceTimersByTime(60);
    expect(h2.received).toEqual(['中文']);
    h2.cleanup();
  });

  it('5) desktop platform skips mobile recovery listeners and dispose() cancels pending recovery timers', () => {
    // 5a: dispose cancels pending recovery timer (0 post-dispose emission)
    const h1 = createFakeXtermHarness({ xtermAsyncEmitInput: false });
    dispatchInput(h1.ta, 'insertLineBreak');
    h1.cleanup();
    vi.advanceTimersByTime(100);
    expect(h1.received).toEqual([]);

    // 5b: desktop (non-mobile WebView) attaches zero recovery listeners
    mockHostBridge({ isControlOnly: false });
    const h2 = createFakeXtermHarness({ xtermAsyncEmitInput: false });
    dispatchInput(h2.ta, 'insertLineBreak');
    vi.advanceTimersByTime(100);
    expect(h2.received).toEqual([]);
    h2.cleanup();
  });
});

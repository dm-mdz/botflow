import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { mountTerminalView } from '../components/workbench/workbench/term_xterm';
import { mockHostBridge, resetTestHarness } from './test_harness';

function createMobileXtermHarness(opts?: {
  nativeEmitDelayMs?: number;
  dropPredicate?: (ch: string, idx: number) => boolean;
}) {
  const dataListeners = new Set<(d: string) => void>();
  let taEl: HTMLTextAreaElement | null = null;
  let seq = 0;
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
      if (opts?.nativeEmitDelayMs !== undefined) {
        const delay = opts.nativeEmitDelayMs;
        ta.addEventListener('input', (ev) => {
          const ie = ev as InputEvent;
          if (ie.inputType === 'insertText' && typeof ie.data === 'string' && ie.data) {
            const idx = seq++;
            const ch = ie.data;
            if (opts.dropPredicate?.(ch, idx)) return;
            setTimeout(() => {
              emitFromXterm(ch);
              ta.value = '';
            }, delay);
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
    ta: taEl!,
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

describe('P1 BF-1068 & BF-1073: Mobile xterm.js zero dropped rapid keystrokes & zero uppercase doubling', () => {
  beforeEach(() => {
    resetTestHarness();
    vi.useFakeTimers();
  });

  afterEach(() => {
    vi.useRealTimers();
    vi.restoreAllMocks();
  });

  it('BF-1068 (iOS rapid soft-keyboard burst <32ms): "echo BF_APPLE_B7_OK" emits exact 19/19 chars with 0 drops', () => {
    mockHostBridge({ isControlOnly: true, hostPlatform: 'ios' });
    const h = createMobileXtermHarness(); // xterm drops native events -> recovery FIFO must emit all 19 chars
    const target = 'echo BF_APPLE_B7_OK';
    for (const ch of target) {
      dispatchInput(h.ta, 'insertText', ch);
      vi.advanceTimersByTime(8); // faster than 32ms!
    }
    vi.advanceTimersByTime(100);
    expect(h.received.join('')).toBe(target);
    expect(h.received.join('').length).toBe(19);
    h.cleanup();
  });

  it('BF-1068 (iOS mixed native + dropped burst): alternating native-handled & dropped chars emit exact 19/19 chars', () => {
    mockHostBridge({ isControlOnly: true, hostPlatform: 'ios' });
    const h = createMobileXtermHarness({
      nativeEmitDelayMs: 0,
      dropPredicate: (_ch, idx) => idx % 2 === 1,
    });
    const target = 'echo BF_APPLE_B7_OK';
    for (const ch of target) {
      dispatchInput(h.ta, 'insertText', ch);
      vi.advanceTimersByTime(5);
    }
    vi.advanceTimersByTime(100);
    expect(h.received.join('')).toBe(target);
    h.cleanup();
  });

  it('BF-1073 (HarmonyOS ArkWeb uppercase compositionend + insertText + late native onData): "BF_B7_OHOS_OK" emits 0 doubled chars', () => {
    mockHostBridge({ isControlOnly: true, hostPlatform: 'harmonyos' });
    const h = createMobileXtermHarness();
    const target = 'BF_B7_OHOS_OK';
    for (const ch of target) {
      h.ta.dispatchEvent(new CompositionEvent('compositionstart'));
      h.ta.value = ch;
      h.ta.dispatchEvent(new CompositionEvent('compositionend', { data: ch }));
      // ArkWeb also fires insertText right after compositionend for shifted uppercase keys
      dispatchInput(h.ta, 'insertText', ch);
      // And sometimes fires a delayed native xterm.onData after 32ms recovery already emitted
      setTimeout(() => h.emitFromXterm(ch), 45);
      vi.advanceTimersByTime(12);
    }
    vi.advanceTimersByTime(120);
    expect(h.received.join('')).toBe(target);
    h.cleanup();
  });

  it('BF-1073 (Android vivo trailing uppercase & repeated letters): "OK", "XYZ", "APPLE" emit exact strings with 0 doubling', () => {
    mockHostBridge({ isControlOnly: true, hostPlatform: 'android' });
    for (const word of ['OK', 'XYZ', 'APPLE']) {
      // Simulate native xterm emitting late (at 40ms, racing 32ms recovery!)
      const h = createMobileXtermHarness({ nativeEmitDelayMs: 40 });
      for (const ch of word) {
        dispatchInput(h.ta, 'insertText', ch);
        vi.advanceTimersByTime(10);
      }
      vi.advanceTimersByTime(120);
      expect(h.received.join(''), `word=${word}`).toBe(word);
      h.cleanup();
    }
  });

  it('preserves CJK IME commit once with 0 drop and 0 double across HarmonyOS/Android/iOS', () => {
    mockHostBridge({ isControlOnly: true, hostPlatform: 'harmonyos' });
    const h = createMobileXtermHarness();
    h.ta.dispatchEvent(new CompositionEvent('compositionstart'));
    h.ta.value = '终端输入测试';
    h.ta.dispatchEvent(new CompositionEvent('compositionend', { data: '终端输入测试' }));
    dispatchInput(h.ta, 'insertFromComposition', '终端输入测试');
    vi.advanceTimersByTime(80);
    expect(h.received.join('')).toBe('终端输入测试');
    h.cleanup();
  });
});

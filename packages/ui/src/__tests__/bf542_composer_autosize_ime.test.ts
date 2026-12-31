import { describe, expect, it, vi } from 'vitest';
import {
  createComposerAutosize,
  syncComposerTextareaHeight,
} from '../components/chat/composer_autosize';

function makeMockTextarea(init: {
  value?: string;
  scrollHeight?: number;
  clientHeight?: number;
  clientWidth?: number;
  scrollTop?: number;
}): HTMLTextAreaElement {
  const el = document.createElement('textarea');
  el.value = init.value ?? '';
  document.body.appendChild(el);
  let sh = init.scrollHeight ?? 48;
  let ch = init.clientHeight ?? 48;
  let cw = init.clientWidth ?? 400;
  let st = init.scrollTop ?? 0;
  Object.defineProperty(el, 'scrollHeight', { get: () => sh, configurable: true });
  Object.defineProperty(el, 'clientHeight', { get: () => ch, configurable: true });
  Object.defineProperty(el, 'clientWidth', { get: () => cw, configurable: true });
  Object.defineProperty(el, 'scrollTop', {
    get: () => st,
    set: (v: number) => {
      st = v;
    },
    configurable: true,
  });
  (el as unknown as { __setMetrics: (m: Partial<{ sh: number; ch: number; cw: number; st: number }>) => void }).__setMetrics = (m) => {
    if (m.sh !== undefined) sh = m.sh;
    if (m.ch !== undefined) ch = m.ch;
    if (m.cw !== undefined) cw = m.cw;
    if (m.st !== undefined) st = m.st;
  };
  return el;
}

describe('BF-542: Composer autosize, caret follow, IME constraints & scroll-up protection', () => {
  it('TC-W3-542-L1-01: clamps height 48..176px, caps at 28vh on short window, protects minCap 96px & preserves scrollTop', () => {
    const el = makeMockTextarea({ scrollHeight: 32, scrollTop: 14 });
    Object.defineProperty(window, 'innerHeight', { value: 900, configurable: true });
    expect(syncComposerTextareaHeight(el)).toEqual({ height: 48, overflowing: false });
    expect(el.style.height).toBe('48px');
    expect(el.style.overflowY).toBe('hidden');
    expect(el.scrollTop).toBe(14);

    const setM = (el as unknown as { __setMetrics: (m: { sh?: number; ch?: number }) => void }).__setMetrics;
    setM({ sh: 96 });
    expect(syncComposerTextareaHeight(el)).toEqual({ height: 96, overflowing: false });
    expect(el.style.overflowY).toBe('hidden');

    setM({ sh: 280 });
    expect(syncComposerTextareaHeight(el)).toEqual({ height: 176, overflowing: true });
    expect(el.style.height).toBe('176px');
    expect(el.style.overflowY).toBe('auto');

    Object.defineProperty(window, 'innerHeight', { value: 400, configurable: true });
    expect(syncComposerTextareaHeight(el)).toEqual({ height: 112, overflowing: true });

    Object.defineProperty(window, 'innerHeight', { value: 260, configurable: true });
    expect(syncComposerTextareaHeight(el)).toEqual({ height: 96, overflowing: true });

    el.remove();
  });

  it('TC-W3-542-L1-02 & L1-03: tail append avoids mirror; mid-text uses mirror & destroy cleans up DOM mirror', () => {
    const el = makeMockTextarea({
      value: 'line1\nline2\nline3\nline4\nline5',
      scrollHeight: 400,
      clientHeight: 176,
      scrollTop: 0,
    });
    const ctrl = createComposerAutosize(el);

    // Tail append -> scrolls straight to bottom without creating mirror
    ctrl.ensureCaretVisible({ source: 'typing', caretPos: el.value.length });
    expect(el.scrollTop).toBe(400);
    expect(document.querySelectorAll('[data-composer-mirror="true"]').length).toBe(0);

    // Mid-text insertion -> creates single offscreen mirror and cleans up on destroy
    el.scrollTop = 200;
    ctrl.ensureCaretVisible({ source: 'typing', caretPos: 6 });
    const mirrors = document.querySelectorAll('[data-composer-mirror="true"]');
    expect(mirrors.length).toBe(1);
    expect((mirrors[0] as HTMLElement).style.whiteSpace).toBe('pre-wrap');

    ctrl.destroy();
    expect(document.querySelectorAll('[data-composer-mirror="true"]').length).toBe(0);
    el.remove();
  });

  it('TC-W3-542-L1-04: IME compositionstart freezes scroll/selection & queues voice chunks until compositionend FIFO', async () => {
    const el = makeMockTextarea({ value: '前缀', scrollHeight: 300, clientHeight: 176, scrollTop: 50 });
    const applied: string[] = [];
    const ctrl = createComposerAutosize(el);
    const setSelSpy = vi.spyOn(el, 'setSelectionRange');

    el.dispatchEvent(new Event('compositionstart'));
    expect(ctrl.isComposing).toBe(true);

    ctrl.enqueueOrApplyVoice('第一段', (chunk) => applied.push(chunk));
    ctrl.enqueueOrApplyVoice('第二段', (chunk) => applied.push(chunk));
    ctrl.ensureCaretVisible({ source: 'voice', caretPos: el.value.length });

    expect(applied).toEqual([]);
    expect(el.scrollTop).toBe(50);
    expect(setSelSpy).not.toHaveBeenCalled();

    el.dispatchEvent(new Event('compositionend'));
    expect(ctrl.isComposing).toBe(false);
    await Promise.resolve();
    expect(applied).toEqual(['第一段', '第二段']);

    ctrl.destroy();
    el.remove();
  });

  it('TC-W3-542-L1-05: respects user scroll-up during voice append and resets when scrolled back to bottom', () => {
    const el = makeMockTextarea({
      value: 'a'.repeat(500),
      scrollHeight: 400,
      clientHeight: 176,
      scrollTop: 80,
    });
    const ctrl = createComposerAutosize(el);

    // User scrolls up (dist = 400 - 176 - 80 = 144 > 16)
    el.dispatchEvent(new Event('scroll'));
    expect(ctrl.userScrolledUp).toBe(true);

    // Voice tail append must NOT steal scrollTop
    ctrl.ensureCaretVisible({ source: 'voice', caretPos: el.value.length });
    expect(el.scrollTop).toBe(80);

    // Typing still follows caret to bottom
    ctrl.ensureCaretVisible({ source: 'typing', caretPos: el.value.length });
    expect(el.scrollTop).toBe(400);

    // User scrolls back near bottom (dist = 400 - 176 - 220 = 4 <= 8) -> unlocks
    el.scrollTop = 220;
    el.dispatchEvent(new Event('scroll'));
    expect(ctrl.userScrolledUp).toBe(false);

    ctrl.ensureCaretVisible({ source: 'voice', caretPos: el.value.length });
    expect(el.scrollTop).toBe(400);

    ctrl.destroy();
    el.remove();
  });
});

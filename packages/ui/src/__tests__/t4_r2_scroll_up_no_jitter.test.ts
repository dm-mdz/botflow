import { afterEach, describe, expect, it, vi } from 'vitest';
import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import VirtualMessageList from '../components/chat/VirtualMessageList.svelte';
import {
  DOWNWARD_INTENT_MIN_DELTA_PX,
  PROGRAMMATIC_SCROLL_TOLERANCE_PX,
  UNPIN_GRACE_MS,
  isFarFromBottom,
  resolveUserScrollTransition,
} from '../components/chat/virtual_list_helper';
import type { ChatTimelineMsg } from '../components/chat/chat_timeline_merge';
import { readingAnchorStore } from '../components/chat/reading_anchor_dom';

function makeItems(count: number, convId = 908): ChatTimelineMsg[] {
  return Array.from({ length: count }, (_, idx) => ({
    id: idx + 1,
    key: `msg:${idx}`,
    convId,
    convSeq: idx + 1,
    senderRole: idx % 2 === 0 ? 'user' : 'assistant',
    senderName: idx % 2 === 0 ? '我' : '总监',
    content: `Gentle scroll stability message #${idx}`,
    status: 'SENT',
    queueState: 'SENT',
    msgStatus: 'done',
    streaming: false,
    createdAtMs: 1_760_000_000_000 + idx * 1000,
  }));
}

function installUniformRowGeometry(container: HTMLDivElement, rowHeightPx = 100, viewH = 600): () => void {
  Object.defineProperty(container, 'clientHeight', { configurable: true, value: viewH });
  const getSpacerH = (id: string): number => {
    const el = container.querySelector<HTMLElement>(`[data-testid="${id}"]`);
    return el ? (Number.parseFloat(el.style.height || '0') || 0) : 0;
  };
  Object.defineProperty(container, 'scrollHeight', {
    configurable: true,
    get: () =>
      getSpacerH('virtual-top-spacer') +
      container.querySelectorAll('[data-msg-key]').length * rowHeightPx +
      getSpacerH('virtual-bottom-spacer'),
  });
  const origRect = HTMLElement.prototype.getBoundingClientRect;
  const getIdx = (el: HTMLElement): number => {
    if (!el.hasAttribute('data-msg-key') || !container.contains(el)) return -1;
    const rows = container.querySelectorAll<HTMLElement>('[data-msg-key]');
    for (let i = 0; i < rows.length; i += 1) if (rows[i] === el) return i;
    return -1;
  };
  vi.spyOn(HTMLElement.prototype, 'getBoundingClientRect').mockImplementation(function (this: HTMLElement): DOMRect {
    if (this === container) {
      return { top: 0, bottom: viewH, left: 0, right: 400, width: 400, height: viewH, x: 0, y: 0, toJSON: () => ({}) } as DOMRect;
    }
    const idx = getIdx(this);
    if (idx >= 0) {
      const top = getSpacerH('virtual-top-spacer') + idx * rowHeightPx - container.scrollTop;
      return { top, bottom: top + rowHeightPx, left: 0, right: 400, width: 400, height: rowHeightPx, x: 0, y: top, toJSON: () => ({}) } as DOMRect;
    }
    return origRect.call(this);
  });
  return () => {};
}

describe('BF-41879 Addendum (Item #6): Gentle Upward Scroll Detaches Cleanly with 0 Oscillation/Jitter', () => {
  afterEach(() => {
    cleanup();
    readingAnchorStore.clear(908);
    readingAnchorStore.clear(909);
    vi.restoreAllMocks();
  });

  it('resolveUserScrollTransition blocks WebKit rubber-band bounce re-pin inside grace window & small downward delta <= 6px', () => {
    const el = document.createElement('div');
    Object.defineProperty(el, 'clientHeight', { configurable: true, value: 600 });
    Object.defineProperty(el, 'scrollHeight', { configurable: true, value: 2600 }); // maxTop = 2000

    // 1) Gentle upward scroll by 8px from bottom (dist = 8 <= REPIN_DIST_PX 16)
    const t0 = 10_000;
    const step1 = resolveUserScrollTransition({
      container: el,
      currentTop: 1992,
      prevTop: 2000,
      pinned: true,
      upwardIntentActive: false,
      pendingAnchor: null,
      nowMs: t0,
    });
    expect(step1.pinned).toBe(false);
    expect(step1.upwardIntentActive).toBe(true);
    expect(step1.unpinnedAtMs).toBe(t0);

    // 2) Tiny iOS WebKit rubber-band bounce (+4px downward) within 250ms grace window MUST NOT re-pin
    const step2 = resolveUserScrollTransition({
      container: el,
      currentTop: 1996,
      prevTop: 1992,
      pinned: step1.pinned,
      upwardIntentActive: step1.upwardIntentActive,
      pendingAnchor: step1.pendingAnchor,
      unpinnedAtMs: step1.unpinnedAtMs,
      nowMs: t0 + 80,
    });
    expect(step2.pinned).toBe(false);
    expect(step2.upwardIntentActive).toBe(true);

    // 3) Even after grace window (t0 + 300ms), small downward delta <= 6px MUST NOT clear upwardIntentActive
    const step3 = resolveUserScrollTransition({
      container: el,
      currentTop: 1996 + DOWNWARD_INTENT_MIN_DELTA_PX,
      prevTop: 1996,
      pinned: step2.pinned,
      upwardIntentActive: step2.upwardIntentActive,
      pendingAnchor: step2.pendingAnchor,
      unpinnedAtMs: step2.unpinnedAtMs,
      nowMs: t0 + UNPIN_GRACE_MS + 50,
    });
    expect(step3.pinned).toBe(false);
    expect(step3.upwardIntentActive).toBe(true);

    // 4) Genuine intentional downward scroll (>6px AND outside grace window) reaching bottom cleanly re-pins
    const step4 = resolveUserScrollTransition({
      container: el,
      currentTop: 1995,
      prevTop: 1980,
      pinned: false,
      upwardIntentActive: true,
      pendingAnchor: null,
      unpinnedAtMs: t0,
      nowMs: t0 + UNPIN_GRACE_MS + 50,
    });
    expect(step4.pinned).toBe(true);
    expect(step4.upwardIntentActive).toBe(false);

    // 5) Preserve exact 179/180/181px isFarFromBottom threshold
    expect(isFarFromBottom(179, false)).toBe(false);
    expect(isFarFromBottom(180, false)).toBe(true);
    expect(isFarFromBottom(181, false)).toBe(true);
    expect(PROGRAMMATIC_SCROLL_TOLERANCE_PX).toBe(2);
  });

  it('gentle upward swipe (8px / 15px / 30px / 80px) from bottom in BOTH short (12-msg) & windowed (60-msg) VirtualMessageList never yanks scrollTop downward', async () => {
    for (const [label, count, convId] of [
      ['short', 12, 908],
      ['windowed', 60, 909],
    ] as const) {
      const items = makeItems(count, convId);
      const view = render(VirtualMessageList, {
        props: {
          items,
          convId,
          listKey: `gentle:${label}:${convId}`,
          viewportHeight: 600,
          containerTestId: `gentle-list-${label}`,
        },
      });
      await tick();

      const el = screen.getByTestId(`gentle-list-${label}`) as HTMLDivElement;
      installUniformRowGeometry(el, 100, 600);

      // Start pinned at exact bottom
      const maxTop = el.scrollHeight - el.clientHeight;
      el.scrollTop = maxTop;
      expect(el.getAttribute('data-pinned')).toBe('true');

      // Gentle upward touch/wheel unpin at bottom -> MUST NOT capture stale maxTop pendingAnchor that fights the swipe
      await fireEvent.wheel(el, { deltaY: -8 });
      await tick();
      expect(el.getAttribute('data-pinned')).toBe('false');

      for (const delta of [8, 15, 30, 80]) {
        const target = Math.max(0, maxTop - delta);
        el.scrollTop = target;
        await fireEvent.scroll(el);
        await tick();

        // scrollTop must NOT be yanked back down toward maxTop!
        expect(el.scrollTop, `${label} list delta=${delta}`).toBe(target);
        expect(el.getAttribute('data-pinned'), `${label} pinned delta=${delta}`).toBe('false');
      }

      // Simulate fractional WebKit bounce (+2px) immediately after gentle upward swipe -> still detached, zero yank
      const afterBounce = el.scrollTop + 2;
      el.scrollTop = afterBounce;
      await fireEvent.scroll(el);
      await tick();
      expect(el.getAttribute('data-pinned')).toBe('false');
      expect(el.scrollTop).toBe(afterBounce);

      view.unmount();
    }
  });
});

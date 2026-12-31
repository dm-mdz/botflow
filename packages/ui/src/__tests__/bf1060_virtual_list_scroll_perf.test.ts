import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import type { ChatTimelineMsg } from '../components/chat/chat_timeline_merge';
import VirtualMessageList from '../components/chat/VirtualMessageList.svelte';
import {
  computeCachedFirstVisibleIndex,
  DESKTOP_WINDOW_ACTIVATION_THRESHOLD,
  isFarFromBottom,
  SCROLL_BTN_THRESHOLD_PX,
  shouldPinOnKeyboardGrow,
} from '../components/chat/virtual_list_helper';
import { readingAnchorStore } from '../bindings/reading_anchor';

function makeItems(count: number, convId = 1060): ChatTimelineMsg[] {
  return Array.from({ length: count }, (_, idx) => ({
    key: `msg:${idx + 1}`,
    id: idx + 1,
    convId,
    convSeq: idx + 1,
    senderRole: idx % 2 === 0 ? 'user' : 'assistant',
    senderName: idx % 2 === 0 ? 'User' : 'Bot',
    content: `Message #${idx + 1}`,
    status: 'SENT',
    createdAtMs: 1_700_000_000_000 + idx * 1000,
    streaming: false,
  }));
}

describe('P1 BF-1060 Rank #1: VirtualMessageList 60fps rAF scroll, 0 scroll storage thrash, binary search & CLS fix', () => {
  beforeEach(() => {
    vi.useFakeTimers();
    readingAnchorStore.clear(1060);
    readingAnchorStore.clear(1061);
  });

  afterEach(() => {
    cleanup();
    vi.useRealTimers();
    vi.restoreAllMocks();
  });

  it('lowers DESKTOP_WINDOW_ACTIVATION_THRESHOLD to 48 while preserving BF-ARCH-23 179/180/181px & IME no-yank', () => {
    expect(DESKTOP_WINDOW_ACTIVATION_THRESHOLD).toBe(48);
    expect(SCROLL_BTN_THRESHOLD_PX).toBe(180);
    expect(isFarFromBottom(179, false)).toBe(false);
    expect(isFarFromBottom(180, false)).toBe(true);
    expect(isFarFromBottom(181, false)).toBe(true);
    expect(isFarFromBottom(240, true)).toBe(false);
    expect(shouldPinOnKeyboardGrow(true, false)).toBe(false);
    expect(shouldPinOnKeyboardGrow(true, true)).toBe(true);
  });

  it('computes first visible index in O(log N) via computeCachedFirstVisibleIndex without DOM queries', () => {
    const items = makeItems(100);
    const cache = new Map<string, number>();
    for (const it of items) cache.set(it.key, 100);
    expect(computeCachedFirstVisibleIndex(items, cache, 0)).toBe(0);
    expect(computeCachedFirstVisibleIndex(items, cache, 99)).toBe(0);
    expect(computeCachedFirstVisibleIndex(items, cache, 100)).toBe(1);
    expect(computeCachedFirstVisibleIndex(items, cache, 5050)).toBe(50);
    expect(computeCachedFirstVisibleIndex(items, cache, 99999)).toBe(99);
  });

  it('coalesces scroll updates in single rAF, emits 0 localStorage.setItem during hot scroll, toggles .is-scrolling, and binds per-row contain-intrinsic-block-size', async () => {
    const appHost = document.createElement('div');
    appHost.className = 'bf-app';
    appHost.setAttribute('data-shell-mode', 'three_pane');
    document.body.appendChild(appHost);

    const rafCallbacks: FrameRequestCallback[] = [];
    const origRaf = globalThis.requestAnimationFrame;
    const origCancelRaf = globalThis.cancelAnimationFrame;
    globalThis.requestAnimationFrame = vi.fn((cb: FrameRequestCallback) => {
      rafCallbacks.push(cb);
      return rafCallbacks.length;
    });
    globalThis.cancelAnimationFrame = vi.fn();

    try {
      const items = makeItems(60, 1060);
      const view = render(VirtualMessageList, {
        target: appHost,
        props: {
          items,
          convId: 1060,
          listKey: 'conv:1060',
          viewportHeight: 600,
          containerTestId: 'bf1060-vlist',
        },
      });
      await tick();

      const el = screen.getByTestId('bf1060-vlist') as HTMLDivElement;
      // 60 items > DESKTOP_WINDOW_ACTIVATION_THRESHOLD (48) => desktop virtualization active
      expect(el.getAttribute('data-windowed')).toBe('true');

      Object.defineProperty(el, 'clientHeight', { configurable: true, value: 600 });
      Object.defineProperty(el, 'scrollHeight', { configurable: true, value: 6000 });
      el.scrollTop = 5400;

      // Seed row offsetHeight so settle measurement populates heightCache -> contain-intrinsic-block-size
      for (const row of Array.from(el.querySelectorAll<HTMLElement>('[data-msg-key]'))) {
        Object.defineProperty(row, 'offsetHeight', { configurable: true, value: 132 });
      }

      // Unpin once via upward wheel
      await fireEvent.wheel(el, { deltaY: -120 });
      await tick();

      const saveSpy = vi.spyOn(readingAnchorStore, 'save');
      const setItemSpy = vi.spyOn(Storage.prototype, 'setItem');
      saveSpy.mockClear();
      setItemSpy.mockClear();
      rafCallbacks.length = 0;

      // Fire 20 rapid scroll events within a single animation frame
      for (let i = 1; i <= 20; i += 1) {
        el.scrollTop = 5400 - i * 25;
        await fireEvent.scroll(el);
      }
      await tick();

      // P1-1: Unpinning synchronously assigns windowScrollTop=currentTop BEFORE rAF -> zero 1-frame flash back to index 0!
      const mountedIndicesBeforeRaf = Array.from(el.querySelectorAll<HTMLElement>('[data-msg-index]')).map((n) =>
        Number(n.getAttribute('data-msg-index')),
      );
      expect(mountedIndicesBeforeRaf.length).toBeGreaterThan(0);
      expect(Math.min(...mountedIndicesBeforeRaf)).toBeGreaterThan(0);

      // Single-rAF coalescing + 0 storage thrash during hot scroll + .is-scrolling active
      expect(rafCallbacks.length).toBe(1);
      expect(saveSpy).toHaveBeenCalledTimes(0);
      expect(setItemSpy).toHaveBeenCalledTimes(0);
      expect(el.classList.contains('is-scrolling')).toBe(true);

      // Flush single rAF
      const cb = rafCallbacks.shift();
      cb?.(16);
      await tick();
      expect(saveSpy).toHaveBeenCalledTimes(0);

      // Advance settle timer (180ms) -> clears .is-scrolling, measures heights, persists anchor once
      vi.advanceTimersByTime(200);
      await tick();
      expect(el.classList.contains('is-scrolling')).toBe(false);

      // Re-render triggers settled rows to carry measured contain-intrinsic-block-size
      const settledWithIntrinsic = Array.from(el.querySelectorAll<HTMLElement>('.bf-flow-row.is-settled')).some((r) =>
        r.style.getPropertyValue('contain-intrinsic-block-size').includes('132px'),
      );
      expect(settledWithIntrinsic).toBe(true);

      view.unmount();
    } finally {
      globalThis.requestAnimationFrame = origRaf;
      globalThis.cancelAnimationFrame = origCancelRaf;
      appHost.remove();
    }
  });
});

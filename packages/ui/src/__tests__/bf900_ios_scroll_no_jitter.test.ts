import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import type { ChatTimelineMsg } from '../components/chat/chat_timeline_merge';
import VirtualMessageList from '../components/chat/VirtualMessageList.svelte';

function makeStreamingList(count: number, streamContent: string): ChatTimelineMsg[] {
  return Array.from({ length: count }, (_, i) => {
    const isLast = i === count - 1;
    return {
      key: `msg:${i + 1}`,
      id: i + 1,
      convId: 9002,
      convSeq: i + 1,
      senderRole: i % 2 === 0 ? 'user' : 'assistant',
      senderName: i % 2 === 0 ? '我' : 'Bot',
      content: isLast ? streamContent : `history message #${i + 1}`,
      status: 'SENT',
      queueState: 'SENT',
      msgStatus: isLast ? 'streaming' : 'done',
      streaming: isLast,
      createdAtMs: 1_700_000_000_000 + i * 1000,
    };
  });
}

describe('BF-900 (Cross-Platform iOS / Android / HarmonyOS / Desktop): zero scroll snapback during active 60Hz streaming', () => {
  afterEach(() => {
    document.documentElement.removeAttribute('data-host-platform');
    cleanup();
    vi.restoreAllMocks();
    vi.useRealTimers();
  });

  for (const platform of ['android', 'ios', 'harmonyos', 'desktop'] as const) {
    it(`blocks all programmatic scrollTop rewrites on ${platform} during 60Hz streaming chunks + ResizeObserver shifts while touching, scrolling up & coasting`, async () => {
      vi.useFakeTimers();
      document.documentElement.setAttribute('data-host-platform', platform);

      // Track ResizeObserver callbacks to fire real layout-shift notifications mid-scroll
      const roCallbacks: Array<() => void> = [];
      class MockResizeObserver {
        private cb: () => void;
        constructor(cb: ResizeObserverCallback) {
          this.cb = () => cb([], this as unknown as ResizeObserver);
          roCallbacks.push(this.cb);
        }
        observe(): void {}
        unobserve(): void {}
        disconnect(): void {}
      }
      vi.stubGlobal('ResizeObserver', MockResizeObserver);

      const rafQueue: FrameRequestCallback[] = [];
      vi.stubGlobal('requestAnimationFrame', (cb: FrameRequestCallback) => {
        rafQueue.push(cb);
        return rafQueue.length;
      });
      vi.stubGlobal('cancelAnimationFrame', () => {});

      const initialItems = makeStreamingList(160, 'chunk-0');
      const view = render(VirtualMessageList, {
        props: {
          items: initialItems,
          convId: 9002,
          listKey: `conv:9002:${platform}`,
          viewportHeight: 500,
          containerTestId: `vlist-bf900-${platform}`,
        },
      });
      await tick();

      const el = screen.getByTestId(`vlist-bf900-${platform}`) as HTMLDivElement;
      let scrollHeight = 16_000;
      let currentTop = 15_500;
      const scrollWrites: number[] = [];
      Object.defineProperty(el, 'scrollHeight', { configurable: true, get: () => scrollHeight });
      Object.defineProperty(el, 'clientHeight', { configurable: true, get: () => 500 });
      Object.defineProperty(el, 'scrollTop', {
        configurable: true,
        get: () => currentTop,
        set: (v: number) => {
          scrollWrites.push(v);
          currentTop = v;
        },
      });

      // Trigger a streaming chunk while pinned so a coalesced RAF snap is queued,
      // then immediately touch/pointer-down BEFORE RAF flushes -> pending snap MUST be cancelled!
      scrollHeight = 16_080;
      await view.rerender({
        items: makeStreamingList(160, 'chunk-1 growing bottom tail'),
        convId: 9002,
        listKey: `conv:9002:${platform}`,
        viewportHeight: 500,
        containerTestId: `vlist-bf900-${platform}`,
      });
      await tick();
      scrollWrites.length = 0;

      // Use pointerdown on desktop / touchstart on mobile (both wired passively in attachFlowContainerListeners)
      if (platform === 'desktop') {
        await fireEvent.pointerDown(el);
        await fireEvent.wheel(el, { deltaY: -80 });
      } else {
        await fireEvent.touchStart(el, { touches: [{ clientY: 220 }] });
        await fireEvent.touchMove(el, { touches: [{ clientY: 260 }] });
      }
      await tick();
      expect(el.getAttribute('data-pinned')).toBe('false');

      // Flush any stale RAF callbacks -> MUST NOT snap scrollTop!
      while (rafQueue.length > 0) rafQueue.shift()?.(performance.now());
      expect(scrollWrites).toEqual([]);

      // Simulate 60Hz streaming chunks + ResizeObserver shifts WHILE dragging upward across multiple virtual windows
      const dragPositions = [14_200, 12_800, 11_100, 9_400, 7_800];
      for (let i = 0; i < dragPositions.length; i += 1) {
        currentTop = dragPositions[i]!;
        await fireEvent.scroll(el);
        scrollHeight += 64;
        await view.rerender({
          items: makeStreamingList(160, `chunk-stream-${i}-${'x'.repeat((i + 1) * 40)}`),
          convId: 9002,
          listKey: `conv:9002:${platform}`,
          viewportHeight: 500,
          containerTestId: `vlist-bf900-${platform}`,
        });
        for (const cb of roCallbacks) cb();
        while (rafQueue.length > 0) rafQueue.shift()?.(performance.now());
        await tick();
      }
      expect(scrollWrites).toEqual([]);
      expect(currentTop).toBe(7_800);

      // Release finger/pointer -> momentum coast continues for 160ms (< 250ms coast window) while streaming still ticks!
      if (platform === 'desktop') await fireEvent.pointerUp(el);
      else await fireEvent.touchEnd(el);

      for (const [dt, top] of [
        [40, 6_900],
        [60, 6_100],
        [60, 5_400],
      ] as const) {
        vi.advanceTimersByTime(dt);
        currentTop = top;
        await fireEvent.scroll(el);
        scrollHeight += 48;
        await view.rerender({
          items: makeStreamingList(160, `chunk-coast-${top}-${'y'.repeat(120)}`),
          convId: 9002,
          listKey: `conv:9002:${platform}`,
          viewportHeight: 500,
          containerTestId: `vlist-bf900-${platform}`,
        });
        for (const cb of roCallbacks) cb();
        while (rafQueue.length > 0) rafQueue.shift()?.(performance.now());
        await tick();
      }
      expect(scrollWrites).toEqual([]);
      expect(currentTop).toBe(5_400);

      // After settle debounce (> 250ms), another bottom tailMutated stream chunk STILL must NEVER yank scrollTop!
      vi.advanceTimersByTime(300);
      scrollHeight += 96;
      await view.rerender({
        items: makeStreamingList(160, `chunk-after-settle-${'z'.repeat(200)}`),
        convId: 9002,
        listKey: `conv:9002:${platform}`,
        viewportHeight: 500,
        containerTestId: `vlist-bf900-${platform}`,
      });
      await tick();
      expect(scrollWrites).toEqual([]);
      expect(currentTop).toBe(5_400);

      // Explicit scrollToBottom() button jump still works immediately even after touch/scroll
      view.component.scrollToBottom();
      await tick();
      expect(el.getAttribute('data-pinned')).toBe('true');
      expect(currentTop).toBe(scrollHeight - 500);
      view.unmount();
    });
  }

  it('preserves idle pinned auto-follow during streaming when user is NOT touching/scrolling', async () => {
    const rafQueue: FrameRequestCallback[] = [];
    vi.stubGlobal('requestAnimationFrame', (cb: FrameRequestCallback) => {
      rafQueue.push(cb);
      return rafQueue.length;
    });
    vi.stubGlobal('cancelAnimationFrame', () => {});

    const view = render(VirtualMessageList, {
      props: {
        items: makeStreamingList(20, 'hello'),
        convId: 9003,
        listKey: 'conv:9003',
        viewportHeight: 400,
        containerTestId: 'vlist-bf900-idle-pin',
      },
    });
    await tick();

    const el = screen.getByTestId('vlist-bf900-idle-pin') as HTMLDivElement;
    let scrollHeight = 1_200;
    let currentTop = 800;
    Object.defineProperty(el, 'scrollHeight', { configurable: true, get: () => scrollHeight });
    Object.defineProperty(el, 'clientHeight', { configurable: true, get: () => 400 });
    Object.defineProperty(el, 'scrollTop', {
      configurable: true,
      get: () => currentTop,
      set: (v: number) => {
        currentTop = v;
      },
    });

    scrollHeight = 1_360;
    await view.rerender({
      items: makeStreamingList(20, 'hello world streaming more tokens'),
      convId: 9003,
      listKey: 'conv:9003',
      viewportHeight: 400,
      containerTestId: 'vlist-bf900-idle-pin',
    });
    await tick();
    while (rafQueue.length > 0) rafQueue.shift()?.(performance.now());
    expect(el.getAttribute('data-pinned')).toBe('true');
    expect(currentTop).toBe(960);
    view.unmount();
  });
});

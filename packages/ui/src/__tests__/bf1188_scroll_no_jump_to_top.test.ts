import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { readingAnchorStore } from '../bindings/reading_anchor';
import type { ChatTimelineMsg } from '../components/chat/chat_timeline_merge';
import VirtualMessageList from '../components/chat/VirtualMessageList.svelte';

function makeChatItems(count: number, opts?: { streamingTail?: boolean; tailText?: string; thinking?: string; convId?: number }): ChatTimelineMsg[] {
  const convId = opts?.convId ?? 1188;
  return Array.from({ length: count }, (_, idx) => {
    const isLast = idx === count - 1;
    const isStream = Boolean(opts?.streamingTail && isLast);
    return {
      id: idx + 1,
      key: `msg:${idx + 1}`,
      convId,
      convSeq: idx + 1,
      senderRole: idx % 2 === 0 ? 'user' : 'assistant',
      senderName: idx % 2 === 0 ? '我' : 'Bot',
      content: isLast && opts?.tailText !== undefined ? opts.tailText : `History reply #${idx + 1}`,
      ...(isStream && opts?.thinking ? { thinking: opts.thinking } : {}),
      status: 'SENT',
      queueState: 'SENT',
      msgStatus: isStream ? 'streaming' : 'done',
      streaming: isStream,
      createdAtMs: 1_760_000_000_000 + idx * 1000,
    };
  });
}

function installVirtualGeometry(container: HTMLDivElement, rowHeightPx = 420, initialViewH = 600): {
  setViewH: (h: number) => void;
  setScrollTopRaw: (top: number) => void;
  getScrollTop: () => number;
  getScrollHeight: () => number;
  readTopAnchor: () => { msgKey: string; topOffsetPx: number };
  restore: () => void;
} {
  let viewH = initialViewH;
  let scrollTopVal = 0;

  const computeSpacerHeight = (testId: string): number => {
    const sp = container.querySelector<HTMLElement>(`[data-testid="${testId}"]`);
    if (!sp) return 0;
    const raw = Number.parseFloat(sp.style.height || '0');
    return Number.isFinite(raw) ? raw : 0;
  };

  const getScrollHeight = (): number => {
    const rows = container.querySelectorAll<HTMLElement>('[data-msg-key]').length;
    return computeSpacerHeight('virtual-top-spacer') + rows * rowHeightPx + computeSpacerHeight('virtual-bottom-spacer');
  };

  Object.defineProperty(container, 'clientHeight', { configurable: true, get: () => viewH });
  Object.defineProperty(container, 'scrollHeight', { configurable: true, get: () => getScrollHeight() });
  Object.defineProperty(container, 'scrollTop', {
    configurable: true,
    get: () => scrollTopVal,
    set: (v: number) => {
      const maxTop = Math.max(0, getScrollHeight() - viewH);
      scrollTopVal = Math.max(0, Math.min(v, maxTop));
    },
  });

  const origGetRect = HTMLElement.prototype.getBoundingClientRect;
  const origOffsetHeightDesc = Object.getOwnPropertyDescriptor(HTMLElement.prototype, 'offsetHeight');
  const origOffsetTopDesc = Object.getOwnPropertyDescriptor(HTMLElement.prototype, 'offsetTop');

  const getRowIndexInContainer = (el: HTMLElement): number => {
    if (!el.hasAttribute('data-msg-key') || !container.contains(el)) return -1;
    const rows = container.querySelectorAll<HTMLElement>('[data-msg-key]');
    for (let i = 0; i < rows.length; i += 1) {
      if (rows[i] === el) return i;
    }
    return -1;
  };

  vi.spyOn(HTMLElement.prototype, 'getBoundingClientRect').mockImplementation(function (this: HTMLElement): DOMRect {
    if (this === container) {
      return { top: 0, bottom: viewH, left: 0, right: 800, width: 800, height: viewH, x: 0, y: 0, toJSON: () => ({}) } as DOMRect;
    }
    const idx = getRowIndexInContainer(this);
    if (idx >= 0) {
      const top = computeSpacerHeight('virtual-top-spacer') + idx * rowHeightPx - scrollTopVal;
      return { top, bottom: top + rowHeightPx, left: 0, right: 800, width: 800, height: rowHeightPx, x: 0, y: top, toJSON: () => ({}) } as DOMRect;
    }
    return origGetRect.call(this);
  });

  Object.defineProperty(HTMLElement.prototype, 'offsetHeight', {
    configurable: true,
    get(this: HTMLElement): number {
      return getRowIndexInContainer(this) >= 0 ? rowHeightPx : (origOffsetHeightDesc?.get?.call(this) ?? 0);
    },
  });
  Object.defineProperty(HTMLElement.prototype, 'offsetTop', {
    configurable: true,
    get(this: HTMLElement): number {
      const idx = getRowIndexInContainer(this);
      if (idx >= 0) return computeSpacerHeight('virtual-top-spacer') + idx * rowHeightPx;
      return origOffsetTopDesc?.get?.call(this) ?? 0;
    },
  });

  return {
    setViewH: (h: number) => {
      viewH = h;
      const maxTop = Math.max(0, getScrollHeight() - viewH);
      if (scrollTopVal > maxTop) scrollTopVal = maxTop;
    },
    setScrollTopRaw: (top: number) => {
      const maxTop = Math.max(0, getScrollHeight() - viewH);
      scrollTopVal = Math.max(0, Math.min(top, maxTop));
    },
    getScrollTop: () => scrollTopVal,
    getScrollHeight,
    readTopAnchor: () => {
      const cRect = container.getBoundingClientRect();
      for (const r of container.querySelectorAll<HTMLElement>('[data-msg-key]')) {
        const rr = r.getBoundingClientRect();
        if (rr.bottom > cRect.top + 1) {
          return { msgKey: r.getAttribute('data-msg-key')!, topOffsetPx: rr.top - cRect.top };
        }
      }
      throw new Error('No visible anchor row in viewport');
    },
    restore: () => {
      if (origOffsetHeightDesc) Object.defineProperty(HTMLElement.prototype, 'offsetHeight', origOffsetHeightDesc);
      if (origOffsetTopDesc) Object.defineProperty(HTMLElement.prototype, 'offsetTop', origOffsetTopDesc);
    },
  };
}

describe('P0 BF-1188: Zero Scroll Jump-to-Top During Thinking/Streaming History Reading & Message Send', () => {
  beforeEach(() => {
    vi.useFakeTimers();
    readingAnchorStore.clear(1188);
    readingAnchorStore.clear(1189);
    readingAnchorStore.clear(1190);
  });

  afterEach(() => {
    cleanup();
    vi.useRealTimers();
    vi.restoreAllMocks();
  });

  it('prevents heightCache/windowScrollTop ratchet cascade to start=0 across 30 thinking chunks while scrolled up in 120-msg virtualized chat', async () => {
    const view = render(VirtualMessageList, {
      props: {
        items: makeChatItems(120, { streamingTail: true, thinking: 'step-0', tailText: '' }),
        convId: 1188,
        listKey: 'dialog:1188',
        viewportHeight: 600,
        containerTestId: 'bf1188-ratchet',
      },
    });
    await tick();

    const container = screen.getByTestId('bf1188-ratchet') as HTMLDivElement;
    const geom = installVirtualGeometry(container, 420, 600);
    try {
      const api = view.component as unknown as { scrollToIndex: (i: number) => void; isPinned: () => boolean };
      api.scrollToIndex(75);
      await tick();
      await tick();
      vi.advanceTimersByTime(300);
      await tick();

      expect(api.isPinned()).toBe(false);
      const anchorBefore = geom.readTopAnchor();
      const firstIdxBefore = Math.min(
        ...Array.from(container.querySelectorAll<HTMLElement>('[data-msg-index]')).map((n) => Number(n.getAttribute('data-msg-index'))),
      );
      expect(firstIdxBefore).toBeGreaterThan(40);

      for (let step = 1; step <= 30; step += 1) {
        await view.rerender({
          items: makeChatItems(120, {
            streamingTail: true,
            thinking: `thinking step ${step} ${'reasoning '.repeat(step)}`,
            tailText: step > 20 ? `reply chunk ${step}` : '',
          }),
          convId: 1188,
          listKey: 'dialog:1188',
          viewportHeight: 600,
          containerTestId: 'bf1188-ratchet',
        });
        await tick();
        await tick();
      }

      const mountedIndices = Array.from(container.querySelectorAll<HTMLElement>('[data-msg-index]')).map((n) =>
        Number(n.getAttribute('data-msg-index')),
      );
      expect(Math.min(...mountedIndices)).toBeGreaterThan(40);
      const anchorAfter = geom.readTopAnchor();
      expect(anchorAfter.msgKey).toBe(anchorBefore.msgKey);
      expect(Math.abs(anchorAfter.topOffsetPx - anchorBefore.topOffsetPx)).toBeLessThanOrEqual(1);
    } finally {
      geom.restore();
    }
  });

  it('stays strictly pinned at bottom after sending a message from scrolled-up history even when virtual window collapses & composer shrinks', async () => {
    const view = render(VirtualMessageList, {
      props: {
        items: makeChatItems(80, { convId: 1189 }),
        convId: 1189,
        listKey: 'dialog:1189',
        viewportHeight: 600,
        containerTestId: 'bf1188-send-unpinned',
      },
    });
    await tick();

    const container = screen.getByTestId('bf1188-send-unpinned') as HTMLDivElement;
    const geom = installVirtualGeometry(container, 420, 600);
    try {
      const api = view.component as unknown as {
        scrollToIndex: (i: number) => void;
        scrollToBottom: (syncAfterTick?: boolean) => void;
        isPinned: () => boolean;
      };
      api.scrollToIndex(15);
      await tick();
      vi.advanceTimersByTime(300);
      expect(api.isPinned()).toBe(false);

      // Desktop ChatPane calls scrollToBottom(false) BEFORE appending optimistic user + streaming rows
      api.scrollToBottom(false);
      await tick();

      // Optimistic user message + optimistic assistant placeholder appended & draft clears (composer shrinks -> clientHeight grows 600 -> 680)
      const sentItems = [
        ...makeChatItems(80, { convId: 1189 }),
        {
          id: 0, key: 'opt:c_send_1', convId: 1189, convSeq: 0, senderRole: 'user' as const, senderName: '我',
          content: '新发送的消息', status: 'SENT' as const, queueState: 'SENT' as const, msgStatus: 'done' as const, createdAtMs: 1_760_000_999_000,
        },
        {
          id: 0, key: 'opt:active-stream-1189', convId: 1189, convSeq: 0, senderRole: 'assistant' as const, senderName: 'Bot',
          content: '', status: 'SENT' as const, queueState: 'SENT' as const, msgStatus: 'streaming' as const, streaming: true, createdAtMs: 1_760_000_999_001,
        },
      ];
      await view.rerender({
        items: sentItems,
        convId: 1189,
        listKey: 'dialog:1189',
        viewportHeight: 680,
        containerTestId: 'bf1188-send-unpinned',
      });
      await tick();

      // Simulate browser scroll clamp firing after composer shrinks (clientHeight 600 -> 680) & spacer switches
      geom.setViewH(680);
      geom.setScrollTopRaw(Math.max(0, geom.getScrollHeight() - 680 - 120));
      await fireEvent.scroll(container);
      await tick();

      expect(api.isPinned()).toBe(true);
      expect(container.getAttribute('data-pinned')).toBe('true');
      expect(geom.getScrollTop()).toBe(geom.getScrollHeight() - 680);
      expect(container.querySelector('[data-msg-key="opt:active-stream-1189"]')).toBeTruthy();
    } finally {
      geom.restore();
    }
  });

  it('negative/boundary: immediate upward wheel within 300ms of scrollToBottom unpins at 0ms, stale pre-scroll anchor never yanks, and right-click never wedges userTouchActive', async () => {
    const roCallbacks: Array<() => void> = [];
    class MockRO {
      private cb: () => void;
      constructor(cb: ResizeObserverCallback) {
        this.cb = () => cb([], this as unknown as ResizeObserver);
        roCallbacks.push(this.cb);
      }
      observe(): void {}
      unobserve(): void {}
      disconnect(): void {}
    }
    vi.stubGlobal('ResizeObserver', MockRO);

    const view = render(VirtualMessageList, {
      props: {
        items: makeChatItems(60, { convId: 1190, streamingTail: true, thinking: 'init' }),
        convId: 1190,
        listKey: 'dialog:1190',
        viewportHeight: 600,
        containerTestId: 'bf1188-neg',
      },
    });
    await tick();

    const container = screen.getByTestId('bf1188-neg') as HTMLDivElement;
    const geom = installVirtualGeometry(container, 420, 600);
    try {
      const api = view.component as unknown as {
        scrollToIndex: (i: number) => void;
        scrollToBottom: (syncAfterTick?: boolean) => void;
        isPinned: () => boolean;
      };

      // 1) Right-click (button=2) inside list must NOT wedge userTouchActive=true
      api.scrollToBottom(true);
      await tick();
      await fireEvent.pointerDown(container, { button: 2 });
      await view.rerender({
        items: makeChatItems(61, { convId: 1190, streamingTail: true, thinking: 'after right click' }),
        convId: 1190,
        listKey: 'dialog:1190',
        viewportHeight: 600,
        containerTestId: 'bf1188-neg',
      });
      await tick();
      expect(api.isPinned()).toBe(true);
      expect(geom.getScrollTop()).toBe(geom.getScrollHeight() - 600);

      // 2) Immediate upward wheel inside 300ms explicit-pin grace window MUST unpin immediately (0ms)
      await fireEvent.wheel(container, { deltaY: -120 });
      await tick();
      expect(api.isPinned()).toBe(false);
      expect(container.getAttribute('data-pinned')).toBe('false');

      // 3) User settles at index 20 (captures pendingAnchor), then scrolls DOWN to a lower offset;
      // ResizeObserver firing before settle MUST NOT yank scrollTop back to index 20!
      api.scrollToIndex(20);
      await tick();
      vi.advanceTimersByTime(300);
      const posAt20 = geom.getScrollTop();

      const lowerPos = posAt20 + 600;
      geom.setScrollTopRaw(lowerPos);
      await fireEvent.scroll(container);
      // Advance past momentum coast (>250ms) WITHOUT letting settle recapture if cleared; RO fires
      vi.advanceTimersByTime(100);
      for (const cb of roCallbacks) cb();
      await tick();
      expect(geom.getScrollTop()).toBe(lowerPos);
    } finally {
      geom.restore();
    }
  });
});

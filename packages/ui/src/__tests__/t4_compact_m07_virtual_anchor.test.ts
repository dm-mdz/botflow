import { afterEach, describe, expect, it, vi } from 'vitest';
import { cleanup, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import VirtualMessageList from '../components/chat/VirtualMessageList.svelte';
import {
  DEFAULT_ROW_ESTIMATE_PX,
  WINDOW_OVERSCAN_ROWS,
  attachFlowResizePin,
  computeVirtualWindow,
  syncCommitReadingAnchor,
} from '../components/chat/virtual_list_helper';
import type { ChatTimelineMsg } from '../components/chat/chat_timeline_merge';
import { readingAnchorStore } from '../components/chat/reading_anchor_dom';

function makeTimelineItems(count: number, tailContent = 'tail-0'): ChatTimelineMsg[] {
  return Array.from({ length: count }, (_, idx) => ({
    id: idx + 1,
    key: `msg:${idx}`,
    convId: 907,
    convSeq: idx + 1,
    senderRole: idx % 2 === 0 ? 'user' : 'assistant',
    senderName: idx % 2 === 0 ? '我' : '总监',
    content: idx === count - 1 ? tailContent : `M07 message #${idx}`,
    status: 'SENT',
    queueState: 'SENT',
    msgStatus: 'done',
    streaming: false,
    createdAtMs: 1_760_000_000_000 + idx * 1000,
  }));
}

/**
 * Installs deterministic virtual-list geometry in jsdom where each rendered row has a real height
 * of `rowHeightPx` (140px vs 96px DEFAULT_ROW_ESTIMATE_PX) and top spacer uses its inline style
 * height, mirroring Chrome's exact box model when `topSpacerPx` drops from 96px -> 0px while
 * mounting `msg:0` (height 140px => +44px delta above `msg:4`).
 */
function installRealRowGeometry(container: HTMLDivElement, rowHeightPx = 140, viewH = 600): () => void {
  Object.defineProperty(container, 'clientHeight', { configurable: true, value: viewH });

  const computeSpacerHeight = (testId: string): number => {
    const sp = container.querySelector<HTMLElement>(`[data-testid="${testId}"]`);
    if (!sp) return 0;
    const raw = Number.parseFloat(sp.style.height || '0');
    return Number.isFinite(raw) ? raw : 0;
  };

  Object.defineProperty(container, 'scrollHeight', {
    configurable: true,
    get: () => {
      const rows = container.querySelectorAll<HTMLElement>('[data-msg-key]').length;
      return (
        computeSpacerHeight('virtual-top-spacer') +
        rows * rowHeightPx +
        computeSpacerHeight('virtual-bottom-spacer')
      );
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
      const top = computeSpacerHeight('virtual-top-spacer') + idx * rowHeightPx - container.scrollTop;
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

  return () => {
    if (origOffsetHeightDesc) Object.defineProperty(HTMLElement.prototype, 'offsetHeight', origOffsetHeightDesc);
    if (origOffsetTopDesc) Object.defineProperty(HTMLElement.prototype, 'offsetTop', origOffsetTopDesc);
  };
}

describe('T4-M02: VirtualMessageList synchronous anchor lock on !pinned topSpacerPx 96->0 shift', () => {
  afterEach(() => {
    cleanup();
    readingAnchorStore.clear(907);
    vi.restoreAllMocks();
  });

  it('reproduces heightCache 96->140px + topSpacerPx 96->0 transition and locks top anchor <= 1px synchronously WITHOUT flushing RAF', async () => {
    // Deliberately starve requestAnimationFrame (simulating 4-worker heavy CPU load)
    const starvedRafCallbacks: FrameRequestCallback[] = [];
    vi.spyOn(globalThis, 'requestAnimationFrame').mockImplementation((cb: FrameRequestCallback) => {
      starvedRafCallbacks.push(cb);
      return starvedRafCallbacks.length;
    });
    vi.spyOn(globalThis, 'cancelAnimationFrame').mockImplementation(() => undefined);

    const items = makeTimelineItems(38, 'tail-initial');
    const targetIdx = WINDOW_OVERSCAN_ROWS + 1;
    const targetScrollTop = targetIdx * DEFAULT_ROW_ESTIMATE_PX;

    // Verify pure window math reproduces exact 1->0 & 96->0 shift when heightCache updates 96->140px
    const emptyCache = new Map<string, number>();
    const winBefore = computeVirtualWindow(items, emptyCache, targetScrollTop, 600, false, -1);
    expect(winBefore.start).toBe(1);
    expect(winBefore.topSpacerPx).toBe(DEFAULT_ROW_ESTIMATE_PX);

    const measuredCache = new Map<string, number>();
    for (let i = 1; i <= 25; i += 1) measuredCache.set(`msg:${i}`, 140);
    const winAfter = computeVirtualWindow(items, measuredCache, targetScrollTop, 600, false, -1);
    expect(winAfter.start).toBe(0);
    expect(winAfter.topSpacerPx).toBe(0);

    const mounted = render(VirtualMessageList, {
      props: {
        items,
        convId: 907,
        listKey: 'conv-907',
        viewportHeight: 600,
        containerTestId: 't4-m07-vlist',
      },
    });
    await tick();

    const container = screen.getByTestId('t4-m07-vlist') as HTMLDivElement;
    const restoreGeom = installRealRowGeometry(container, 140, 600);
    try {

    // Jump to index WINDOW_OVERSCAN_ROWS + 1 (scrollTop = 9 * 96 = 864 -> start=1, topSpacerPx=96, !pinned)
    const listApi = mounted.component as unknown as {
      scrollToIndex: (idx: number) => void;
      isPinned: () => boolean;
    };
    listApi.scrollToIndex(targetIdx);
    await tick();
    await tick();

    expect(listApi.isPinned()).toBe(false);
    expect(container.getAttribute('data-pinned')).toBe('false');
    const spacerBefore = container.querySelector<HTMLElement>('[data-testid="virtual-top-spacer"]');
    expect(spacerBefore?.style.height).toBe('96px');
    expect(container.scrollTop).toBe(targetScrollTop);

    // Record exact visible top anchor BEFORE tail streaming arrival
    const readTopAnchor = (): { msgKey: string; topOffsetPx: number } => {
      const cRect = container.getBoundingClientRect();
      for (const r of container.querySelectorAll<HTMLElement>('[data-msg-key]')) {
        const rr = r.getBoundingClientRect();
        if (rr.bottom > cRect.top + 1) {
          return { msgKey: r.getAttribute('data-msg-key')!, topOffsetPx: rr.top - cRect.top };
        }
      }
      throw new Error('No visible anchor row found');
    };
    const anchorBefore = readTopAnchor();
    expect(anchorBefore.msgKey).toBe('msg:6');

    // Trigger live tail streaming mutation -> heightCache (140px) shifts virtualWin.start 1->0 & topSpacerPx 96->0!
    // NOTE: starvedRafCallbacks are NEVER executed — fix MUST lock anchor synchronously inside commit cycle!
    const nextItems = makeTimelineItems(39, 'tail-streaming-chunk-1');
    await mounted.rerender({
      items: nextItems,
      convId: 907,
      listKey: 'conv-907',
      viewportHeight: 600,
      containerTestId: 't4-m07-vlist',
    });
    await tick();

    expect(container.querySelector('[data-testid="virtual-top-spacer"]')).toBeNull();
    expect(container.querySelector('[data-msg-key="msg:0"]')).toBeTruthy();

    // scrollTop MUST have compensated synchronously (+44px: 864 -> 908) so anchor visual offset drift <= 1px!
    const anchorAfter = readTopAnchor();
    expect(anchorAfter.msgKey).toBe(anchorBefore.msgKey);
    expect(Math.abs(anchorAfter.topOffsetPx - anchorBefore.topOffsetPx)).toBeLessThanOrEqual(1);
    expect(container.scrollTop).toBeGreaterThanOrEqual(targetScrollTop + 43);
    expect(container.scrollTop).toBeLessThanOrEqual(targetScrollTop + 45);
    } finally {
      restoreGeom();
    }
  });

  it('syncCommitReadingAnchor and attachFlowResizePin restore drift synchronously without RAF queuing', () => {
    const rafSpy = vi.spyOn(globalThis, 'requestAnimationFrame');

    const container = document.createElement('div');
    const flow = document.createElement('div');
    const row = document.createElement('div');
    row.setAttribute('data-msg-key', 'msg:4');
    flow.appendChild(row);
    container.appendChild(flow);
    container.scrollTop = 480;

    container.getBoundingClientRect = () =>
      ({ top: 0, bottom: 600, left: 0, right: 800, width: 800, height: 600, x: 0, y: 0, toJSON: () => ({}) }) as DOMRect;
    Object.defineProperty(row, 'offsetHeight', { configurable: true, value: 140 });
    row.getBoundingClientRect = () => {
      const top = 390.4 - container.scrollTop; // at scrollTop=480 => -89.6 (+43.9px shift from -133.5)
      return { top, bottom: top + 140, left: 0, right: 800, width: 800, height: 140, x: 0, y: top, toJSON: () => ({}) } as DOMRect;
    };

    const cache = new Map<string, number>();
    const res = syncCommitReadingAnchor({
      container,
      flowEl: flow,
      anchor: { msgKey: 'msg:4', topOffsetPx: -133.5 },
      heightCache: cache,
      windowed: true,
    });
    expect(Math.abs(res.scrollTop - 523.9)).toBeLessThanOrEqual(0.5);
    expect(cache.get('msg:4')).toBe(140);
    expect(Math.abs(row.getBoundingClientRect().top - -133.5)).toBeLessThanOrEqual(0.5);

    // ResizeObserver callback executes synchronously without scheduling RAF
    let roCallback: ResizeObserverCallback | null = null;
    const origRO = globalThis.ResizeObserver;
    class SyncMockRO {
      constructor(cb: ResizeObserverCallback) {
        roCallback = cb;
      }
      observe(): void {}
      unobserve(): void {}
      disconnect(): void {}
    }
    globalThis.ResizeObserver = SyncMockRO as unknown as typeof ResizeObserver;
    try {
      const onResize = vi.fn();
      const detach = attachFlowResizePin(flow, onResize);
      expect(roCallback).not.toBeNull();
      roCallback!([], {} as ResizeObserver);
      expect(onResize).toHaveBeenCalledTimes(1);
      expect(rafSpy).not.toHaveBeenCalled();
      detach();
    } finally {
      globalThis.ResizeObserver = origRO;
    }
  });
});

import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { cleanup, fireEvent, render } from '@testing-library/svelte';
import { tick } from 'svelte';
import VirtualMessageList from '../components/chat/VirtualMessageList.svelte';
import type { ChatTimelineMsg } from '../components/chat/chat_timeline_merge';
import { readingAnchorStore } from '../components/chat/reading_anchor_dom';
import { createPinnedStreamScrollLock, STREAM_STICK_GUARD_MS } from '../components/chat/virtual_list_stick_lock';

function makeStreamItems(count: number, tailContent: string, streaming = true): ChatTimelineMsg[] {
  const out: ChatTimelineMsg[] = [];
  for (let i = 0; i < count; i += 1) {
    const isLast = i === count - 1;
    out.push({
      id: i + 1,
      convId: 821,
      convSeq: i + 1,
      key: `msg-${i + 1}`,
      senderRole: i % 2 === 0 ? 'user' : 'assistant',
      senderName: i % 2 === 0 ? '我' : 'Bot',
      content: isLast ? tailContent : `Settled history message #${i + 1}`,
      status: 'SENT',
      queueState: 'SENT',
      msgStatus: isLast && streaming ? 'streaming' : 'done',
      streaming: isLast && streaming,
      createdAtMs: 1_760_000_000_000 + i * 1000,
    });
  }
  return out;
}

describe('BF-821: iPadOS WKWebView monotonic stick-to-bottom lock (0px software reversal)', () => {
  beforeEach(() => {
    readingAnchorStore.reset();
  });

  afterEach(() => {
    cleanup();
    readingAnchorStore.reset();
    vi.restoreAllMocks();
  });

  it('ignores delayed WKWebView scroll events inside 220ms transition band while honoring 0ms upward intent', () => {
    const lock = createPinnedStreamScrollLock();
    const t0 = 10_000;
    lock.recordCommit(1000, 1150, true, t0);
    lock.recordCommit(1150, 1320, true, t0 + 16);
    lock.recordCommit(1320, 1480, true, t0 + 32);

    // Delayed frame-1 scroll carrying stale 1000..1320 arrives 40ms later: MUST be ignored
    expect(
      lock.shouldIgnorePinnedScroll({
        currentTop: 1000,
        distFromBottom: 480,
        isProgrammaticCommit: false,
        upwardIntentActive: false,
        hasStreamingTail: true,
        nowMs: t0 + 50,
      }),
    ).toBe(true);
    expect(
      lock.shouldIgnorePinnedScroll({
        currentTop: 1150,
        distFromBottom: 330,
        isProgrammaticCommit: false,
        upwardIntentActive: false,
        hasStreamingTail: true,
        nowMs: t0 + 60,
      }),
    ).toBe(true);

    // 0ms user upward intent immediately overrides lock
    expect(
      lock.shouldIgnorePinnedScroll({
        currentTop: 1150,
        distFromBottom: 330,
        isProgrammaticCommit: false,
        upwardIntentActive: true,
        hasStreamingTail: true,
        nowMs: t0 + 60,
      }),
    ).toBe(false);

    // After 220ms guard window expires, distant upward scroll is NOT ignored
    expect(
      lock.shouldIgnorePinnedScroll({
        currentTop: 600,
        distFromBottom: 880,
        isProgrammaticCommit: false,
        upwardIntentActive: false,
        hasStreamingTail: true,
        nowMs: t0 + 32 + STREAM_STICK_GUARD_MS + 10,
      }),
    ).toBe(false);

    // Top spacer latches while pinned+streaming for same winStart and releases on unpin
    expect(lock.resolveEffectiveTopSpacerPx({ rawTopSpacerPx: 1440, winStart: 15, pinned: true, hasStreamingTail: true })).toBe(1440);
    expect(lock.resolveEffectiveTopSpacerPx({ rawTopSpacerPx: 1680, winStart: 15, pinned: true, hasStreamingTail: true })).toBe(1440);
    expect(lock.resolveEffectiveTopSpacerPx({ rawTopSpacerPx: 1680, winStart: 15, pinned: false, hasStreamingTail: true })).toBe(1680);
  });

  it('maintains 0px programmatic upward reversal and invariant topSpacerPx across 100 delayed-scroll streaming chunks', async () => {
    let dynamicScrollHeight = 3600;
    const view = render(VirtualMessageList, {
      props: {
        convId: 821,
        listKey: 'conv:821',
        viewportHeight: 700,
        containerTestId: 'ipad-stream-list',
        items: makeStreamItems(40, 'chunk-0', true),
      },
    });
    await tick();

    const listEl = view.getByTestId('ipad-stream-list') as HTMLDivElement;
    let scrollTopBacking = 2900;
    const committedTops: number[] = [];
    Object.defineProperty(listEl, 'clientHeight', { configurable: true, get: () => 700 });
    Object.defineProperty(listEl, 'scrollHeight', { configurable: true, get: () => dynamicScrollHeight });
    Object.defineProperty(listEl, 'scrollTop', {
      configurable: true,
      get: () => scrollTopBacking,
      set: (v: number) => {
        scrollTopBacking = v;
        committedTops.push(v);
      },
    });

    const spacerBefore = view.getByTestId('virtual-top-spacer').getAttribute('style');
    let prevMaxTop = dynamicScrollHeight - 700;

    for (let i = 1; i <= 100; i += 1) {
      dynamicScrollHeight += 120;
      await view.rerender({
        convId: 821,
        listKey: 'conv:821',
        viewportHeight: 700,
        containerTestId: 'ipad-stream-list',
        items: makeStreamItems(40, `chunk-${i} `.repeat(i), true),
      });
      await tick();

      // Simulate delayed iPadOS WKWebView async scroll carrying stale maxTop_{t-1}
      const savedTop = scrollTopBacking;
      scrollTopBacking = prevMaxTop;
      await fireEvent.scroll(listEl);
      scrollTopBacking = savedTop;
      prevMaxTop = dynamicScrollHeight - 700;

      expect(listEl.getAttribute('data-pinned')).toBe('true');
      expect(listEl.getAttribute('data-stream-stick')).toBe('true');
    }

    expect(committedTops.length).toBeGreaterThanOrEqual(100);
    let maxUpwardReversal = 0;
    for (let i = 1; i < committedTops.length; i += 1) {
      const drop = committedTops[i - 1]! - committedTops[i]!;
      if (drop > maxUpwardReversal) maxUpwardReversal = drop;
    }
    expect(maxUpwardReversal).toBe(0);
    expect(view.getByTestId('virtual-top-spacer').getAttribute('style')).toBe(spacerBefore);

    // 0ms user upward override via wheel unpins immediately and stays unpinned during further streaming
    await fireEvent.wheel(listEl, { deltaY: -80 });
    await tick();
    expect(listEl.getAttribute('data-pinned')).toBe('false');

    dynamicScrollHeight += 180;
    await view.rerender({
      convId: 821,
      listKey: 'conv:821',
      viewportHeight: 700,
      containerTestId: 'ipad-stream-list',
      items: makeStreamItems(40, 'post-unpin-chunk', true),
    });
    await tick();
    expect(listEl.getAttribute('data-pinned')).toBe('false');
  });

  it('disables WebKit content-visibility: auto during stream-stick and on iPad/iOS hosts', async () => {
    const fsModName = ['node', 'fs'].join(':');
    const fsMod = (await import(/* @vite-ignore */ fsModName)) as {
      readFileSync: (p: string, enc: 'utf-8') => string;
    };
    const css = fsMod.readFileSync('src/components/chat/virtual_message_list.css', 'utf-8');
    expect(css).toContain(".bf-virtual-list[data-stream-stick='true'] .bf-flow-row.is-settled");
    expect(css).toContain("html[data-host-platform='ipad'] .bf-flow-row.is-settled");
    expect(css).toContain('content-visibility: visible;');
  });
});

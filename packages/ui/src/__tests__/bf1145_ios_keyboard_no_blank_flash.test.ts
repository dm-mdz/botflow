// @vitest-environment jsdom
import { readFileSync } from 'node:fs';
import { resolve } from 'node:path';
import { cleanup, render } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import type { ChatTimelineMsg } from '../components/chat/chat_timeline_merge';
import VirtualMessageList from '../components/chat/VirtualMessageList.svelte';
import {
  computeVirtualWindow,
  MAX_WINDOW_MOUNTED_ROWS,
} from '../components/chat/virtual_list_helper';

function makeMessages(count: number): ChatTimelineMsg[] {
  const base = 1_700_000_000_000;
  return Array.from({ length: count }, (_, i) => ({
    key: `m-${i + 1}`,
    id: i + 1,
    convId: 1145,
    convSeq: i + 1,
    senderRole: i % 2 === 0 ? 'user' : 'assistant',
    senderName: i % 2 === 0 ? '我' : '助手',
    content: `消息 #${i + 1}`,
    status: 'SENT',
    createdAtMs: base + i * 1000,
    streaming: false,
  }));
}

describe('BF-1145 Part B: Web UI VirtualMessageList keyboard-open anti-blank & opaque backing', () => {
  afterEach(() => {
    delete document.documentElement.dataset.hostPlatform;
    cleanup();
    vi.restoreAllMocks();
  });

  it('computeVirtualWindow keeps full mounted window & non-empty tail rows across rapid viewport shrink (844 -> 480 -> 240 -> 844)', () => {
    const items = makeMessages(60);
    const cache = new Map<string, number>(items.map((it) => [it.key, 96]));

    // Pinned at bottom: tail rows [35..59] stay stably mounted across every height transition
    for (const h of [844, 620, 480, 240, 480, 844]) {
      const win = computeVirtualWindow(items, cache, 0, h, true);
      expect(win.windowed).toBe(true);
      expect(win.end).toBe(59);
      expect(win.end - win.start + 1).toBe(MAX_WINDOW_MOUNTED_ROWS);
    }

    // Unpinned near middle/tail: shrinking viewport height MUST NOT unmount rows below MAX_WINDOW_MOUNTED_ROWS
    const scrollTop = 32 * 96;
    const before = computeVirtualWindow(items, cache, scrollTop, 844, false);
    const shrunk = computeVirtualWindow(items, cache, scrollTop, 480, false);
    const severeShrink = computeVirtualWindow(items, cache, scrollTop, 240, false);
    const restored = computeVirtualWindow(items, cache, scrollTop, 844, false);

    for (const w of [before, shrunk, severeShrink, restored]) {
      expect(w.end - w.start + 1).toBe(MAX_WINDOW_MOUNTED_ROWS);
      expect(w.start).toBeLessThanOrEqual(32);
      expect(w.end).toBeGreaterThanOrEqual(32);
    }
  });

  it('VirtualMessageList snaps synchronously on viewport shrink (844 -> 480 -> 844) with zero blank/unmount frames', async () => {
    const origRO = globalThis.ResizeObserver;
    const prevHostPlatform = document.documentElement.dataset.hostPlatform;
    document.documentElement.dataset.hostPlatform = 'ios';
    const roCallbacks: Array<{ cb: ResizeObserverCallback; el: Element }> = [];
    class FakeResizeObserver {
      private cb: ResizeObserverCallback;
      constructor(cb: ResizeObserverCallback) { this.cb = cb; }
      observe(el: Element) { roCallbacks.push({ cb: this.cb, el }); }
      unobserve() {}
      disconnect() {}
    }
    globalThis.ResizeObserver = FakeResizeObserver as unknown as typeof ResizeObserver;

    // Defer rAF to prove shrink snap happens SYNCHRONOUSLY before next paint (0 1-frame flash!)
    const rafQueue: FrameRequestCallback[] = [];
    vi.spyOn(globalThis, 'requestAnimationFrame').mockImplementation((cb) => {
      rafQueue.push(cb);
      return rafQueue.length;
    });
    vi.spyOn(globalThis, 'cancelAnimationFrame').mockImplementation(() => undefined);

    try {
      const items = makeMessages(50);
      const view = render(VirtualMessageList, {
        props: {
          items,
          convId: 1145,
          viewportHeight: 844,
          containerTestId: 'bf1145-list',
        },
      });
      await tick();

      const listEl = view.getByTestId('bf1145-list') as HTMLDivElement;
      let clientH = 844;
      const totalScrollH = 5000;
      let scrollTopVal = totalScrollH - clientH;
      Object.defineProperty(listEl, 'clientHeight', { configurable: true, get: () => clientH });
      Object.defineProperty(listEl, 'scrollHeight', { configurable: true, get: () => totalScrollH });
      Object.defineProperty(listEl, 'scrollTop', {
        configurable: true,
        get: () => scrollTopVal,
        set: (v: number) => { scrollTopVal = Math.max(0, Math.min(totalScrollH - clientH, v)); },
      });

      const listRo = roCallbacks.find((r) => r.el === listEl);
      expect(listRo).toBeDefined();

      // Establish baseline 844px height
      listRo!.cb([{
        target: listEl,
        contentRect: { height: 844, width: 390 } as DOMRectReadOnly,
        borderBoxSize: [{ blockSize: 844, inlineSize: 390 } as ResizeObserverSize],
      } as unknown as ResizeObserverEntry], {} as ResizeObserver);
      for (const cb of rafQueue.splice(0)) cb(16);
      await tick();
      expect(listEl.querySelectorAll('.bf-flow-row').length).toBe(MAX_WINDOW_MOUNTED_ROWS);
      expect(listEl.querySelector('[data-msg-index="49"]')).not.toBeNull();

      // Keyboard opens rapidly: 844px -> 480px (WITHOUT flushing rAF yet!)
      clientH = 480;
      listRo!.cb([{
        target: listEl,
        contentRect: { height: 480, width: 390 } as DOMRectReadOnly,
        borderBoxSize: [{ blockSize: 480, inlineSize: 390 } as ResizeObserverSize],
      } as unknown as ResizeObserverEntry], {} as ResizeObserver);
      await tick();

      // Must snap synchronously to bottom (totalScrollH - 480 = 4520) with all 25 tail rows mounted
      expect(scrollTopVal).toBe(totalScrollH - 480);
      expect(listEl.querySelectorAll('.bf-flow-row').length).toBe(MAX_WINDOW_MOUNTED_ROWS);
      expect(listEl.querySelector('[data-msg-index="49"]')).not.toBeNull();

      // Keyboard closes: 480px -> 844px
      clientH = 844;
      listRo!.cb([{
        target: listEl,
        contentRect: { height: 844, width: 390 } as DOMRectReadOnly,
        borderBoxSize: [{ blockSize: 844, inlineSize: 390 } as ResizeObserverSize],
      } as unknown as ResizeObserverEntry], {} as ResizeObserver);
      for (const cb of rafQueue.splice(0)) cb(32);
      await tick();
      expect(listEl.querySelectorAll('.bf-flow-row').length).toBe(MAX_WINDOW_MOUNTED_ROWS);
      expect(listEl.querySelector('[data-msg-index="49"]')).not.toBeNull();
    } finally {
      globalThis.ResizeObserver = origRO;
      if (prevHostPlatform === undefined) delete document.documentElement.dataset.hostPlatform;
      else document.documentElement.dataset.hostPlatform = prevHostPlatform;
    }
  });

  it('compact_chat.css enforces opaque theme background across chat root, list host, stream, and flow list + zero iOS composer lag transition', () => {
    const chatCss = readFileSync(resolve(process.cwd(), 'src/shells/compact/compact_chat.css'), 'utf8');
    expect(chatCss).toMatch(/\.ph-chat-root\s*\{[^}]*background:\s*var\(--ph-bg\)/);
    expect(chatCss).toMatch(/\.ph-chat-list-host\s*\{[^}]*background:\s*var\(--ph-bg\)/);
    expect(chatCss).toMatch(/\.ph-chat-stream\s*\{[^}]*background:\s*var\(--ph-bg\)/);
    expect(chatCss).toMatch(/\.ph-chat-stream \.bf-flow-list\s*\{[^}]*background:\s*var\(--ph-bg\)/);
    expect(chatCss).toMatch(/html\[data-host-platform='ios'\] \.ph-composer-wrap\s*\{\s*transition:\s*none;\s*\}/);
  });
});

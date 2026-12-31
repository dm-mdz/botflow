import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import type { ChatMessage } from '../bindings/chat.svelte';
import { compareOrderedChatMessages } from '../bindings/chat_stream_merge';
import { voiceAsrConfigStore } from '../bindings/voice_asr_config.svelte';
import { buildConvTimeline, type ChatTimelineMsg } from '../components/chat/chat_timeline_merge';
import VirtualMessageList from '../components/chat/VirtualMessageList.svelte';
import {
  clampVoicePauseMs,
  VOICE_PAUSE_LONG_MS,
  VOICE_PAUSE_MAX_MS,
  VOICE_PAUSE_MIN_MS,
  VOICE_PAUSE_SHORT_MS,
} from '@botflow/core/state/voice';
import CompactChatComposer from '../shells/compact/CompactChatComposer.svelte';
import { mockHostBridge, resetTestHarness } from './test_harness';

async function readUiSrc(relPath: string): Promise<string> {
  const fsModName = ['node', 'fs'].join(':');
  const fsMod = (await import(/* @vite-ignore */ fsModName)) as {
    readFileSync: (p: string, enc: 'utf-8') => string;
  };
  return fsMod.readFileSync(relPath, 'utf-8');
}

function makeWindowedItems(count: number): ChatTimelineMsg[] {
  return Array.from({ length: count }, (_, i) => ({
    key: `msg:${i + 1}`,
    id: i + 1,
    convId: 9001,
    convSeq: i + 1,
    senderRole: i % 2 === 0 ? 'user' : 'assistant',
    senderName: i % 2 === 0 ? '我' : 'Bot',
    content: `msg-${i + 1}`,
    status: 'SENT',
    queueState: 'SENT',
    msgStatus: 'done',
    createdAtMs: 1_700_000_000_000 + i * 1000,
  }));
}

describe('Car FE-1B: BF-900 + BF-897 + BF-879 + BF-903 + BF-905 + BF-911 + BF-890', () => {
  beforeEach(() => {
    resetTestHarness();
    voiceAsrConfigStore.reset();
  });

  afterEach(() => {
    mockHostBridge(null);
    cleanup();
    vi.restoreAllMocks();
    vi.useRealTimers();
  });

  it('BF-900: VirtualMessageList never rewrites el.scrollTop backwards during touch drag / momentum coast when virtualWin shifts', async () => {
    vi.useFakeTimers();
    const items = makeWindowedItems(160);
    const view = render(VirtualMessageList, {
      props: {
        items,
        convId: 9001,
        listKey: 'conv:9001',
        viewportHeight: 500,
        containerTestId: 'vlist-bf900',
      },
    });
    await tick();

    const el = screen.getByTestId('vlist-bf900') as HTMLDivElement;
    let currentTop = 12_000;
    const scrollWrites: number[] = [];
    Object.defineProperty(el, 'scrollHeight', { configurable: true, get: () => 16_000 });
    Object.defineProperty(el, 'clientHeight', { configurable: true, get: () => 500 });
    Object.defineProperty(el, 'scrollTop', {
      configurable: true,
      get: () => currentTop,
      set: (v: number) => {
        scrollWrites.push(v);
        currentTop = v;
      },
    });

    // Unpin via touch pull-down (0ms immediate unpin) & drag smoothly across multiple virtual window shifts
    await fireEvent.touchStart(el, { touches: [{ clientY: 200 }] });
    await fireEvent.touchMove(el, { touches: [{ clientY: 240 }] });
    await tick();
    expect(el.getAttribute('data-pinned')).toBe('false');

    scrollWrites.length = 0;
    for (const nextTop of [10_800, 9_200, 7_600, 6_000]) {
      currentTop = nextTop;
      await fireEvent.scroll(el);
      await tick();
    }
    // Release finger -> iOS WKWebView momentum coast continues for ~150ms
    await fireEvent.touchEnd(el);
    vi.advanceTimersByTime(60);
    currentTop = 4_800;
    await fireEvent.scroll(el);
    await tick();

    // Zero backward/oscillating programmatic scrollTop rewrites during active touch or momentum coast!
    expect(scrollWrites).toEqual([]);
    expect(currentTop).toBe(4_800);

    // After 180ms settle debounce, anchor capture & height measurement finish cleanly without mutating scrollTop
    vi.advanceTimersByTime(220);
    await tick();
    expect(scrollWrites).toEqual([]);
    view.unmount();
  });

  it('BF-900 (streaming + ResizeObserver + touchcancel): 60Hz streaming chunks & ResizeObserver never snap back scrollTop mid-drag/momentum', async () => {
    vi.useFakeTimers();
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

    const makeStream = (tailText: string): ChatTimelineMsg[] =>
      makeWindowedItems(160).map((it, idx, arr) =>
        idx === arr.length - 1 ? { ...it, content: tailText, msgStatus: 'streaming', streaming: true } : it,
      );

    const view = render(VirtualMessageList, {
      props: {
        items: makeStream('stream-0'),
        convId: 9009,
        listKey: 'conv:9009',
        viewportHeight: 500,
        containerTestId: 'vlist-bf900-stream',
      },
    });
    await tick();

    const el = screen.getByTestId('vlist-bf900-stream') as HTMLDivElement;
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

    // Queue pending RAF snap via streaming chunk while pinned, then touchstart cancels it immediately
    scrollHeight = 16_080;
    await view.rerender({ items: makeStream('stream-1'), convId: 9009, listKey: 'conv:9009', viewportHeight: 500, containerTestId: 'vlist-bf900-stream' });
    await tick();
    scrollWrites.length = 0;

    await fireEvent.touchStart(el, { touches: [{ clientY: 200 }] });
    await fireEvent.touchMove(el, { touches: [{ clientY: 245 }] });
    while (rafQueue.length > 0) rafQueue.shift()?.(performance.now());
    expect(scrollWrites).toEqual([]);

    // Active drag + 60Hz streaming chunks + ResizeObserver layout shifts -> ZERO scrollTop snapbacks
    for (const [i, nextTop] of [13_800, 12_100, 10_400, 8_700].entries()) {
      currentTop = nextTop;
      await fireEvent.scroll(el);
      scrollHeight += 64;
      await view.rerender({ items: makeStream(`stream-drag-${i}-${'a'.repeat((i + 1) * 32)}`), convId: 9009, listKey: 'conv:9009', viewportHeight: 500, containerTestId: 'vlist-bf900-stream' });
      for (const cb of roCallbacks) cb();
      while (rafQueue.length > 0) rafQueue.shift()?.(performance.now());
      await tick();
    }
    // OS gesture cancel (touchcancel) clears touchActive cleanly & enters momentum coast
    await fireEvent.touchCancel(el);
    vi.advanceTimersByTime(80);
    currentTop = 7_200;
    await fireEvent.scroll(el);
    scrollHeight += 64;
    await view.rerender({ items: makeStream('stream-coast-after-cancel'), convId: 9009, listKey: 'conv:9009', viewportHeight: 500, containerTestId: 'vlist-bf900-stream' });
    for (const cb of roCallbacks) cb();
    while (rafQueue.length > 0) rafQueue.shift()?.(performance.now());
    await tick();

    expect(scrollWrites).toEqual([]);
    expect(currentTop).toBe(7_200);
    view.unmount();
  });

  it('BF-897 / BF-867: VAD pause defaults 1400/1200ms, safe 300..5000ms clamp & voiceAsrConfigStore parsing (core C11 owns VAD)', () => {
    expect(VOICE_PAUSE_SHORT_MS).toBe(1_400);
    expect(VOICE_PAUSE_LONG_MS).toBe(1_200);
    expect(clampVoicePauseMs(100, 1_400)).toBe(VOICE_PAUSE_MIN_MS);
    expect(clampVoicePauseMs(9_999, 1_200)).toBe(VOICE_PAUSE_MAX_MS);
    expect(clampVoicePauseMs(undefined, 1_400)).toBe(1_400);

    // Store parses snake_case pause_short_ms / pause_long_ms with safe clamping & preferred_mic
    voiceAsrConfigStore.applyRpcResponse({
      enabled: true,
      language: 'zh',
      preferred_mic: 'Built-in Mic',
      pause_short_ms: 1_900,
      pause_long_ms: 1_500,
    });
    expect(voiceAsrConfigStore.pauseShortMs).toBe(1_900);
    expect(voiceAsrConfigStore.pauseLongMs).toBe(1_500);
    expect(voiceAsrConfigStore.preferredMic).toBe('Built-in Mic');
    expect(voiceAsrConfigStore.snapshot().pauseShortMs).toBe(1_900);
    expect(voiceAsrConfigStore.snapshot().pauseLongMs).toBe(1_500);
    expect(voiceAsrConfigStore.snapshot().preferredMic).toBe('Built-in Mic');
  });

  it('BF-879: mid-stream optimistic user follow-up stays strictly BELOW active streaming assistant while idle-sent user still precedes its own stream', () => {
    const baseTs = 1_700_000_000_000;
    const makeRow = (patch: Partial<ChatMessage>): ChatMessage => ({
      id: 0,
      convId: 79,
      convSeq: 0,
      clientMsgId: '',
      senderRole: 'user',
      senderName: '我',
      content: 'hi',
      status: 'SENT',
      queueState: 'SENT',
      msgStatus: 'done',
      createdAtMs: baseTs,
      ...patch,
    });

    // 1) Idle-sent user (T=0) + its own newly spawned unsequenced stream (T=+50) -> user FIRST, stream SECOND
    const idleUser = makeRow({ clientMsgId: 'opt-u1', createdAtMs: baseTs });
    const ownStream = makeRow({
      clientMsgId: 'active-stream-79',
      senderRole: 'assistant',
      senderName: 'Bot',
      content: 'replying...',
      msgStatus: 'streaming',
      createdAtMs: baseTs + 50,
    });
    expect([ownStream, idleUser].sort(compareOrderedChatMessages).map((m) => m.clientMsgId)).toEqual([
      'opt-u1',
      'active-stream-79',
    ]);

    // 2) Active unsequenced stream (T=+50) + mid-stream optimistic user follow-up (T=+500) -> stream FIRST, follow-up BELOW
    const midStreamFollowUp = makeRow({ clientMsgId: 'opt-u2', content: 'follow up', createdAtMs: baseTs + 500 });
    expect([midStreamFollowUp, ownStream, idleUser].sort(compareOrderedChatMessages).map((m) => m.clientMsgId)).toEqual([
      'opt-u1',
      'active-stream-79',
      'opt-u2',
    ]);

    // 3) Sequenced active stream (id=50, convSeq=10, T=0) + non-steered mid-stream optimistic follow-up (id=0, convSeq=0, T=+500)
    const seqStream = makeRow({
      id: 50,
      convSeq: 10,
      senderRole: 'assistant',
      senderName: 'Bot',
      content: 'working on answer',
      msgStatus: 'streaming',
      createdAtMs: baseTs,
    });
    const active = {
      active: true,
      turnId: 9,
      convId: 79,
      activeMsgId: 50,
      activeConvSeq: 10,
      botId: 1,
      phase: 'streaming' as const,
      phaseLabel: '',
      startedAtMs: baseTs,
      plan: [],
      contextUsed: 0,
      contextSize: 0,
      contextRatio: 0,
      ttftMs: 0,
      tps: 0,
      cacheHitRate: 0,
    };
    const timeline = buildConvTimeline([seqStream, midStreamFollowUp], active);
    expect(timeline.map((m) => m.clientMsgId || String(m.id))).toEqual(['50', 'opt-u2']);
  });

  it('BF-903 & BF-905: CompactChatComposer exposes Camera menu entry (capture=environment) before Photo and expandable queued bar text', async () => {
    const longQueued: ChatMessage = {
      id: 9051,
      convId: 830,
      convSeq: 15,
      clientMsgId: 'q-9051',
      senderRole: 'user',
      senderName: '我',
      content: '第一行非常长的排队消息内容\n第二行需要点击展开才能完整查看的详细说明',
      status: 'QUEUED',
      queueState: 'QUEUED',
      msgStatus: 'done',
      createdAtMs: 1_700_000_000_000,
    };
    const onPromoteQueued = vi.fn();
    const onWithdrawQueued = vi.fn();

    const view = render(CompactChatComposer, {
      props: {
        convId: 830,
        projId: 1,
        draftText: '',
        queuedMessages: [longQueued],
        isStreaming: true,
        sending: false,
        sendError: null,
        modelChipLabel: 'Gemini',
        permLabel: '标准审批',
        onDraftChange: vi.fn(),
        onSend: vi.fn(),
        onStop: vi.fn(),
        onPromoteQueued,
        onWithdrawQueued,
      },
    });
    await tick();

    // BF-903: open '+' menu -> Camera entry appears BEFORE Photo/Image and wires to capture="environment" input
    await fireEvent.click(screen.getByTestId('phone-composer-attach-btn'));
    const menu = screen.getByTestId('phone-add-context-menu');
    const items = Array.from(menu.querySelectorAll<HTMLButtonElement>('[role="menuitem"]')).map((el) =>
      el.getAttribute('data-testid'),
    );
    expect(items[0]).toBe('phone-add-ctx-camera');
    expect(items[1]).toBe('phone-add-ctx-image');

    const cameraInput = view.container.querySelector('input[type="file"][capture="environment"]') as HTMLInputElement | null;
    expect(cameraInput).not.toBeNull();
    expect(cameraInput?.getAttribute('accept')).toBe('image/*');
    const clickSpy = vi.spyOn(cameraInput!, 'click').mockImplementation(() => undefined);
    await fireEvent.click(screen.getByTestId('phone-add-ctx-camera'));
    expect(clickSpy).toHaveBeenCalledTimes(1);

    // BF-905: queued bar text toggles aria-expanded & .is-expanded while keeping promote/withdraw intact
    const expandBtn = screen.getByTestId('phone-queued-expand-9051');
    expect(expandBtn.getAttribute('aria-expanded')).toBe('false');
    expect(expandBtn.classList.contains('is-expanded')).toBe(false);
    await fireEvent.click(expandBtn);
    expect(expandBtn.getAttribute('aria-expanded')).toBe('true');
    expect(expandBtn.classList.contains('is-expanded')).toBe(true);
    await fireEvent.click(expandBtn);
    expect(expandBtn.getAttribute('aria-expanded')).toBe('false');

    await fireEvent.click(screen.getByTestId('phone-queued-promote-9051'));
    await fireEvent.click(screen.getByTestId('phone-queued-withdraw-9051'));
    expect(onPromoteQueued).toHaveBeenCalledWith(longQueued);
    expect(onWithdrawQueued).toHaveBeenCalledWith(longQueued);
    view.unmount();
  });

  it('BF-911 & BF-890: ChatMessageRail hides by default (opacity: 0) and ChatAcpToast sits at top-right (not bottom: 20px)', async () => {
    const railSrc = await readUiSrc('src/components/chat/ChatMessageRail.svelte');
    const toastSrc = await readUiSrc('src/components/chat/ChatAcpToast.svelte');

    expect(railSrc).toMatch(/\.bf-mr\s*\{[^}]*opacity:\s*0;/);
    expect(railSrc).toMatch(/\.bf-mr:hover[\s\S]*?opacity:\s*1;/);

    expect(toastSrc).toMatch(/\.bf-acp-toast\s*\{[^}]*top:\s*calc\(var\(--titlebar-h,\s*48px\)\s*\+\s*12px\);/);
    expect(toastSrc).toMatch(/\.bf-acp-toast\s*\{[^}]*z-index:\s*var\(--z-toast\);/);
    expect(toastSrc).not.toMatch(/\.bf-acp-toast\s*\{[^}]*bottom:\s*20px;/);
  });
});

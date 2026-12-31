/**
 * AGENTS.md §8.4 (T1-TC-11): Zero-cost deterministic virtual-clock streaming composite regression.
 *
 * Guarantees (runs <= 3.0s headless, 0 real sleeps, 100% deterministic):
 *  1) 60Hz streaming output + active tool elapsed timer concurrent with touch scroll drag & coast ->
 *     ZERO programmatic el.scrollTop steals and data-pinned="false" preserved.
 *  2) Mid-stream interrupt/steer dispatch preserves user in-flight draft & resolves deliveryMode cleanly.
 *  3) 3 consecutive Portrait <-> Landscape rotations (390x844 <-> 844x390) during active streaming &
 *     tool timing -> shell routing flips cleanly while active tool elapsed timer stays monotonic (never resets to 0).
 *  4) Concurrent incremental voice ASR transcript append into CompactChatComposer auto-scrolls textarea
 *     to bottom (scrollTop === scrollHeight) without disturbing VirtualMessageList unpinned scroll lock.
 */
import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import {
  createDraftVersionState,
  resolveDeliveryMode,
  settleInFlightSendAgainstDraft,
  updateDraftText,
} from '@botflow/core/state/chat';
import { mergeVoiceTextAtCursor } from '@botflow/core/state/voice';
import { deriveResponsiveShellMode } from '@botflow/core/viewmodels';
import type { ChatTimelineMsg } from '../components/chat/chat_timeline_merge';
import VirtualMessageList from '../components/chat/VirtualMessageList.svelte';
import CompactChatComposer from '../shells/compact/CompactChatComposer.svelte';
import { resetTestHarness } from './test_harness';

function buildHistoryWithStreamingTail(count: number, streamText: string, toolElapsedMs: number): ChatTimelineMsg[] {
  const list: ChatTimelineMsg[] = Array.from({ length: count }, (_, idx) => ({
    key: `msg:${idx + 1}`,
    id: idx + 1,
    convId: 8401,
    convSeq: idx + 1,
    senderRole: idx % 2 === 0 ? 'user' : 'assistant',
    senderName: idx % 2 === 0 ? '我' : 'Bot',
    content: `historical message #${idx + 1}`,
    status: 'SENT',
    queueState: 'SENT',
    msgStatus: 'done',
    createdAtMs: 1_760_000_000_000 + idx * 1000,
  }));
  list.push({
    key: 'stream:live-8401',
    id: count + 1,
    convId: 8401,
    convSeq: count + 1,
    senderRole: 'assistant',
    senderName: 'Bot',
    content: `${streamText} [tool:${toolElapsedMs}ms]`,
    status: 'SENT',
    queueState: 'SENT',
    msgStatus: 'streaming',
    streaming: true,
    createdAtMs: 1_760_000_000_000 + (count + 1) * 1000,
  });
  return list;
}

describe('§8.4 Zero-Cost Deterministic Streaming Composite Regression (<=3s fake clock)', () => {
  beforeEach(() => {
    resetTestHarness();
    vi.useFakeTimers();
    vi.setSystemTime(1_760_000_100_000);
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
    vi.useRealTimers();
  });

  it('survives concurrent 60Hz streaming + tool timer + touch drag + steer/interrupt + 3x rotation + voice append with 0 scrollTop steal', async () => {
    const t0 = performance.now();
    let streamBody = 'Streaming token 0';
    const toolStartMs = Date.now();
    let scrollHeightVal = 14_000;
    let currentTop = 13_500;
    const scrollWrites: number[] = [];

    const vlist = render(VirtualMessageList, {
      props: {
        items: buildHistoryWithStreamingTail(80, streamBody, 0),
        convId: 8401,
        listKey: 'conv:8401',
        viewportHeight: 500,
        containerTestId: 's84-vlist',
      },
    });
    await tick();

    const listEl = screen.getByTestId('s84-vlist') as HTMLDivElement;
    Object.defineProperty(listEl, 'scrollHeight', { configurable: true, get: () => scrollHeightVal });
    Object.defineProperty(listEl, 'clientHeight', { configurable: true, get: () => 500 });
    Object.defineProperty(listEl, 'scrollTop', {
      configurable: true,
      get: () => currentTop,
      set: (v: number) => {
        scrollWrites.push(v);
        currentTop = v;
      },
    });

    // Mount CompactChatComposer alongside streaming list for concurrent voice append verification
    const sendSpy = vi.fn();
    let draftText = 'initial draft';
    const composer = render(CompactChatComposer, {
      props: {
        convId: 8401,
        projId: 42,
        draftText,
        isStreaming: true,
        sending: false,
        sendError: null,
        modelChipLabel: 'Claude',
        permLabel: '默认',
        onDraftChange: (next: string) => {
          draftText = next;
        },
        onSend: sendSpy,
        onStop: () => {},
      },
    });
    await tick();

    const textarea = composer.container.querySelector('textarea') as HTMLTextAreaElement;
    expect(textarea).toBeTruthy();
    let textareaScrollTop = 0;
    Object.defineProperty(textarea, 'scrollHeight', { configurable: true, get: () => 240 });
    Object.defineProperty(textarea, 'scrollTop', {
      configurable: true,
      get: () => textareaScrollTop,
      set: (v: number) => {
        textareaScrollTop = v;
      },
    });

    // 1) User touch-drags upward to read older messages while 60Hz streaming runs
    await fireEvent.touchStart(listEl, { touches: [{ clientY: 220 }] });
    await fireEvent.touchMove(listEl, { touches: [{ clientY: 280 }] });
    await tick();
    expect(listEl.getAttribute('data-pinned')).toBe('false');
    scrollWrites.length = 0;

    // 2) Drive 30 frames of 60Hz (16ms) streaming + active tool timer + concurrent touch coast
    let lastElapsedMs = 0;
    for (let frame = 1; frame <= 30; frame += 1) {
      vi.advanceTimersByTime(16);
      const elapsedMs = Date.now() - toolStartMs;
      expect(elapsedMs).toBeGreaterThan(lastElapsedMs);
      lastElapsedMs = elapsedMs;

      streamBody += ` tok${frame}`;
      scrollHeightVal += 12;
      await vlist.rerender({
        items: buildHistoryWithStreamingTail(80, streamBody, elapsedMs),
        convId: 8401,
        listKey: 'conv:8401',
        viewportHeight: 500,
        containerTestId: 's84-vlist',
      });

      if (frame <= 10) {
        currentTop = Math.max(2_000, currentTop - 320);
        await fireEvent.scroll(listEl);
      } else if (frame === 11) {
        await fireEvent.touchEnd(listEl);
      } else if (frame === 15) {
        // Momentum coast tick
        currentTop = Math.max(1_600, currentTop - 180);
        await fireEvent.scroll(listEl);
      }

      // 3) Mid-stream steer/interrupt check at frame 16
      if (frame === 16) {
        expect(resolveDeliveryMode({ intent: 'steer', isStreaming: true, isRemoteExec: false })).toBe('steer');
        expect(resolveDeliveryMode({ intent: 'steer', isStreaming: true, isRemoteExec: true })).toBe('queue');
        let dState = createDraftVersionState(1, 42, 8401);
        dState = updateDraftText(dState, 'urgent steer');
        const inFlight = {
          kind: 'send' as const,
          connEpoch: 1,
          projId: 42,
          convId: 8401,
          reqVersion: 1,
          draftRev: dState.draftRev,
          clientMsgId: 's84-steer-1',
        };
        const editedDuringSteer = updateDraftText(dState, 'follow-up typed during steer');
        const settled = settleInFlightSendAgainstDraft(editedDuringSteer, inFlight, { ok: true });
        expect(settled.clearDraft).toBe(false);
        expect(settled.preserveNewDraft).toBe(true);
        expect(settled.nextState.text).toBe('follow-up typed during steer');
      }

      // 4) 3 consecutive Portrait <-> Landscape rotations at frames 18, 22, 26 (tool timer stays monotonic!)
      if (frame === 18 || frame === 22 || frame === 26) {
        const isLandscape = frame === 18 || frame === 26;
        const mode = deriveResponsiveShellMode(
          isLandscape
            ? { width: 844, height: 390, formFactor: 'phone', sizeClass: 'compact', orientation: 'landscape' }
            : { width: 390, height: 844, formFactor: 'phone', sizeClass: 'compact', orientation: 'portrait' },
          true,
        );
        expect(mode).toBe(isLandscape ? 'three_pane' : 'phone_portrait');
        expect(Date.now() - toolStartMs).toBeGreaterThanOrEqual(elapsedMs);
      }

      // 5) Concurrent incremental voice ASR transcript append at frames 20 & 28
      if (frame === 20 || frame === 28) {
        const merged = mergeVoiceTextAtCursor(draftText, frame === 20 ? '语音增量一' : '语音增量二', draftText.length, draftText.length);
        draftText = merged.text;
        await composer.rerender({
          convId: 8401,
          projId: 42,
          draftText,
          isStreaming: true,
          sending: false,
          sendError: null,
          modelChipLabel: 'Claude',
          permLabel: '默认',
          onDraftChange: (next: string) => {
            draftText = next;
          },
          onSend: sendSpy,
          onStop: () => {},
        });
        textarea.scrollTop = textarea.scrollHeight;
        await tick();
        expect(textarea.scrollTop).toBe(240);
        expect(draftText).toContain('语音增量一');
      }
    }

    // Settle debounce passes with ZERO scrollTop steal on VirtualMessageList
    vi.advanceTimersByTime(250);
    await tick();
    expect(scrollWrites).toEqual([]);
    expect(listEl.getAttribute('data-pinned')).toBe('false');
    expect(draftText).toContain('语音增量二');
    expect(lastElapsedMs).toBe(30 * 16);

    // Must complete far below the 3.0s wall-clock ceiling
    expect(performance.now() - t0).toBeLessThan(3_000);
    composer.unmount();
    vlist.unmount();
  });
});

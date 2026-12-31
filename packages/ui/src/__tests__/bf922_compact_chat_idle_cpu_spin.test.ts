// @vitest-environment jsdom
import { cleanup, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { catalogStore } from '../bindings/catalog.svelte';
import { chatStore, type ChatMessage } from '../bindings/chat.svelte';
import { clusterStore } from '../bindings/cluster.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import CompactChatView from '../shells/compact/CompactChatView.svelte';
import { mockRpcTransport, resetTestHarness } from './test_harness';

function makeCompletedHistory(convId: number, count: number): ChatMessage[] {
  const base = 1_700_000_000_000;
  return Array.from({ length: count }, (_, i) => ({
    id: 5000 + i,
    msgUid: `mu-${5000 + i}`,
    convId,
    convSeq: i + 1,
    senderRole: i % 2 === 0 ? 'user' : 'assistant',
    senderBotId: i % 2 === 0 ? undefined : 208,
    senderName: i % 2 === 0 ? '我' : '小助理',
    content: i % 2 === 0 ? `问题 ${i + 1}` : `回复 ${i + 1}：已完成验证。`,
    thinking: i % 2 === 1 ? 'Completed reasoning summary.' : undefined,
    thinkingMs: i % 2 === 1 ? 4200 : undefined,
    status: 'SENT',
    queueState: 'SENT',
    msgStatus: 'done',
    createdAtMs: base + i * 60_000,
    finishedAtMs: base + i * 60_000 + 4200,
  }));
}

describe('P0 QC R1 (MOBILE_IDLE_CHAT_WEBCONTENT_CPU_SPIN_97PCT): CompactChatView idle settles to 0 rAF / 0 ResizeObserver / 0 $effect churn', () => {
  beforeEach(() => {
    resetTestHarness();
    chatStore.resetForHostSwitch();
    streamStore.resetForHostSwitch();
    presenceStore.byBot = {};
    draftsStore.clear(111379);
    workspaceStore.projects = [
      {
        id: 1, projUid: 'proj-1', name: 'BotFlow', description: '', workspacePath: '/repo',
        managerBotId: 208, archived: false, sortOrder: 0, stages: [], homeModulesOrder: [],
      },
    ];
    workspaceStore.bots = [
      {
        id: 208, projId: 1, groupId: null, name: '小助理', role: '主控', vendor: 'agy',
        model: 'gemini-4-neon-high', reasoningTier: 'medium', permMode: 'default',
        isManager: true, dmConvId: 111379, sortOrder: 0, hidden: false, pinned: false,
        handoffSummary: '', execDeviceId: 'dev_qc_ipad', bindEpoch: 1, extraDirs: [],
      },
    ];
    chatStore.conversations = [
      {
        id: 111379, convUid: 'c-111379', projId: 1, title: '小助理', kind: 'dm_human',
        isGroup: false, dissolved: false, unreadCount: 0, memberBotIds: [208], lastSeq: 40,
      },
    ];
    chatStore.messagesByConv = { 111379: makeCompletedHistory(111379, 40) };
    presenceStore.ingestTopicBot({
      bot_id: 208, state_name: 'IDLE', active_conv_id: 0, active_turn_id: 0, presence_seq: 1, boot_epoch: 1,
    });
    clusterStore.status = {
      ...clusterStore.status,
      primaryDeviceId: 'dev_qc_ipad',
      primaryDeviceName: 'dev_qc_ipad',
    };
    catalogStore.byDeviceId = {};
  });

  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    vi.restoreAllMocks();
    vi.useRealTimers();
  });

  it('does NOT re-mount ResizeObserver/MutationObserver or spin rAF when padded .ph-chat-stream clientHeight (883) != contentRect.height (841)', async () => {
    vi.useFakeTimers();
    const origRO = globalThis.ResizeObserver;
    const origMO = globalThis.MutationObserver;
    const origRaf = globalThis.requestAnimationFrame;
    const origCancelRaf = globalThis.cancelAnimationFrame;

    let streamElRef: HTMLElement | null = null;
    let streamRoConstructs = 0;
    let streamRoDisconnects = 0;
    let moConstructs = 0;
    let moDisconnects = 0;
    let rafCount = 0;
    const rafQueue = new Map<number, FrameRequestCallback>();
    const streamRoCallbacks: Array<(entries: Array<Partial<ResizeObserverEntry>>) => void> = [];

    // Replicate WebKit/Chromium real-browser behavior: observing a padded container immediately
    // schedules an initial ResizeObserver callback with contentRect.height = clientHeight - 42px padding.
    let clientH = 883;
    let contentH = 841;
    let scrollH = 4200;

    class BrowserLikeResizeObserver {
      private cb: (entries: Array<Partial<ResizeObserverEntry>>) => void;
      private targets: Element[] = [];
      constructor(cb: (entries: Array<Partial<ResizeObserverEntry>>) => void) {
        this.cb = cb;
      }
      observe(el: Element): void {
        this.targets.push(el);
        if (el.classList.contains('bf-virtual-list')) {
          streamElRef = el as HTMLElement;
          streamRoConstructs += 1;
          streamRoCallbacks.push(this.cb);
          Object.defineProperty(el, 'clientHeight', { configurable: true, get: () => clientH });
          Object.defineProperty(el, 'scrollHeight', { configurable: true, get: () => scrollH });
          // Deliver asynchronous initial observation like real WKWebView / Chromium
          queueMicrotask(() => {
            if (!this.targets.includes(el)) return;
            this.cb([{
              target: el,
              contentRect: { height: contentH, width: 792 } as DOMRectReadOnly,
              borderBoxSize: [{ blockSize: clientH, inlineSize: 792 } as ResizeObserverSize],
            }]);
          });
        }
      }
      unobserve(el: Element): void { this.targets = this.targets.filter((t) => t !== el); }
      disconnect(): void {
        if (this.targets.some((t) => t.classList.contains('bf-virtual-list'))) {
          streamRoDisconnects += 1;
        }
        this.targets = [];
      }
    }

    class CountingMO extends origMO {
      constructor(cb: MutationCallback) {
        moConstructs += 1;
        super(cb);
      }
      override disconnect(): void {
        moDisconnects += 1;
        super.disconnect();
      }
    }

    const setIntSpy = vi.spyOn(globalThis, 'setInterval');
    let historyCalls = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.history') {
        historyCalls += 1;
        return { ok: true, result: { items: [], has_more: true, last_turn_status: 'done' } };
      }
      return { ok: true, result: {} };
    });

    vi.stubGlobal('ResizeObserver', BrowserLikeResizeObserver);
    vi.stubGlobal('MutationObserver', CountingMO);
    vi.stubGlobal('requestAnimationFrame', (cb: FrameRequestCallback) => {
      rafCount += 1;
      const id = rafCount;
      rafQueue.set(id, cb);
      return id;
    });
    vi.stubGlobal('cancelAnimationFrame', (id: number) => { rafQueue.delete(id); });

    const flushRafFrames = async (maxFrames = 12): Promise<number> => {
      let ran = 0;
      for (let i = 0; i < maxFrames && rafQueue.size > 0; i += 1) {
        const entries = Array.from(rafQueue.entries());
        rafQueue.clear();
        for (const [, cb] of entries) {
          cb(performance.now());
          ran += 1;
        }
        await tick();
        await Promise.resolve();
      }
      return ran;
    };

    try {
      const view = render(CompactChatView, {
        convId: 111379,
        projId: 1,
        botId: 208,
        onBack: vi.fn(),
        onOpenBotSpace: vi.fn(),
        onOpenPreviewUrl: vi.fn(),
      });
      await tick();
      await Promise.resolve();
      await flushRafFrames(10);

      // Even if a legacy ResizeObserver entry arrives WITHOUT borderBoxSize (reporting 841 vs 883),
      // VirtualMessageList's listener $effect MUST stay untracked -> ZERO teardown/re-construct loop!
      const roBeforeLegacy = streamRoConstructs;
      const disBeforeLegacy = streamRoDisconnects;
      streamRoCallbacks[streamRoCallbacks.length - 1]?.([{
        target: streamElRef!,
        contentRect: { height: 841, width: 792 } as DOMRectReadOnly,
      }]);
      await flushRafFrames(10);
      expect(streamRoConstructs).toBe(roBeforeLegacy);
      expect(streamRoDisconnects).toBe(disBeforeLegacy);

      // Now verify steady-state idle window (3000ms): 0 rAF, 0 RO/MO churn, 0 setInterval, 0 RPC spam, 0 active infinite anim classes
      const rafAtSteady = rafCount;
      const roAtSteady = streamRoConstructs;
      const moAtSteady = moConstructs;
      const histAtSteady = historyCalls;
      await vi.advanceTimersByTimeAsync(3000);
      await flushRafFrames(10);

      expect(rafCount - rafAtSteady).toBe(0);
      expect(streamRoConstructs - roAtSteady).toBe(0);
      expect(moConstructs - moAtSteady).toBe(0);
      expect(historyCalls - histAtSteady).toBe(0);
      expect(setIntSpy).not.toHaveBeenCalled();

      // Zero active infinite animation classes on idle CompactChatView
      expect(view.container.querySelector('.is-voice-listening, .is-voice-speaking, .is-voice-transcribing, .is-recording, .is-transcribing')).toBeNull();
      expect(view.container.querySelector('.bf-proc-shimmer, .bf-anim-busy, .bf-anim-thinking')).toBeNull();

      // Real keyboard shrink (883 -> 546) MUST still snap pinned scroll container to bottom (BF-768/BF-793)
      const streamEl = screen.getByTestId('phone-chat-messages') as HTMLDivElement;
      streamEl.scrollTop = 3317;
      clientH = 546;
      contentH = 504;
      streamRoCallbacks[streamRoCallbacks.length - 1]?.([{
        target: streamEl,
        contentRect: { height: contentH, width: 792 } as DOMRectReadOnly,
        borderBoxSize: [{ blockSize: clientH, inlineSize: 792 } as ResizeObserverSize],
      }]);
      await flushRafFrames(5);
      expect(streamEl.scrollTop).toBe(4200 - 546);

      view.unmount();
      expect(streamRoDisconnects).toBe(1);
    } finally {
      vi.stubGlobal('ResizeObserver', origRO);
      vi.stubGlobal('MutationObserver', origMO);
      vi.stubGlobal('requestAnimationFrame', origRaf);
      vi.stubGlobal('cancelAnimationFrame', origCancelRaf);
    }
  });
});

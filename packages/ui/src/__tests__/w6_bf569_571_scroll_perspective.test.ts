import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { chatStore, type ConversationItem } from '../bindings/chat.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { routerStore } from '../bindings/router.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { workspaceStore, type BotItem, type ProjectItem } from '../bindings/workspace.svelte';
import ChatPane from '../components/chat/ChatPane.svelte';
import VirtualMessageList from '../components/chat/VirtualMessageList.svelte';
import {
  resolvePerspectiveSendTarget,
  shouldAlignMessageRight,
} from '../components/chat/bot_perspective';
import type { ChatTimelineMsg } from '../components/chat/chat_timeline_merge';
import {
  REPIN_DIST_PX,
  attachFlowContainerListeners,
  captureTopVisibleAnchor,
  restoreViewportAnchor,
} from '../components/chat/virtual_list_helper';
import { mockRpcTransport } from './test_harness';

function makeTimeline(count: number, convId = 1, prefix = 'm'): ChatTimelineMsg[] {
  return Array.from({ length: count }, (_, i) => ({
    id: i + 1,
    key: `${prefix}-${i + 1}`,
    convId,
    convSeq: i + 1,
    senderRole: i % 2 === 0 ? 'user' : 'assistant',
    senderName: i % 2 === 0 ? '我' : 'Bot',
    content: `消息内容 ${i + 1}`,
    status: 'SENT',
    createdAtMs: 1000 + i * 10,
  }));
}

function makeProject(id: number, name: string, managerBotId: number): ProjectItem {
  return {
    id, projUid: `proj-${id}`, name, description: '', workspacePath: `/repo/${id}`,
    archived: false, managerBotId, stages: [], homeModulesOrder: [],
  };
}

function makeBot(id: number, projId: number, name: string, isManager: boolean, dmConvId: number): BotItem {
  return {
    id, projId, groupId: null, name, role: isManager ? '主控' : '研发',
    vendor: 'claude', model: 'claude-sonnet', reasoningTier: 'medium', permMode: 'default',
    isManager, dmConvId, sortOrder: id, hidden: false, pinned: false,
    handoffSummary: '', execDeviceId: 'dev_local', bindEpoch: 1, extraDirs: [],
  };
}

describe('W6 BF-569: single scroll-pin state machine (desktop)', () => {
  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
  });

  it('TC-W6-569-L1-01 (BF-623 S-2/S-4): 0ms zero-threshold upward unpin (wheel/touch/key) and <=1px anchor pinning', () => {
    expect(REPIN_DIST_PX).toBe(16);

    const div = document.createElement('div');
    let unpins = 0;
    const detach = attachFlowContainerListeners(div, {
      onViewportHeight: () => {},
      onImmediateUnpin: () => { unpins += 1; },
    });
    // Single 1px upward wheel immediately unpins (0ms, 0px threshold)
    div.dispatchEvent(new WheelEvent('wheel', { deltaY: -1 }));
    expect(unpins).toBe(1);
    // Downward wheel never triggers unpin
    div.dispatchEvent(new WheelEvent('wheel', { deltaY: 20 }));
    expect(unpins).toBe(1);
    // Keyboard PageUp / ArrowUp / Home immediately unpin
    div.dispatchEvent(new KeyboardEvent('keydown', { key: 'PageUp' }));
    div.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowUp' }));
    div.dispatchEvent(new KeyboardEvent('keydown', { key: 'Home' }));
    expect(unpins).toBe(4);
    detach();

    // Anchor capture & restore compensates DOM growth within <= 1px
    const box = document.createElement('div');
    box.scrollTop = 400;
    let shiftY = 0;
    box.getBoundingClientRect = () =>
      ({ top: 100, bottom: 700, height: 600, left: 0, right: 800, width: 800, x: 0, y: 100, toJSON: () => ({}) });
    const row = document.createElement('div');
    row.setAttribute('data-msg-key', 'msg:42');
    row.getBoundingClientRect = () =>
      ({ top: 140 + shiftY, bottom: 260 + shiftY, height: 120, left: 0, right: 800, width: 800, x: 0, y: 140 + shiftY, toJSON: () => ({}) });
    box.appendChild(row);
    const anchor = captureTopVisibleAnchor(box);
    expect(anchor).toEqual({ msgKey: 'msg:42', topOffsetPx: 40 });
    shiftY = 250; // history prepended above
    restoreViewportAnchor(box, anchor!);
    expect(box.scrollTop).toBe(650);
  });

  it('TC-W6-569-L1-02: listKey change resets PINNED in single continuous flow even when >60 items', async () => {
    const items = makeTimeline(80, 1);
    const view = render(VirtualMessageList, { items, listKey: 'dialog:10:1', viewportHeight: 600 });
    const listEl = view.container.querySelector('.bf-virtual-list') as HTMLDivElement;
    const comp = view.component as unknown as { isPinned: () => boolean };
    expect(listEl.getAttribute('data-layout')).toBe('flow');
    // Old expectation: mounted all 80 rows; Phase-2 windowed virtualization caps mounted DOM rows to <=25.
    expect(view.container.querySelectorAll('.bf-flow-row').length).toBeLessThanOrEqual(25);
    expect(view.container.querySelectorAll('.bf-flow-row').length).toBeGreaterThan(0);

    await fireEvent.wheel(listEl, { deltaY: -4 });
    expect(comp.isPinned()).toBe(false);

    await view.rerender({ items: [...items], listKey: 'bot:10:1', viewportHeight: 600 });
    await tick();
    expect(comp.isPinned()).toBe(true);
    expect(listEl.getAttribute('data-layout')).toBe('flow');
    view.unmount();
  });

  it('TC-W6-569-L1-04: triggerLoadMoreTop ignores PINNED scrollTop<=24 and stays in single flow layout across 55 -> 75 prepend', async () => {
    vi.useFakeTimers();
    try {
      let currentItems = makeTimeline(55, 3, 'cur');
      let loadCalls = 0;
      const view = render(VirtualMessageList, {
        items: currentItems,
        listKey: 'dialog:3:3',
        viewportHeight: 600,
        hasMoreTop: true,
        onLoadMoreTop: async () => {
          loadCalls += 1;
          const older = makeTimeline(20, 3, 'old');
          currentItems = [...older, ...currentItems];
          await view.rerender({ items: currentItems, listKey: 'dialog:3:3', viewportHeight: 600, hasMoreTop: true });
          return 20;
        },
      });
      const listEl = view.container.querySelector('.bf-virtual-list') as HTMLDivElement;
      Object.defineProperty(listEl, 'clientHeight', { value: 600, configurable: true });
      Object.defineProperty(listEl, 'scrollHeight', { value: 1800, configurable: true });

      // While PINNED, scrollTop <= 24 must NOT trigger loadMoreTop
      listEl.scrollTop = 0;
      await fireEvent.scroll(listEl);
      vi.advanceTimersByTime(200);
      expect(loadCalls).toBe(0);

      // User unpins at 0ms and scrolls to top -> triggers loadMoreTop staying in flow layout
      await fireEvent.wheel(listEl, { deltaY: -4 });
      listEl.scrollTop = 10;
      await fireEvent.scroll(listEl);
      await vi.advanceTimersByTimeAsync(150);
      await tick();
      expect(loadCalls).toBe(1);
      expect(listEl.getAttribute('data-layout')).toBe('flow');
      // Old expectation: mounted all 75 rows; Phase-2 windowed virtualization caps mounted DOM rows to <=25.
      expect(view.container.querySelectorAll('.bf-flow-row').length).toBeLessThanOrEqual(25);
      expect(view.container.querySelectorAll('.bf-flow-row').length).toBeGreaterThan(0);
      view.unmount();
    } finally {
      vi.useRealTimers();
    }
  });

  it('TC-W6-569-L1-05: viewport shrink while PINNED snaps to bottom immediately', async () => {
    vi.useFakeTimers();
    const observers: Array<{ target: Element | null; cb: (entries: Array<{ contentRect: { height: number } }>) => void }> = [];
    const origRO = globalThis.ResizeObserver;
    class MockResizeObserver {
      entry: { target: Element | null; cb: (entries: Array<{ contentRect: { height: number } }>) => void };
      constructor(cb: (entries: Array<{ contentRect: { height: number } }>) => void) {
        this.entry = { target: null, cb };
        observers.push(this.entry);
      }
      observe(el: Element): void { this.entry.target = el; }
      disconnect(): void {}
    }
    vi.stubGlobal('ResizeObserver', MockResizeObserver);
    try {
      const items = makeTimeline(80, 4);
      const view = render(VirtualMessageList, { items, listKey: 'dialog:4:4', viewportHeight: 600 });
      const listEl = view.container.querySelector('.bf-virtual-list') as HTMLDivElement;
      Object.defineProperty(listEl, 'scrollHeight', { value: 4000, configurable: true });
      let curClientH = 600;
      Object.defineProperty(listEl, 'clientHeight', { get: () => curClientH, configurable: true });
      const comp = view.component as unknown as { scrollToBottom: () => void };
      comp.scrollToBottom();
      expect(listEl.scrollTop).toBe(3400);

      curClientH = 480;
      const containerObs = observers.find((o) => o.target === listEl);
      expect(containerObs).toBeTruthy();
      containerObs!.cb([{ contentRect: { height: 480 } }]);
      await vi.advanceTimersByTimeAsync(32);
      await tick();
      expect(listEl.scrollTop).toBe(3520);
      view.unmount();
    } finally {
      vi.stubGlobal('ResizeObserver', origRO);
      vi.useRealTimers();
    }
  });
});

describe('W6 BF-571: desktop 3-perspective alignment, impersonation RPC & bot-view send target', () => {
  beforeEach(() => {
    cleanup();
    draftsStore.clearAll();
    streamStore.byConv = {};
    presenceStore.byBot = {};
    workspaceStore.projects = [makeProject(1, 'Proj1', 101)];
    workspaceStore.bots = [
      makeBot(101, 1, '总控', true, 1001),
      makeBot(102, 1, '研发', false, 1002),
    ];
    const dmHuman: ConversationItem = {
      id: 1001, projId: 1, title: '总控', kind: 'dm_human', isGroup: false, dissolved: false, memberBotIds: [101],
    };
    const dmBot: ConversationItem = {
      id: 2001, projId: 1, title: '总控 ↔ 研发', kind: 'dm_bot', isGroup: false, dissolved: false, memberBotIds: [101, 102],
    };
    chatStore.conversations = [dmHuman, dmBot];
    chatStore.messagesByConv = {
      1001: [{
        id: 1, convId: 1001, convSeq: 1, senderRole: 'user', senderName: '我',
        content: '用户消息', status: 'SENT', createdAtMs: 1000,
      }],
      2001: [{
        id: 2, convId: 2001, convSeq: 1, senderRole: 'assistant', senderBotId: 101, senderName: '总控',
        content: '派发任务给研发', status: 'SENT', createdAtMs: 1100,
      }, {
        id: 3, convId: 2001, convSeq: 2, senderRole: 'assistant', senderBotId: 102, senderName: '研发',
        content: '收到任务', status: 'SENT', createdAtMs: 1200,
      }],
    };
    routerStore.projId = 1;
    routerStore.convId = 1001;
    routerStore.selectedBotId = 101;
  });

  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
  });

  it('TC-W6-571-L1-05: 3 perspectives align bubbles accurately and session/bot impersonation sends sender_type=bot + sender_bot_id', async () => {
    const sentRpcCalls: Array<{ method: string; params: Record<string, unknown> }> = [];
    const decoder = new TextDecoder();
    mockRpcTransport(async (req) => {
      const parsedBody = req.bodyBytes.byteLength > 0
        ? (JSON.parse(decoder.decode(req.bodyBytes)) as { params?: Record<string, unknown> })
        : {};
      const params = parsedBody.params ?? {};
      if (req.method === 'chat.msg.send') {
        sentRpcCalls.push({ method: req.method, params });
        return { ok: true, result: { msg_id: 99, conv_seq: 3 } };
      }
      if (req.method === 'chat.msg.history') {
        const cid = Number(params.conv_id ?? 0);
        return { ok: true, result: { items: chatStore.messagesByConv[cid] ?? [] } };
      }
      return { ok: true, result: { items: [] } };
    });

    const mgr = workspaceStore.getBot(101)!;
    const dmBot = chatStore.getConversation(2001)!;

    // Alignment unit assertions
    expect(shouldAlignMessageRight({ senderRole: 'assistant', senderBotId: 101 }, { perspective: 'bot', perspectiveBotId: 101 })).toBe(true);
    expect(shouldAlignMessageRight({ senderRole: 'assistant', senderBotId: 102 }, { perspective: 'bot', perspectiveBotId: 101 })).toBe(false);
    expect(shouldAlignMessageRight({ senderRole: 'assistant', senderBotId: 101 }, { perspective: 'session', perspectiveBotId: 101, conv: dmBot })).toBe(true);

    // Send target resolution for dm_bot impersonation
    const target = resolvePerspectiveSendTarget({
      perspective: 'session', conv: dmBot, anchorBot: mgr, fallbackBot: mgr,
    });
    expect(target).toEqual({
      convId: 2001, targetBotId: 102, senderType: 'bot', senderBotId: 101, senderName: '总控',
    });

    // Mount ChatPane, switch to session(dm_bot), send message -> verify RPC carries sender_type='bot' & sender_bot_id=101
    const view = render(ChatPane, { projId: 1, convId: 1001 });
    await tick();

    // Open session switcher -> select dm_bot (2001)
    await fireEvent.click(screen.getByTestId('chat-conv-switcher-btn'));
    await tick();
    await fireEvent.click(screen.getByTestId('chat-conv-item-2001'));
    await tick();

    const textarea = screen.getByTestId('composer-textarea') as HTMLTextAreaElement;
    expect(textarea.placeholder).toContain('以 总控 身份发送到 研发');
    await fireEvent.input(textarea, { target: { value: '请立刻复测' } });
    await fireEvent.click(screen.getByTestId('composer-send-btn'));
    await tick();
    await Promise.resolve();

    expect(sentRpcCalls.length).toBe(1);
    expect(sentRpcCalls[0]!.params.conv_id).toBe(2001);
    expect(sentRpcCalls[0]!.params.sender_type).toBe('bot');
    expect(sentRpcCalls[0]!.params.sender_bot_id).toBe(101);

    // Switch to Bot view -> merges dm_human + dm_bot; BF-818 (Boss S1226-205043) removes cluttered bot-view-send-target pill cloud
    await fireEvent.click(screen.getByTestId('chat-perspective-bot'));
    await tick();
    expect(screen.queryByTestId('bot-view-send-target')).toBeNull();
    expect(view.container.textContent).toContain('用户消息');
    expect(view.container.textContent).toContain('收到任务');
    view.unmount();
  });
});

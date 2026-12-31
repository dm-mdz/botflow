// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { cleanup, render } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import * as appActions from '../app/app_actions';
import { chatStore } from '../bindings/chat.svelte';
import { readingAnchorStore } from '../bindings/reading_anchor';
import { workspaceStore, type BotItem, type ProjectItem } from '../bindings/workspace.svelte';
import type { ChatTimelineMsg } from '../components/chat/chat_timeline_merge';
import VirtualMessageList from '../components/chat/VirtualMessageList.svelte';
import {
  attachFlowResizePin,
  batchSnapPinnedToBottom,
  resolveFirstVisibleIndexAfterCommit,
} from '../components/chat/virtual_list_helper';
import {
  openCompactBotDmFast,
  resolveFastBotDmConvId,
} from '../app/compact_open_bot_dm';

const UI_SRC = path.resolve(__dirname, '..');
const readUi = (rel: string): string => fs.readFileSync(path.join(UI_SRC, rel), 'utf8');

function makeProject(id = 10): ProjectItem {
  return { id, name: `Project ${id}` } as unknown as ProjectItem;
}

function makeBot(id: number, projId: number, dmConvId?: number): BotItem {
  return {
    id,
    projId,
    name: `Bot ${id}`,
    roleName: 'Lead',
    isPrimary: true,
    dmConvId,
  } as unknown as BotItem;
}

function makeTimelineItems(count: number, convId = 1119): ChatTimelineMsg[] {
  return Array.from({ length: count }, (_, idx) => ({
    id: idx + 1,
    convId,
    convSeq: idx + 1,
    key: `msg:${idx + 1}`,
    senderRole: idx % 2 === 0 ? 'user' : 'assistant',
    senderName: idx % 2 === 0 ? 'Me' : 'Bot',
    content: `Message #${idx + 1}`,
    status: 'SENT',
    createdAtMs: 1_760_000_000_000 + idx * 1000,
    streaming: false,
  }));
}

describe('BF-1119: Android vivo + OHOS TaskBoard->Chat entry smoothness & Blink mount layout batching', () => {
  const prevConvs = [...chatStore.conversations];
  const prevBots = [...workspaceStore.bots];

  beforeEach(() => {
    readingAnchorStore.reset();
    chatStore.conversations = [];
    workspaceStore.bots = [];
  });

  afterEach(() => {
    cleanup();
    readingAnchorStore.reset();
    chatStore.conversations = [...prevConvs];
    workspaceStore.bots = [...prevBots];
    vi.restoreAllMocks();
  });

  it('compact_open_bot_dm fast path invokes onOpenChat synchronously without serial onSelectProject or openOrCreateBotConv waterfall', async () => {
    const proj = makeProject(11);
    const bot = makeBot(201, 11, 501);
    workspaceStore.bots = [bot];

    const onSelectProject = vi.fn();
    const onOpenChat = vi.fn();
    const openOrCreateSpy = vi.spyOn(appActions, 'openOrCreateBotConv');
    const loadConvsSpy = vi.spyOn(chatStore, 'loadConversations').mockResolvedValue([]);

    const origRaf = globalThis.requestAnimationFrame;
    const rafQueue: FrameRequestCallback[] = [];
    globalThis.requestAnimationFrame = vi.fn((cb: FrameRequestCallback) => {
      rafQueue.push(cb);
      return rafQueue.length;
    });

    try {
      expect(resolveFastBotDmConvId(proj.id, bot)).toBe(501);
      // Call WITHOUT awaiting: onOpenChat MUST fire synchronously before any microtask/RPC
      const p = openCompactBotDmFast({ proj, bot, onSelectProject, onOpenChat });
      expect(onOpenChat).toHaveBeenCalledTimes(1);
      expect(onOpenChat).toHaveBeenCalledWith(501, 11, 201);
      expect(onSelectProject).not.toHaveBeenCalled();
      expect(openOrCreateSpy).not.toHaveBeenCalled();
      // Conversation 501 is missing from chatStore -> deferred to next frame/microtask (0-block on first paint)
      expect(loadConvsSpy).not.toHaveBeenCalled();
      await p;
      expect(rafQueue.length).toBe(1);
      rafQueue.shift()?.(16);
      await Promise.resolve();
      expect(loadConvsSpy).toHaveBeenCalledTimes(1);
      expect(loadConvsSpy).toHaveBeenCalledWith(11);
    } finally {
      globalThis.requestAnimationFrame = origRaf;
    }
  });

  it('resolveFastBotDmConvId rejects dm_bot hints, falls back to slow path cleanly, and handles missing bot', async () => {
    const proj = makeProject(12);
    const botWithDmBot = makeBot(202, 12, 602);
    chatStore.conversations = [
      { id: 602, projId: 12, title: 'Internal', kind: 'dm_bot', isGroup: false, dissolved: false, pinned: false, memberBotIds: [202] },
    ];
    expect(resolveFastBotDmConvId(12, botWithDmBot)).toBe(0);

    const onSelectProject = vi.fn();
    const onOpenChat = vi.fn();
    const openOrCreateSpy = vi.spyOn(appActions, 'openOrCreateBotConv').mockResolvedValue(777);

    await openCompactBotDmFast({ proj, bot: botWithDmBot, onSelectProject, onOpenChat });
    expect(onSelectProject).toHaveBeenCalledWith(12);
    expect(openOrCreateSpy).toHaveBeenCalledWith(12, botWithDmBot);
    expect(onOpenChat).toHaveBeenCalledWith(777, 12, 202);

    onSelectProject.mockClear();
    onOpenChat.mockClear();
    await openCompactBotDmFast({ proj, bot: undefined, onSelectProject, onOpenChat });
    expect(onSelectProject).toHaveBeenCalledWith(12);
    expect(onOpenChat).not.toHaveBeenCalled();
  });

  it('QA R1 P1-2: openReqSeq prevents stale in-flight slow-path BotA from clobbering rapid-tapped BotB (fast & slow)', async () => {
    const projA = makeProject(21);
    const projB = makeProject(22);
    const botA = makeBot(301, 21, 0);
    const botBFast = makeBot(302, 22, 802);
    const botBSlow = makeBot(303, 22, 0);

    let resolveA!: (cid: number) => void;
    let resolveBSlow!: (cid: number) => void;
    vi.spyOn(appActions, 'openOrCreateBotConv').mockImplementation((_projId, bot) => {
      if (bot.id === botA.id) return new Promise<number>((r) => { resolveA = r; });
      return new Promise<number>((r) => { resolveBSlow = r; });
    });

    // Case 1: Rapid tap BotA (slow pending) -> BotB (fast path) -> BotA resolves late (MUST NOT clobber BotB)
    const onSelectProject = vi.fn();
    const onOpenChat = vi.fn();
    chatStore.conversations = [
      { id: 802, projId: 22, title: 'Bot B', kind: 'dm_human', isGroup: false, dissolved: false, pinned: false, memberBotIds: [302] },
    ];
    const pA1 = openCompactBotDmFast({ proj: projA, bot: botA, onSelectProject, onOpenChat });
    const pBFast = openCompactBotDmFast({ proj: projB, bot: botBFast, onSelectProject, onOpenChat });
    expect(onOpenChat).toHaveBeenCalledTimes(1);
    expect(onOpenChat).toHaveBeenCalledWith(802, 22, 302);
    resolveA(701);
    await Promise.all([pA1, pBFast]);
    expect(onOpenChat).toHaveBeenCalledTimes(1);
    expect(onOpenChat).not.toHaveBeenCalledWith(701, 21, 301);

    // Case 2: Rapid tap BotA (slow pending) -> BotB (slow pending) -> BotB resolves, then BotA resolves late
    onSelectProject.mockClear();
    onOpenChat.mockClear();
    const pA2 = openCompactBotDmFast({ proj: projA, bot: botA, onSelectProject, onOpenChat });
    const pBSlow = openCompactBotDmFast({ proj: projB, bot: botBSlow, onSelectProject, onOpenChat });
    resolveBSlow(803);
    await pBSlow;
    resolveA(702);
    await pA2;
    expect(onOpenChat).toHaveBeenCalledTimes(1);
    expect(onOpenChat).toHaveBeenCalledWith(803, 22, 303);
  });

  it('QA R1 P1-2: resolveFastBotDmConvId enforces isStrictDmHumanConv (rejects wrong-project, wrong-bot, group, dissolved)', () => {
    const bot = makeBot(401, 30, 901);
    chatStore.conversations = [
      // Wrong project (projId=99 != 30)
      { id: 901, projId: 99, title: 'Other Proj', kind: 'dm_human', isGroup: false, dissolved: false, pinned: false, memberBotIds: [401] },
      // Wrong member bot (memberBotIds=[999] != 401)
      { id: 902, projId: 30, title: 'Other Bot', kind: 'dm_human', isGroup: false, dissolved: false, pinned: false, memberBotIds: [999] },
      // Group conversation
      { id: 903, projId: 30, title: 'Group', kind: 'named_group', isGroup: true, dissolved: false, pinned: false, memberBotIds: [401] },
      // Dissolved conversation
      { id: 904, projId: 30, title: 'Dissolved', kind: 'dm_human', isGroup: false, dissolved: true, pinned: false, memberBotIds: [401] },
      // Valid strict dm_human for proj 30 & bot 401
      { id: 905, projId: 30, title: 'Valid DM', kind: 'dm_human', isGroup: false, dissolved: false, pinned: false, memberBotIds: [401] },
    ];
    expect(resolveFastBotDmConvId(30, makeBot(401, 30, 901))).toBe(905); // falls through wrong-proj 901, finds existing valid 905 via findExistingBotConvId
    // Remove valid 905 to test bot.dmConvId fallback strictness directly:
    chatStore.conversations = chatStore.conversations.filter((c) => c.id !== 905);
    expect(resolveFastBotDmConvId(30, bot)).toBe(0);
    expect(resolveFastBotDmConvId(30, makeBot(401, 30, 902))).toBe(0);
    expect(resolveFastBotDmConvId(30, makeBot(401, 30, 903))).toBe(0);
    expect(resolveFastBotDmConvId(30, makeBot(401, 30, 904))).toBe(0);
    // Re-add valid 905 -> accepted
    chatStore.conversations = [
      { id: 905, projId: 30, title: 'Valid DM', kind: 'dm_human', isGroup: false, dissolved: false, pinned: false, memberBotIds: [401] },
    ];
    expect(resolveFastBotDmConvId(30, makeBot(401, 30, 905))).toBe(905);
  });

  it('batchSnapPinnedToBottom batches all DOM reads before single scrollTop write and emits 0 post-write layout reads', () => {
    const el = document.createElement('div');
    const ops: string[] = [];
    let top = 0;
    Object.defineProperty(el, 'scrollHeight', { configurable: true, get: () => { ops.push('read:scrollHeight'); return 2400; } });
    Object.defineProperty(el, 'clientHeight', { configurable: true, get: () => { ops.push('read:clientHeight'); return 600; } });
    Object.defineProperty(el, 'scrollTop', {
      configurable: true,
      get: () => { ops.push('read:scrollTop'); return top; },
      set: (v: number) => { ops.push('write:scrollTop'); top = v; },
    });

    const res = batchSnapPinnedToBottom(el, (sh, ch) => Math.max(0, sh - ch));
    expect(res).toEqual({ moved: true, prevTop: 0, nextTop: 1800, targetTop: 1800 });
    expect(top).toBe(1800);
    // Strict Read-Then-Write batching: 0 reads after write:scrollTop
    expect(ops).toEqual(['read:scrollHeight', 'read:clientHeight', 'read:scrollTop', 'write:scrollTop']);
  });

  it('VirtualMessageList initial pinned mount performs 0 row offsetTop scans and 0 double scrollHeight reads', async () => {
    const items = makeTimelineItems(18, 1119);
    const offsetTopReads: number[] = [];
    const origOffsetTop = Object.getOwnPropertyDescriptor(HTMLElement.prototype, 'offsetTop');
    Object.defineProperty(HTMLElement.prototype, 'offsetTop', {
      configurable: true,
      get() {
        if ((this as HTMLElement).hasAttribute?.('data-msg-index')) offsetTopReads.push(1);
        return 0;
      },
    });

    try {
      const view = render(VirtualMessageList, {
        props: {
          convId: 1119,
          listKey: 'conv:1119',
          viewportHeight: 600,
          containerTestId: 'bf1119-vlist',
          items,
        },
      });
      await tick();

      const el = view.getByTestId('bf1119-vlist') as HTMLDivElement;
      expect(el.getAttribute('data-pinned')).toBe('true');
      // Zero O(N) offsetTop DOM scans on initial pinned mount
      expect(offsetTopReads.length).toBe(0);
      expect(resolveFirstVisibleIndexAfterCommit({
        pinned: true,
        items,
        heightCache: new Map(),
        flowEl: el.querySelector('.bf-flow-list') as HTMLElement,
        scrollTop: 1200,
        winStart: 0,
      })).toBe(17);
      expect(offsetTopReads.length).toBe(0);

      // Re-snapping while pinned reads scrollHeight at most once (zero recomputeFarFromBottom double read)
      let scrollHeightReads = 0;
      let scrollTopVal = 0;
      Object.defineProperty(el, 'scrollHeight', { configurable: true, get: () => { scrollHeightReads += 1; return 2200; } });
      Object.defineProperty(el, 'clientHeight', { configurable: true, get: () => 600 });
      Object.defineProperty(el, 'scrollTop', {
        configurable: true,
        get: () => scrollTopVal,
        set: (v: number) => { scrollTopVal = v; },
      });
      view.component.scrollToBottom();
      expect(scrollTopVal).toBe(1600);
      expect(scrollHeightReads).toBe(1);
    } finally {
      if (origOffsetTop) Object.defineProperty(HTMLElement.prototype, 'offsetTop', origOffsetTop);
    }
  });

  it('attachFlowResizePin deduplicates identical-height ResizeObserver fires and coalesces same-frame pinned bursts', () => {
    const origRO = globalThis.ResizeObserver;
    const origRaf = globalThis.requestAnimationFrame;
    const origCancelRaf = globalThis.cancelAnimationFrame;
    let roCb: ResizeObserverCallback | null = null;
    const rafQueue: FrameRequestCallback[] = [];

    class MockRO {
      constructor(cb: ResizeObserverCallback) { roCb = cb; }
      observe(): void {}
      unobserve(): void {}
      disconnect(): void {}
    }
    globalThis.ResizeObserver = MockRO as unknown as typeof ResizeObserver;
    globalThis.requestAnimationFrame = vi.fn((cb: FrameRequestCallback) => {
      rafQueue.push(cb);
      return rafQueue.length;
    });
    globalThis.cancelAnimationFrame = vi.fn();

    try {
      const flow = document.createElement('div');
      const onResize = vi.fn();
      const detach = attachFlowResizePin(flow, onResize, { shouldCoalesceFrame: () => true });
      // 3 rapid height changes + 2 duplicate-height fires in same frame -> 1 single coalesced callback
      roCb!([{ contentRect: { height: 600 } } as ResizeObserverEntry], {} as ResizeObserver);
      roCb!([{ contentRect: { height: 600 } } as ResizeObserverEntry], {} as ResizeObserver);
      roCb!([{ contentRect: { height: 900 } } as ResizeObserverEntry], {} as ResizeObserver);
      roCb!([{ contentRect: { height: 1200 } } as ResizeObserverEntry], {} as ResizeObserver);
      roCb!([{ contentRect: { height: 1200 } } as ResizeObserverEntry], {} as ResizeObserver);
      expect(onResize).toHaveBeenCalledTimes(0);
      expect(rafQueue.length).toBe(1);
      rafQueue.shift()?.(16);
      expect(onResize).toHaveBeenCalledTimes(1);

      // Identical height after flush -> 0 extra rAF / 0 extra callback
      roCb!([{ contentRect: { height: 1200 } } as ResizeObserverEntry], {} as ResizeObserver);
      expect(rafQueue.length).toBe(0);
      expect(onResize).toHaveBeenCalledTimes(1);
      detach();
    } finally {
      globalThis.ResizeObserver = origRO;
      globalThis.requestAnimationFrame = origRaf;
      globalThis.cancelAnimationFrame = origCancelRaf;
    }
  });

  it('enforces VirtualMessageList.svelte <= 398L hard cap and Blink/ArkWeb row containment without blur downgrade', () => {
    const vlistSrc = readUi('components/chat/VirtualMessageList.svelte');
    const lineCount = vlistSrc.split(/\r?\n/).length;
    expect(lineCount).toBeLessThanOrEqual(398);

    const css = readUi('components/chat/virtual_message_list.css');
    expect(css).toMatch(/html\[data-host-platform='android'\]\s+\.bf-flow-row,[\s\S]*html\[data-host-platform='harmonyos'\]\s+\.bf-flow-row\s*\{[^}]*contain:\s*layout style;/s);
    expect(css).not.toContain('backdrop-filter: none');
  });
});

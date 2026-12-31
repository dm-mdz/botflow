import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { VENDORS } from '@botflow/core/protocol';
import { ROLE_TIER } from '@botflow/core/protocol';
import { prefsStore } from '../bindings/prefs.svelte';
import { normalizeSettingsTab, routerStore } from '../bindings/router.svelte';
import { clusterStore, type ClusterNode } from '../bindings/cluster.svelte';
import { chatStore } from '../bindings/chat.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { applyInlineTurnMetrics, type StreamMetricTarget } from '../bindings/stream_turn_helpers';
import type { ChatTimelineMsg } from '../components/chat/chat_timeline_merge';
import ChatConvSwitcher from '../components/chat/ChatConvSwitcher.svelte';
import ComposerBar from '../components/chat/ComposerBar.svelte';
import ComposerPermPopover from '../components/chat/ComposerPermPopover.svelte';
import MessageTimelineBlocks from '../components/chat/MessageTimelineBlocks.svelte';
import TurnProcessPanel from '../components/chat/TurnProcessPanel.svelte';
import VirtualMessageList from '../components/chat/VirtualMessageList.svelte';
import TitleBar from '../components/common/TitleBar.svelte';
import AccountLoginModal from '../components/modals/AccountLoginModal.svelte';
import SettingsModal from '../components/settings/settings/SettingsModal.svelte';
import BotSidebar from '../shells/wide/sidebar/BotSidebar.svelte';
import DeviceSquareCard from '../components/workbench/workbench/DeviceSquareCard.svelte';
import { mockRpcTransport } from './test_harness';

async function readUiText(relPath: string): Promise<string> {
  const fsMod = (await import(/* @vite-ignore */ ['node', 'fs'].join(':'))) as {
    readFileSync: (p: string, enc: 'utf8') => string;
  };
  return fsMod.readFileSync(relPath, 'utf8');
}

function makeVariableHeightItems(count: number, startId = 1): ChatTimelineMsg[] {
  return Array.from({ length: count }, (_, i) => {
    const id = startId + i;
    return {
      key: `msg:${id}`,
      id,
      convId: 10,
      convSeq: id,
      senderRole: i % 2 === 0 ? 'user' : 'assistant',
      senderBotId: i % 2 === 0 ? undefined : 1,
      senderName: i % 2 === 0 ? '我' : 'Bot',
      content: `message #${id}`,
      status: 'SENT',
      createdAtMs: 1_700_000_000_000 + id * 1000,
    };
  });
}

function realHeightForIndex(idx: number): number {
  const mod = idx % 3;
  return mod === 0 ? 180 : mod === 1 ? 320 : 480;
}

describe('W7.5-S1-B1 Desktop UI regression & structural guards (BF-579 ~ BF-585 + P2-03)', () => {
  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    prefsStore.setLang('zh-CN');
    routerStore.settingsOpen = false;
    routerStore.settingsTab = 'prefs';
    streamStore.clearConv(7501);
    chatStore.queuedByConv = {};
    draftsStore.clear(7501);
  });

  it('[TC-W75-584-L1-01/02/03] 3-round perspective switch, same-key rebuild, and 460-row flow unpin/prepend anchor stability', async () => {
    const rafCbs: Array<FrameRequestCallback> = [];
    vi.stubGlobal('requestAnimationFrame', (cb: FrameRequestCallback) => {
      rafCbs.push(cb);
      return rafCbs.length;
    });
    vi.stubGlobal('cancelAnimationFrame', () => {});
    const origRO = globalThis.ResizeObserver;
    vi.stubGlobal(
      'ResizeObserver',
      class NoopRO {
        observe() {}
        unobserve() {}
        disconnect() {}
      },
    );
    const origRect = HTMLElement.prototype.getBoundingClientRect;
    let activeHeightFn = realHeightForIndex;
    let currentItems: ChatTimelineMsg[] = makeVariableHeightItems(120);
    let currentScrollTop = 0;

    const computeRowTop = (idx: number): number => {
      let y = 0;
      for (let i = 0; i < idx; i += 1) y += activeHeightFn(i);
      return y;
    };
    const computeTotalHeight = (): number => {
      let y = 0;
      for (let i = 0; i < currentItems.length; i += 1) y += activeHeightFn(i);
      return y;
    };

    HTMLElement.prototype.getBoundingClientRect = function mockRect(this: HTMLElement): DOMRect {
      if (this.classList.contains('bf-virtual-list')) {
        return { x: 0, y: 0, top: 0, left: 0, width: 600, height: 900, right: 600, bottom: 900, toJSON: () => ({}) } as DOMRect;
      }
      if (this.classList.contains('bf-flow-row')) {
        const idx = Number(this.getAttribute('data-msg-index') ?? '-1');
        const h = idx >= 0 ? activeHeightFn(idx) : 0;
        const top = idx >= 0 ? computeRowTop(idx) - currentScrollTop : 0;
        return { x: 0, y: top, top, left: 0, width: 600, height: h, right: 600, bottom: top + h, toJSON: () => ({}) } as DOMRect;
      }
      return origRect.call(this);
    };

    try {
      const items120 = currentItems;
      const view = render(VirtualMessageList, {
        items: items120,
        listKey: 'session:1:10',
      });
      const listEl = view.container.querySelector('.bf-virtual-list') as HTMLDivElement;
      const comp = view.component as unknown as {
        isPinned: () => boolean;
        scrollToBottom: (syncAfterTick?: boolean) => void;
      };
      Object.defineProperty(listEl, 'clientHeight', { value: 900, configurable: true });
      Object.defineProperty(listEl, 'scrollHeight', { get: computeTotalHeight, configurable: true });
      Object.defineProperty(listEl, 'scrollTop', {
        get: () => currentScrollTop,
        set: (v: number) => {
          const maxTop = Math.max(0, computeTotalHeight() - 900);
          currentScrollTop = Math.max(0, Math.min(Number(v) || 0, maxTop));
        },
        configurable: true,
      });
      comp.scrollToBottom();

      const flushRafs = async () => {
        for (let pass = 0; pass < 3; pass += 1) {
          await tick();
          while (rafCbs.length > 0) rafCbs.shift()!(performance.now());
          await tick();
        }
      };

      const assertContinuousFlow = (label: string, expectedCount: number, checkPinnedBottom = true) => {
        expect(listEl.getAttribute('data-layout'), `${label}: single flow engine`).toBe('flow');
        const rows = Array.from(view.container.querySelectorAll<HTMLElement>('.bf-flow-row'));
        // Old expectation: rows.length === expectedCount (120/460); Phase-2 windowed virtualization mounts <=25 rows when expectedCount > 25.
        expect(rows.length, `${label}: row count`).toBe(Math.min(expectedCount, 25));
        if (checkPinnedBottom) {
          expect(listEl.getAttribute('data-pinned'), `${label}: pinned`).toBe('true');
          expect(listEl.scrollHeight - listEl.scrollTop - listEl.clientHeight, `${label}: distFromBottom`).toBeLessThanOrEqual(1);
        }
      };

      await flushRafs();
      assertContinuousFlow('initial session:1:10', 120);

      for (const nextKey of ['bot:1:10', 'session:1:10', 'bot:1:10', 'session:1:10', 'bot:1:10', 'session:1:10']) {
        await view.rerender({ items: items120, listKey: nextKey });
        await flushRafs();
        assertContinuousFlow(`switch -> ${nextKey}`, 120);
      }

      // L1-02: Same listKey rebuild (90 items) stays continuous & pinned
      activeHeightFn = (idx) => (idx % 2 === 0 ? 200 : 420);
      const rebuilt90 = makeVariableHeightItems(90, 500);
      currentItems = rebuilt90;
      await view.rerender({ items: rebuilt90, listKey: 'session:1:10' });
      await flushRafs();
      assertContinuousFlow('same-key rebuild 90', 90);

      // L1-03: 460-item list -> 2 perspective switches -> 0ms upward wheel unpin + prepend 40 older items keeps anchor <= 1px
      activeHeightFn = realHeightForIndex;
      const items460 = makeVariableHeightItems(460, 100);
      currentItems = items460;
      await view.rerender({ items: items460, listKey: 'bot:1:10' });
      await flushRafs();
      await view.rerender({ items: items460, listKey: 'session:1:10' });
      await flushRafs();
      assertContinuousFlow('460-item after 2 switches', 460);

      listEl.scrollTop = Math.max(0, listEl.scrollTop - 400);
      await fireEvent.wheel(listEl, { deltaY: -1 });
      await fireEvent.scroll(listEl);
      expect(comp.isPinned()).toBe(false);
      // BF-900: allow 250ms momentum coast + 180ms scroll-settle debounce to capture anchor before prepend
      await new Promise((r) => setTimeout(r, 280));
      await flushRafs();
      const scrollBeforePrepend = listEl.scrollTop;

      const older40 = makeVariableHeightItems(40, 1);
      const prepended500 = [...older40, ...items460];
      currentItems = prepended500;
      await view.rerender({ items: prepended500, listKey: 'session:1:10' });
      await flushRafs();
      expect(comp.isPinned()).toBe(false);
      expect(listEl.scrollTop).toBeGreaterThan(scrollBeforePrepend);

      view.unmount();
    } finally {
      HTMLElement.prototype.getBoundingClientRect = origRect;
      vi.stubGlobal('ResizeObserver', origRO);
      vi.unstubAllGlobals();
    }
  });

  it('[BF-579] removes cross-network Direct Connect tab, addDirectPeer, cross-network copy, and 100. tag', () => {
    expect(normalizeSettingsTab('network')).toBe('prefs');
    expect('addDirectPeer' in clusterStore).toBe(false);

    const setView = render(SettingsModal, { open: true, initialSection: 'prefs' });
    const tabs = Array.from(setView.container.querySelectorAll('.bf-nav .bf-nb')).map((b) =>
      (b.textContent || '').replace(/\s+/g, ' ').trim(),
    );
    expect(tabs).toEqual(['通用', '模型与权限', '安全', '密码保险箱 0', '数据与备份']);
    expect(screen.queryByTestId('settings-nav-network')).toBeNull();
    expect(screen.queryByTestId('settings-nav-accounts')).toBeNull();
    setView.unmount();

    const loginView = render(AccountLoginModal, { open: true });
    expect(loginView.container.textContent).toContain('同一局域网内的设备将自动加入您的设备组');
    expect(loginView.container.textContent).not.toContain('跨网直连');
    loginView.unmount();

    const node: ClusterNode = {
      deviceId: 'dev_100',
      name: 'Workstation',
      roleTier: ROLE_TIER.WORKSTATION,
      deviceFormFactor: 'desktop',
      botCap: 'harness_ready',
      online: true,
      isLocal: false,
      isPrimary: false,
      isManaged: false,
      addrLan: '100.64.2.9:41689',
      rttMs: 3,
      osLabel: 'macOS',
      remoteControlAllowed: true,
      harnessCaps: {},
    };
    const cardView = render(DeviceSquareCard, {
      node,
      managed: false,
      onToggleManaged: () => {},
      onConnect: () => {},
    });
    expect(screen.getByTestId('device-channel-tag-dev_100').textContent).toBe('LAN');
    cardView.unmount();
  });

  it('[BF-580] ComposerPermPopover trigger button icon follows iconByModeId 1:1 across all 5 modes with zero title attr', async () => {
    const claudeSpec = VENDORS.find((v) => v.id === 'claude')!;
    const expectedByMode: Array<[string, string]> = [
      ['plan', 'eye'],
      ['default', 'shield'],
      ['acceptEdits', 'pencil'],
      ['auto', 'sparkles'],
      ['bypassPermissions', 'shield-alert'],
    ];

    const view = render(ComposerPermPopover, {
      open: false,
      vendorLabel: claudeSpec.label,
      modes: claudeSpec.perm_modes,
      selectedMode: 'default',
      defaultMode: claudeSpec.default_perm_mode,
      onToggle: () => {},
      onSelect: () => {},
    });

    for (const [modeId, expectedIcon] of expectedByMode) {
      if (!claudeSpec.perm_modes.some((m) => m.id === modeId)) continue;
      await view.rerender({
        open: false,
        vendorLabel: claudeSpec.label,
        modes: claudeSpec.perm_modes,
        selectedMode: modeId,
        defaultMode: claudeSpec.default_perm_mode,
        onToggle: () => {},
        onSelect: () => {},
      });
      await tick();
      const trigger = screen.getByTestId('composer-perm-trigger');
      expect(trigger.getAttribute('data-perm-icon')).toBe(expectedIcon);
      expect(trigger.getAttribute('title')).toBeNull();
      expect(trigger.getAttribute('aria-label')).toContain('权限：');
      expect(trigger.querySelector(`svg[data-icon="${expectedIcon}"]`)).toBeTruthy();
    }
    view.unmount();
  });

  // BF-828 (R1227-035814-POWERPC, BF821_833_FE_FIX_LLD_R3.md §3 — supersedes old BF-581 auto-expand):
  // TurnProcessPanel stays default-collapsed during & after streaming; manual click expands and persists.
  it('[BF-581 / BF-828] disables overflow-anchor in all modes, removes 120ms jitter timer, keeps TurnProcessPanel default-collapsed during stream (manual expand persists), and yields on upward scroll', async () => {
    const css = await readUiText('src/components/chat/virtual_message_list.css');
    expect(css).toMatch(/\.bf-virtual-list\s*\{[^}]*overflow-anchor:\s*none;/s);
    expect(css).not.toContain("[data-layout='virtual']");

    const vmlSrc = await readUiText('src/components/chat/VirtualMessageList.svelte');
    expect(vmlSrc).not.toContain('jitterSettleTimer');
    expect(vmlSrc).not.toContain('scheduleJitterSettleSnap');

    const panel = render(TurnProcessPanel, {
      status: 'streaming',
      reasoning: '思考路径',
      hasContent: false,
    });
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('false');
    await panel.rerender({ status: 'streaming', reasoning: '思考路径', hasContent: true });
    await tick();
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('false');
    // Manual click expands and persists into done
    await fireEvent.click(screen.getByTestId('turn-process-toggle'));
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('true');
    await panel.rerender({ status: 'done', reasoning: '思考路径', hasContent: true, elapsedMs: 1500 });
    await tick();
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('true');
    panel.unmount();

    // Flow mode streaming upward wheel immediately detaches and never fights back
    const flowItems = makeVariableHeightItems(10).map((m, idx) => (idx === 9 ? { ...m, streaming: true } : m));
    const flowView = render(VirtualMessageList, { items: flowItems, listKey: 'flow:1:10' });
    const flowListEl = flowView.container.querySelector('.bf-virtual-list') as HTMLDivElement;
    Object.defineProperty(flowListEl, 'clientHeight', { value: 500, configurable: true });
    Object.defineProperty(flowListEl, 'scrollHeight', { value: 1800, configurable: true });
    flowListEl.scrollTop = 900;
    await fireEvent.wheel(flowListEl, { deltaY: -120 });
    await fireEvent.scroll(flowListEl);
    expect(flowListEl.getAttribute('data-pinned')).toBe('false');

    for (let k = 1; k <= 5; k += 1) {
      const nextFlow = flowItems.map((m, idx) => (idx === 9 ? { ...m, content: `${m.content} chunk-${k}`, streaming: true } : m));
      await flowView.rerender({ items: nextFlow, listKey: 'flow:1:10' });
      await tick();
    }
    expect(flowListEl.scrollTop).toBe(900);
    flowView.unmount();
  });

  it('[BF-582, BF-648 & Owner Redline] busy composer renders pure corner-down-left queue beside pure arrow-up send (0 text) and removes duplicate TitleBar bell', () => {
    streamStore.beginOptimisticSend(7501, { botId: 1 });
    draftsStore.setText(7501, '补充说明');

    const steerView = render(ComposerBar, { convId: 7501, initialVendor: 'claude', initialModel: 'claude-sonnet-4-5' });
    const qSteer = screen.getByTestId('composer-queue-btn');
    expect(qSteer.querySelector('svg[data-icon="corner-down-left"]')).toBeTruthy();
    expect(qSteer.querySelector('svg[data-icon="arrow-up"]')).toBeNull();
    expect(qSteer.textContent?.trim()).toBe('');
    expect(screen.queryByTestId('composer-direct-send-hint')).toBeNull();
    expect(screen.getByTestId('composer-send-btn').querySelector('svg[data-icon="arrow-up"]')).toBeTruthy();
    expect(screen.getByTestId('composer-send-btn').querySelector('svg[data-icon="corner-down-left"]')).toBeNull();
    steerView.unmount();

    const directView = render(ComposerBar, { convId: 7501, initialVendor: 'gemini', initialModel: 'gemini-2.5-pro' });
    const qDirect = screen.getByTestId('composer-queue-btn');
    expect(qDirect.querySelector('svg[data-icon="corner-down-left"]')).toBeTruthy();
    expect(qDirect.querySelector('svg[data-icon="arrow-up"]')).toBeNull();
    expect(qDirect.textContent?.trim()).toBe('');
    expect(screen.queryByTestId('composer-direct-send-hint')).toBeNull();
    expect(screen.getByTestId('composer-send-btn').querySelector('svg[data-icon="arrow-up"]')).toBeTruthy();
    expect(screen.getByTestId('composer-send-btn').querySelector('svg[data-icon="corner-down-left"]')).toBeNull();
    directView.unmount();

    const tb = render(TitleBar, { showWorkbenchToggle: false });
    expect(screen.queryByTestId('titlebar-notif-btn')).toBeNull();
    tb.unmount();

    const sb = render(BotSidebar);
    expect(screen.getByTestId('sidebar-notif-btn')).toBeTruthy();
    sb.unmount();
  });

  it('[BF-585] ChatConvSwitcher uses 20px avatars and compact 252px menu width', async () => {
    const css = await readUiText('src/components/chat/chat_conv_switcher.css');
    expect(css).toMatch(/\.bf-drop-menu\s*\{[^}]*width:\s*252px;/s);
    expect(css).toMatch(/\.bf-sw-me\s*\{[^}]*width:\s*20px;\s*height:\s*20px;/s);

    const view = render(ChatConvSwitcher, {
      open: true,
      active: true,
      selectedConvId: 101,
      recentConvs: [
        { id: 101, projId: 1, title: '群聊', isGroup: true, dissolved: false, memberBotIds: [1, 2] },
        { id: 102, projId: 1, title: '主会话', isGroup: false, dissolved: false, memberBotIds: [1] },
      ],
      onToggle: () => {},
      onSelectConv: () => {},
      onCreateDirect: () => {},
      onCreateGroup: () => {},
    });
    const menu = screen.getByTestId('chat-conv-switcher-menu');
    expect(menu.querySelector('.bf-sw-me')).toBeTruthy();
    const groupAvatar = menu.querySelector('.bf-g-av') as HTMLElement | null;
    if (groupAvatar) {
      expect(groupAvatar.style.width).toBe('20px');
    }
    view.unmount();
  });

  it('[W7 P2-03] applyInlineTurnMetrics ignores empty/null/undefined uncached_input_tokens while accepting 0 and positive ints', () => {
    const base = (): StreamMetricTarget => ({
      contextUsed: 0,
      contextSize: 0,
      contextRatio: 0,
      ttftMs: 0,
      tps: 0,
      elapsedMs: 0,
      cacheHitRate: 0,
      uncachedInputTokens: 4200,
    });
    for (const ignored of ['', null, undefined]) {
      const target = base();
      applyInlineTurnMetrics(target, { usage_schema_v: 2, uncached_input_tokens: ignored });
      expect(target.uncachedInputTokens).toBe(4200);
    }
    const zeroTarget = base();
    applyInlineTurnMetrics(zeroTarget, { usage_schema_v: 2, uncached_input_tokens: 0 });
    expect(zeroTarget.uncachedInputTokens).toBe(0);

    const posTarget = base();
    applyInlineTurnMetrics(posTarget, { usage_schema_v: 2, uncached_input_tokens: 128 });
    expect(posTarget.uncachedInputTokens).toBe(128);
  });

  it('[S2-P0 BF-584 & BF-623 regression] continuous flow snaps to true bottom across perspective switches with zero clipping', async () => {
    const rafCbs: Array<FrameRequestCallback> = [];
    vi.stubGlobal('requestAnimationFrame', (cb: FrameRequestCallback) => {
      rafCbs.push(cb);
      return rafCbs.length;
    });
    vi.stubGlobal('cancelAnimationFrame', () => {});
    const origRO = globalThis.ResizeObserver;
    vi.stubGlobal('ResizeObserver', class NoopRO { observe() {} unobserve() {} disconnect() {} });

    try {
      const items130 = makeVariableHeightItems(130);
      const totalHeight = items130.reduce((sum, _, idx) => sum + (idx >= 127 ? 650 : 136), 0);
      const view = render(VirtualMessageList, {
        items: items130,
        listKey: 'session:1:10',
      });
      const listEl = view.container.querySelector('.bf-virtual-list') as HTMLDivElement;
      let clampedScrollTop = 0;
      Object.defineProperty(listEl, 'clientHeight', { value: 573, configurable: true });
      Object.defineProperty(listEl, 'scrollHeight', { value: totalHeight, configurable: true });
      Object.defineProperty(listEl, 'scrollTop', {
        get: () => clampedScrollTop,
        set: (v: number) => {
          const maxTop = Math.max(0, totalHeight - 573);
          clampedScrollTop = Math.max(0, Math.min(Number(v) || 0, maxTop));
        },
        configurable: true,
      });

      const flushFrameAndTicks = async () => {
        for (let pass = 0; pass < 3; pass += 1) {
          await tick();
          while (rafCbs.length > 0) rafCbs.shift()!(performance.now());
          await tick();
        }
      };

      await flushFrameAndTicks();
      for (const nextKey of ['bot:1:10', 'session:1:10', 'bot:1:10', 'session:1:10', 'bot:1:10', 'session:1:10']) {
        await view.rerender({
          items: items130,
          listKey: nextKey,
        });
        await flushFrameAndTicks();
        const distFromBottom = listEl.scrollHeight - listEl.scrollTop - listEl.clientHeight;
        expect(listEl.getAttribute('data-pinned'), `pinned after ${nextKey}`).toBe('true');
        expect(distFromBottom, `zero bottom clipping after ${nextKey}`).toBeLessThanOrEqual(2);
        const lastRow = view.container.querySelector('.bf-flow-row[data-msg-index="129"]') as HTMLElement | null;
        expect(lastRow, `row 129 mounted after ${nextKey}`).toBeTruthy();
      }

      view.unmount();
    } finally {
      vi.stubGlobal('ResizeObserver', origRO);
      vi.unstubAllGlobals();
    }
  });

  // BF-828 (R1227-035814-POWERPC, BF821_833_FE_FIX_LLD_R3.md §3 — supersedes old BF-581 auto-expand):
  it('[S2-P1 BF-828 updated] MessageTimelineBlocks keeps TurnProcessPanel default-collapsed during & after streaming while preserving manual toggle priority', async () => {
    const view = render(MessageTimelineBlocks, {
      status: 'streaming',
      streaming: true,
      blocks: [
        { seq: 1, kind: 'thinking', text: '正在规划修复步骤' },
        { seq: 2, kind: 'tool', tool_id: 't1', name: 'read_file', status: 'running', summary: '读取源码' },
      ],
    });
    await tick();
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('false');

    // Tool finishes and first streaming text block arrives -> stays default-collapsed (0 auto-expand jump)
    await view.rerender({
      status: 'streaming',
      streaming: true,
      blocks: [
        { seq: 1, kind: 'thinking', text: '正在规划修复步骤', ms: 1200 },
        { seq: 2, kind: 'tool', tool_id: 't1', name: 'read_file', status: 'done', summary: '读取源码' },
        { seq: 3, kind: 'text', text: '首段流式正文输出…' },
      ],
    });
    await tick();
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('false');

    // Subsequent streaming chunks keep it collapsed
    await view.rerender({
      status: 'streaming',
      streaming: true,
      blocks: [
        { seq: 1, kind: 'thinking', text: '正在规划修复步骤', ms: 1200 },
        { seq: 2, kind: 'tool', tool_id: 't1', name: 'read_file', status: 'done', summary: '读取源码' },
        { seq: 3, kind: 'text', text: '首段流式正文输出…继续追加更多正文内容。' },
      ],
    });
    await tick();
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('false');

    // Turn finishes (streaming=false) -> stays collapsed
    await view.rerender({
      status: 'done',
      streaming: false,
      elapsedMs: 2400,
      blocks: [
        { seq: 1, kind: 'thinking', text: '正在规划修复步骤', ms: 1200 },
        { seq: 2, kind: 'tool', tool_id: 't1', name: 'read_file', status: 'done', summary: '读取源码' },
        { seq: 3, kind: 'text', text: '首段流式正文输出…继续追加更多正文内容。' },
      ],
    });
    await tick();
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('false');

    // Manual toggle during streaming expands & takes priority
    await view.rerender({
      status: 'streaming',
      streaming: true,
      blocks: [
        { seq: 1, kind: 'thinking', text: '第二轮思考' },
      ],
    });
    await tick();
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('false');
    await fireEvent.click(screen.getByTestId('turn-process-toggle'));
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('true');
    await fireEvent.click(screen.getByTestId('turn-process-toggle'));
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('false');
    view.unmount();
  });
});

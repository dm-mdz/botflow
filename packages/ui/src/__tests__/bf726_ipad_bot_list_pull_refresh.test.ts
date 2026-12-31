import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { runManualBotListRefresh } from '../app/app_lifecycle';
import type { RpcTransportRequest } from '../rpc/client';
import { chatStore } from '../bindings/chat.svelte';
import { connStore } from '../bindings/conn.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { routerStore } from '../bindings/router.svelte';
import { sidebarTreeStore } from '../bindings/sidebar_tree.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { todosStore } from '../bindings/todos.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot, normalizeProject } from '../bindings/workspace_normalizers';
import HomePane from '../shells/wide/home/HomePane.svelte';
import SidebarProjectTree from '../shells/wide/sidebar/SidebarProjectTree.svelte';
import { mockRpcTransport } from './test_harness';

function setHost(patch: Record<string, unknown> | undefined): void {
  (window as unknown as { bfHost?: Record<string, unknown> }).bfHost = patch;
}

function decodeParams(req: RpcTransportRequest): Record<string, unknown> {
  if (!req.bodyBytes || req.bodyBytes.byteLength === 0) return {};
  try {
    return (
      (JSON.parse(new TextDecoder().decode(req.bodyBytes)) as {
        params?: Record<string, unknown>;
      }).params ?? {}
    );
  } catch {
    return {};
  }
}

function makeTouchEvent(
  type: 'touchstart' | 'touchmove' | 'touchend' | 'touchcancel',
  points: Array<{ clientX: number; clientY: number }>,
): Event {
  const ev = new Event(type, { bubbles: true, cancelable: true });
  const touchList = points.map((p, idx) => ({ identifier: idx, clientX: p.clientX, clientY: p.clientY }));
  Object.defineProperty(ev, 'touches', { value: touchList, configurable: true });
  Object.defineProperty(ev, 'changedTouches', { value: touchList, configurable: true });
  return ev;
}

describe('Train-5 BF-726 Track B: iPad Bot List Pull-to-Refresh (TC-BF726-T01..T04)', () => {
  beforeEach(() => {
    cleanup();
    connStore.status = 'connected';
    prefsStore.setLang('zh-CN');
    routerStore.activePane = 'home';
    routerStore.projId = 1;
    routerStore.homeScopeAll = true;
    presenceStore.byBot = {};
    chatStore.conversations = [
      {
        id: 101,
        projId: 1,
        title: 'AlphaBot',
        isGroup: false,
        dissolved: false,
        memberBotIds: [10],
        unreadCount: 0,
        pinned: false,
      },
      {
        id: 199,
        projId: 1,
        title: 'ArchivedConv',
        isGroup: false,
        dissolved: true,
        memberBotIds: [10],
        unreadCount: 0,
        pinned: false,
      },
    ];
    workspaceStore.projects = [
      normalizeProject({ id: 1, name: 'BotFlow', work_dir: '/repo', manager_bot_id: 10 }),
    ];
    workspaceStore.bots = [
      normalizeBot({ id: 10, proj_id: 1, name: 'AlphaBot', vendor: 'agy', model: 'gemini-4-neon-high', is_manager: true, dm_conv_id: 101 }),
      normalizeBot({ id: 11, proj_id: 1, name: 'WorkerBot', vendor: 'codex', model: 'gpt-5.4', dm_conv_id: 102 }),
    ];
    sidebarTreeStore.projExpandOverrides = {};
    sidebarTreeStore.leadExpandOverrides = {};
    sidebarTreeStore.setProjExpanded(1, true);
    tasksStore.tasks = [];
    todosStore.items = [];
    setHost({
      apiBaseUrl: 'http://127.0.0.1:41688',
      wsUrl: 'ws://127.0.0.1:41688/ws',
      authToken: 'tok',
      hostPlatform: 'ipad',
      isControlOnly: true,
    });
  });

  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    setHost(undefined);
    prefsStore.setLang('zh-CN');
    vi.restoreAllMocks();
  });

  it('TC-BF726-T01: iPad touch pull on SidebarProjectTree (incl. draggable="true" Bot row) & HomePane reveals linear SVG indicator (zh-CN/en-US), syncs snapshot+convs+presence, preserves dissolved convs, and settles to height:0 with 0 idle anims', async () => {
    const rpcMethods: string[] = [];
    let releaseSnap!: () => void;
    let holdSnap = true;
    let snapVersion = 0;

    mockRpcTransport(async (req) => {
      rpcMethods.push(req.method);
      if (req.method === 'chat.snapshot') {
        snapVersion += 1;
        if (holdSnap) {
          await new Promise<void>((resolve) => {
            releaseSnap = resolve;
          });
        }
        return {
          ok: true,
          result: {
            projects: [{ id: 1, name: 'BotFlow', work_dir: '/repo', manager_bot_id: 10, archived: false }],
            groups: [],
            roles: [],
            bots: [
              { id: 10, proj_id: 1, name: `AlphaBot-v${snapVersion}`, vendor: 'agy', model: 'gemini-4-neon-high', is_manager: true, dm_conv_id: 101 },
              { id: 11, proj_id: 1, name: 'WorkerBot', vendor: 'codex', model: 'gpt-5.4', dm_conv_id: 102 },
            ],
            presences: [
              { bot_id: 11, state: 3, state_name: 'STREAMING', active_conv_id: 102, presence_seq: snapVersion },
            ],
          },
        };
      }
      if (req.method === 'chat.conv.list') {
        const p = decodeParams(req);
        if (p.proj_id === 1) {
          const items: Array<Record<string, unknown>> = [
            { id: 101, proj_id: 1, title: 'AlphaBot', is_group: false, dissolved: false, member_bot_ids: [10], unread_count: 3 },
            { id: 102, proj_id: 1, title: 'WorkerBot', is_group: false, dissolved: false, member_bot_ids: [11], unread_count: 1 },
          ];
          if (p.include_dissolved === true) {
            items.push({ id: 199, proj_id: 1, title: 'ArchivedConv', is_group: false, dissolved: true, member_bot_ids: [10], unread_count: 0 });
          }
          return { ok: true, result: { items } };
        }
      }
      return { ok: true, result: { items: [], tasks: [], decisions: [], active: [] } };
    });

    // 1) SidebarProjectTree: start touch directly on a draggable="true" Bot row!
    const treeView = render(SidebarProjectTree, {
      activeProjId: 1,
      activeConvId: 999,
      searchQuery: '',
      onSelectBot: vi.fn(),
      onSelectConv: vi.fn(),
      onOpenProjectMenu: vi.fn(),
      onOpenProjectQuickAdd: vi.fn(),
      onOpenBotMenu: vi.fn(),
      onOpenGroupConvMenu: vi.fn(),
    });
    const indicator = screen.getByTestId('sidebar-pull-refresh-indicator');
    expect(indicator.getAttribute('data-phase')).toBe('idle');
    expect(indicator.style.height).toBe('0px');
    expect(indicator.querySelector('.is-spin')).toBeNull();

    const draggableRow = treeView.container.querySelector('.bf-tree-sub-wrap[draggable="true"]') as HTMLElement;
    expect(draggableRow).toBeTruthy();

    // Start touch on draggable Bot row -> pulling -> armed -> release -> refreshing -> settled
    draggableRow.dispatchEvent(makeTouchEvent('touchstart', [{ clientX: 80, clientY: 100 }]));
    draggableRow.dispatchEvent(makeTouchEvent('touchmove', [{ clientX: 80, clientY: 160 }]));
    await tick();
    expect(indicator.getAttribute('data-phase')).toBe('pulling');
    expect(indicator.textContent).toContain('下拉刷新');
    expect(indicator.querySelector('svg[data-icon="refresh"]')).toBeTruthy();

    draggableRow.dispatchEvent(makeTouchEvent('touchmove', [{ clientX: 80, clientY: 260 }]));
    await tick();
    expect(indicator.getAttribute('data-phase')).toBe('armed');
    expect(indicator.textContent).toContain('释放立即刷新');

    draggableRow.dispatchEvent(makeTouchEvent('touchend', []));
    await tick();
    expect(indicator.getAttribute('data-phase')).toBe('refreshing');
    expect(indicator.textContent).toContain('正在刷新…');
    expect(indicator.querySelector('.is-spin')).toBeTruthy();

    // Verify en-US translation parity with 0 CJK
    prefsStore.setLang('en-US');
    await tick();
    expect(indicator.textContent).toContain('Refreshing…');
    expect(indicator.textContent?.match(/[\u4e00-\u9fff]+/g)).toBeNull();
    prefsStore.setLang('zh-CN');

    releaseSnap();
    await waitFor(() => {
      expect(indicator.getAttribute('data-phase')).toBe('idle');
      expect(indicator.style.height).toBe('0px');
    });
    expect(indicator.querySelector('.is-spin')).toBeNull();
    expect(rpcMethods).toContain('chat.snapshot');
    expect(rpcMethods).toContain('chat.conv.list');
    expect(workspaceStore.getBot(10)?.name).toBe('AlphaBot-v1');
    expect(presenceStore.isBusy(11)).toBe(true);
    expect(chatStore.getConversation(101)?.unreadCount).toBe(3);
    // BF-722 boundary: dissolved conv row preserved in chatStore
    expect(chatStore.getConversation(199)?.dissolved).toBe(true);
    treeView.unmount();

    // 2) HomePane pull-to-refresh on .bf-home
    holdSnap = false;
    const homeView = render(HomePane, { scopeProjId: null });
    const homeEl = screen.getByTestId('home-pane');
    const homeInd = screen.getByTestId('home-pull-refresh-indicator');
    expect(homeInd.getAttribute('data-phase')).toBe('idle');
    expect(homeInd.style.height).toBe('0px');

    homeEl.dispatchEvent(makeTouchEvent('touchstart', [{ clientX: 120, clientY: 80 }]));
    homeEl.dispatchEvent(makeTouchEvent('touchmove', [{ clientX: 120, clientY: 260 }]));
    await tick();
    expect(homeInd.getAttribute('data-phase')).toBe('armed');
    homeEl.dispatchEvent(makeTouchEvent('touchend', []));
    await waitFor(() => {
      expect(workspaceStore.getBot(10)?.name).toBe('AlphaBot-v2');
      expect(homeInd.getAttribute('data-phase')).toBe('idle');
      expect(homeInd.style.height).toBe('0px');
    });
    homeView.unmount();
  });

  it('TC-BF726-T02: ignores below-threshold pull, touchcancel, multi-touch, scrollTop>0, horizontal/upward drag, and input/textarea/grip targets (0 RPCs)', async () => {
    const rpcCalls: string[] = [];
    mockRpcTransport(async (req) => {
      rpcCalls.push(req.method);
      return { ok: true, result: {} };
    });

    const view = render(HomePane, { scopeProjId: null });
    const homeEl = screen.getByTestId('home-pane');
    const ind = screen.getByTestId('home-pull-refresh-indicator');

    // Clear initial HomePane tasksStore.refreshAll calls
    await tick();
    rpcCalls.length = 0;

    // 1. Below threshold (<56px pulled -> dy=70 => (70-8)*0.45 = 28px)
    homeEl.dispatchEvent(makeTouchEvent('touchstart', [{ clientX: 100, clientY: 100 }]));
    homeEl.dispatchEvent(makeTouchEvent('touchmove', [{ clientX: 100, clientY: 170 }]));
    homeEl.dispatchEvent(makeTouchEvent('touchend', []));
    await tick();
    expect(ind.getAttribute('data-phase')).toBe('idle');

    // 2. Armed then touchcancel
    homeEl.dispatchEvent(makeTouchEvent('touchstart', [{ clientX: 100, clientY: 100 }]));
    homeEl.dispatchEvent(makeTouchEvent('touchmove', [{ clientX: 100, clientY: 260 }]));
    homeEl.dispatchEvent(makeTouchEvent('touchcancel', []));
    await tick();
    expect(ind.getAttribute('data-phase')).toBe('idle');

    // 3. Multi-touch (2 fingers)
    homeEl.dispatchEvent(makeTouchEvent('touchstart', [{ clientX: 100, clientY: 100 }, { clientX: 150, clientY: 100 }]));
    homeEl.dispatchEvent(makeTouchEvent('touchmove', [{ clientX: 100, clientY: 260 }, { clientX: 150, clientY: 260 }]));
    homeEl.dispatchEvent(makeTouchEvent('touchend', []));

    // 4. Non-zero scrollTop
    Object.defineProperty(homeEl, 'scrollTop', { value: 40, configurable: true });
    homeEl.dispatchEvent(makeTouchEvent('touchstart', [{ clientX: 100, clientY: 100 }]));
    homeEl.dispatchEvent(makeTouchEvent('touchmove', [{ clientX: 100, clientY: 260 }]));
    homeEl.dispatchEvent(makeTouchEvent('touchend', []));
    Object.defineProperty(homeEl, 'scrollTop', { value: 0, configurable: true });

    // 5. Horizontal swipe (|dx| > |dy|) & upward scroll (dy <= 0): never calls preventDefault
    homeEl.dispatchEvent(makeTouchEvent('touchstart', [{ clientX: 100, clientY: 100 }]));
    const horizEv = makeTouchEvent('touchmove', [{ clientX: 250, clientY: 140 }]);
    homeEl.dispatchEvent(horizEv);
    expect(horizEv.defaultPrevented).toBe(false);
    homeEl.dispatchEvent(makeTouchEvent('touchend', []));

    homeEl.dispatchEvent(makeTouchEvent('touchstart', [{ clientX: 100, clientY: 200 }]));
    const upEv = makeTouchEvent('touchmove', [{ clientX: 100, clientY: 120 }]);
    homeEl.dispatchEvent(upEv);
    expect(upEv.defaultPrevented).toBe(false);
    homeEl.dispatchEvent(makeTouchEvent('touchend', []));

    // 6. Excluded targets (input, textarea, .bf-hm-grip)
    for (const tag of ['input', 'textarea', 'grip'] as const) {
      const child =
        tag === 'grip'
          ? Object.assign(document.createElement('div'), { className: 'bf-hm-grip' })
          : document.createElement(tag);
      homeEl.appendChild(child);
      child.dispatchEvent(makeTouchEvent('touchstart', [{ clientX: 100, clientY: 100 }]));
      child.dispatchEvent(makeTouchEvent('touchmove', [{ clientX: 100, clientY: 260 }]));
      child.dispatchEvent(makeTouchEvent('touchend', []));
      child.remove();
    }

    await tick();
    expect(rpcCalls).toEqual([]);
    view.unmount();
  });

  it('TC-BF726-T03: single-flight coalesces concurrent pulls into 1 wave; forced RPC error retains cached data & settles cleanly across >=3x recovery cycles', async () => {
    let snapCount = 0;
    let shouldFail = false;
    let releaseSnap: (() => void) | null = null;

    mockRpcTransport(async (req) => {
      if (req.method === 'chat.snapshot') {
        snapCount += 1;
        if (releaseSnap === null && !shouldFail && snapCount === 1) {
          await new Promise<void>((resolve) => {
            releaseSnap = resolve;
          });
        }
        if (shouldFail) {
          return { ok: false, error: { code: -1001, name: 'RPC_TIMEOUT', message: 'offline' } };
        }
        return {
          ok: true,
          result: {
            projects: [{ id: 1, name: `BotFlow-sync-${snapCount}`, work_dir: '/repo', manager_bot_id: 10, archived: false }],
            groups: [],
            roles: [],
            bots: [
              { id: 10, proj_id: 1, name: 'AlphaBot', vendor: 'agy', model: 'gemini-4-neon-high', is_manager: true },
              { id: 11, proj_id: 1, name: 'WorkerBot', vendor: 'codex', model: 'gpt-5.4' },
            ],
            presences: [],
          },
        };
      }
      if (shouldFail) {
        return { ok: false, error: { code: -1001, name: 'RPC_TIMEOUT', message: 'offline' } };
      }
      return { ok: true, result: { items: [], tasks: [], decisions: [], active: [] } };
    });

    // Concurrent calls share the exact same in-flight promise (1 snapshot RPC wave)
    const p1 = runManualBotListRefresh();
    const p2 = runManualBotListRefresh();
    expect(p1).toBe(p2);
    await waitFor(() => expect(snapCount).toBe(1));
    releaseSnap!();
    await Promise.all([p1, p2]);
    expect(workspaceStore.projects[0]?.name).toBe('BotFlow-sync-1');

    // >=3x consecutive error -> cached retention -> healthy recovery cycles
    const view = render(SidebarProjectTree, {
      activeProjId: 1,
      activeConvId: 101,
      searchQuery: '',
      onSelectBot: vi.fn(),
      onSelectConv: vi.fn(),
      onOpenProjectMenu: vi.fn(),
      onOpenProjectQuickAdd: vi.fn(),
      onOpenBotMenu: vi.fn(),
      onOpenGroupConvMenu: vi.fn(),
    });
    const scrollEl = view.container.querySelector('.bf-tree-scroll') as HTMLElement;
    const ind = screen.getByTestId('sidebar-pull-refresh-indicator');

    for (let cycle = 0; cycle < 3; cycle += 1) {
      const prevName = workspaceStore.projects[0]?.name;
      const beforeFailCount = snapCount;
      shouldFail = true;
      scrollEl.dispatchEvent(makeTouchEvent('touchstart', [{ clientX: 80, clientY: 80 }]));
      scrollEl.dispatchEvent(makeTouchEvent('touchmove', [{ clientX: 80, clientY: 260 }]));
      scrollEl.dispatchEvent(makeTouchEvent('touchend', []));
      await tick();
      await waitFor(() => {
        expect(snapCount).toBe(beforeFailCount + 1);
        expect(ind.getAttribute('data-phase')).toBe('idle');
        expect(ind.style.height).toBe('0px');
      });
      // Cached projects & bots 100% retained on RPC error (0 wipe)
      expect(workspaceStore.projects).toHaveLength(1);
      expect(workspaceStore.projects[0]?.name).toBe(prevName);
      expect(workspaceStore.bots).toHaveLength(2);

      // Recovery pull succeeds cleanly
      shouldFail = false;
      const beforeRecoverCount = snapCount;
      scrollEl.dispatchEvent(makeTouchEvent('touchstart', [{ clientX: 80, clientY: 80 }]));
      scrollEl.dispatchEvent(makeTouchEvent('touchmove', [{ clientX: 80, clientY: 260 }]));
      scrollEl.dispatchEvent(makeTouchEvent('touchend', []));
      await tick();
      await waitFor(() => {
        expect(snapCount).toBe(beforeRecoverCount + 1);
        expect(ind.getAttribute('data-phase')).toBe('idle');
      });
      expect(workspaceStore.projects[0]?.name).toBe(`BotFlow-sync-${snapCount}`);
    }
    view.unmount();
  });

  it('TC-BF726-T04: Desktop host (isTouchTabletHost===false) keeps indicator idle/0px with 0 RPCs on touch and 0 mouse/wheel/HTML5 DnD regressions', async () => {
    setHost({
      apiBaseUrl: 'http://127.0.0.1:41688',
      wsUrl: 'ws://127.0.0.1:41688/ws',
      authToken: 'tok',
      hostPlatform: 'desktop',
      isControlOnly: false,
    });
    const rpcCalls: string[] = [];
    mockRpcTransport(async (req) => {
      rpcCalls.push(req.method);
      return { ok: true, result: {} };
    });

    const onSelectBot = vi.fn();
    const view = render(SidebarProjectTree, {
      activeProjId: 1,
      activeConvId: null,
      searchQuery: '',
      onSelectBot,
      onSelectConv: vi.fn(),
      onOpenProjectMenu: vi.fn(),
      onOpenProjectQuickAdd: vi.fn(),
      onOpenBotMenu: vi.fn(),
      onOpenGroupConvMenu: vi.fn(),
    });
    const scrollEl = view.container.querySelector('.bf-tree-scroll') as HTMLElement;
    const ind = screen.getByTestId('sidebar-pull-refresh-indicator');

    // Touch events on Desktop stay completely inert
    scrollEl.dispatchEvent(makeTouchEvent('touchstart', [{ clientX: 80, clientY: 80 }]));
    scrollEl.dispatchEvent(makeTouchEvent('touchmove', [{ clientX: 80, clientY: 260 }]));
    scrollEl.dispatchEvent(makeTouchEvent('touchend', []));
    await tick();
    expect(ind.getAttribute('data-phase')).toBe('idle');
    expect(ind.style.height).toBe('0px');
    expect(ind.querySelector('.is-spin')).toBeNull();
    expect(rpcCalls).toEqual([]);

    // HTML5 DnD on draggable="true" Bot row still activates .is-dragging cleanly
    const draggableRow = view.container.querySelector('.bf-tree-sub-wrap[draggable="true"]') as HTMLElement;
    expect(draggableRow).toBeTruthy();
    await fireEvent.dragStart(draggableRow, {
      dataTransfer: { effectAllowed: '', setData: vi.fn() },
    });
    await tick();
    expect(draggableRow.classList.contains('is-dragging')).toBe(true);
    await fireEvent.dragEnd(draggableRow);
    await tick();
    expect(draggableRow.classList.contains('is-dragging')).toBe(false);
    view.unmount();
  });
});

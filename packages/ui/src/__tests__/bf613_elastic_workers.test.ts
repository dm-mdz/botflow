import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, describe, expect, it } from 'vitest';
import { BF_ERRORS } from '@botflow/core/protocol';
import { chatStore } from '../bindings/chat.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { routerStore } from '../bindings/router.svelte';
import { sidebarTreeStore } from '../bindings/sidebar_tree.svelte';
import { workspaceStore, type BotItem, type ProjectItem } from '../bindings/workspace.svelte';
import {
  isRetiredWorker,
  mergeBotMetaPush,
  normalizeBot,
  normalizeProject,
} from '../bindings/workspace_normalizers';
import { applyBotPushEvent } from '../bindings/workspace_push';
import ChatConvSwitcher from '../components/chat/ChatConvSwitcher.svelte';
import ChatPane from '../components/chat/ChatPane.svelte';
import RetiredWorkerBanner from '../components/chat/RetiredWorkerBanner.svelte';
import BotSidebar from '../shells/wide/sidebar/BotSidebar.svelte';
import SidebarHiddenDrawer from '../shells/wide/sidebar/SidebarHiddenDrawer.svelte';
import SidebarProjectTree from '../shells/wide/sidebar/SidebarProjectTree.svelte';
import { buildBotMenuItems } from '../shells/wide/sidebar/sidebar_menu_builder';
import { buildProjectNode } from '../shells/wide/sidebar/sidebar_tree_drag';
import { mockRpcTransport, resetTestHarness } from './test_harness';

function makeProject(overrides: Record<string, unknown> = {}): ProjectItem {
  return normalizeProject({
    id: 1,
    proj_uid: 'proj-uid-1',
    name: 'BotFlow Core',
    work_dir: '/repo/botflow',
    manager_bot_id: 10,
    sort_order: 0,
    ...overrides,
  });
}

function makeBot(overrides: Record<string, unknown> = {}): BotItem {
  return normalizeBot({
    id: 10,
    bot_uid: 'bot-uid-10',
    proj_id: 1,
    name: '总监',
    role: '主控',
    vendor: 'claude',
    model: 'claude-sonnet-4-6',
    perm_mode: 'auto',
    is_manager: true,
    sort_order: 0,
    dm_conv_id: 100,
    ...overrides,
  });
}

function resetStores(): void {
  resetTestHarness();
  prefsStore.setLang('zh-CN');
  workspaceStore.projects = [];
  workspaceStore.bots = [];
  workspaceStore.groups = [];
  workspaceStore.roles = [];
  workspaceStore.retiredByParentUid = {};
  workspaceStore.retiredById = {};
  chatStore.conversations = [];
  chatStore.messagesByConv = {};
  chatStore.vendorNoticeByConv = {};
  routerStore.projId = 0;
  routerStore.convId = 0;
  routerStore.selectedBotId = 0;
  sidebarTreeStore.projExpandOverrides = {};
  sidebarTreeStore.leadExpandOverrides = {};
  sidebarTreeStore.initialExpandSeeded = false;
  sidebarTreeStore.touchedProjects.clear();
  sidebarTreeStore.touchedLeads.clear();
  sidebarTreeStore.loadedConvProjects.clear();
}

describe('BF-613 W1-C: Elastic Worker Scaling Desktop UI', () => {
  afterEach(() => {
    resetStores();
  });

  it('normalizes 4 bot states and merges elastic worker metadata push fields', () => {
    const permVisible = makeBot({ id: 1, ephemeral: false, hidden: false, retired_ms: 0 });
    const permHidden = makeBot({ id: 2, ephemeral: false, hidden: true, retired_ms: 0 });
    const activeWorker = makeBot({
      id: 3,
      bot_uid: 'w-3',
      parent_bot_id: 1,
      parent_bot_uid: 'bot-uid-1',
      ephemeral: true,
      hidden: false,
      retired_ms: 0,
    });
    const retiredWorker = makeBot({
      id: 4,
      bot_uid: 'w-4',
      parent_bot_id: 1,
      parent_bot_uid: 'bot-uid-1',
      ephemeral: true,
      hidden: true,
      retired_ms: 1766052000123,
    });

    expect(isRetiredWorker(permVisible)).toBe(false);
    expect(isRetiredWorker(permHidden)).toBe(false);
    expect(isRetiredWorker(activeWorker)).toBe(false);
    expect(isRetiredWorker(retiredWorker)).toBe(true);
    expect(activeWorker.parentBotId).toBe(1);
    expect(activeWorker.parentBotUid).toBe('bot-uid-1');

    const merged = mergeBotMetaPush(activeWorker, {
      hidden: true,
      retired_ms: 1766052009999,
      parent_bot_uid: 'bot-uid-1',
      ephemeral: true,
    });
    expect(merged.hidden).toBe(true);
    expect(merged.retiredMs).toBe(1766052009999);
    expect(isRetiredWorker(merged)).toBe(true);
  });

  it('handles spawn/retire/wake/listRetired RPCs and bot_retired/bot_woken WS push events', async () => {
    const parent = makeBot({
      id: 20,
      bot_uid: 'uid-dev',
      name: '核心C研发',
      role: '研发',
      is_manager: false,
      dm_conv_id: 200,
    });
    workspaceStore.projects = [makeProject()];
    workspaceStore.bots = [makeBot(), parent];

    const rpcCalls: Array<{ method: string; body: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as {
        params: Record<string, unknown>;
      };
      rpcCalls.push({ method: req.method, body: parsed.params });
      if (req.method === 'chat.bot.worker.spawn') {
        return {
          ok: true,
          result: {
            bot_id: 42,
            bot_uid: 'uid-w42',
            parent_bot_uid: 'uid-dev',
            dm_conv_id: 420,
            bot: {
              id: 42,
              bot_uid: 'uid-w42',
              proj_id: 1,
              name: '核心C研发-2',
              role: '研发',
              parent_bot_id: 20,
              parent_bot_uid: 'uid-dev',
              ephemeral: true,
              retired_ms: 0,
              dm_conv_id: 420,
            },
          },
        };
      }
      if (req.method === 'chat.bot.worker.retire') {
        return {
          ok: true,
          result: {
            ok: true,
            bot_id: 42,
            bot_uid: 'uid-w42',
            parent_bot_uid: 'uid-dev',
            retired_ms: 1766052000123,
          },
        };
      }
      if (req.method === 'chat.bot.retired.list') {
        return {
          ok: true,
          result: {
            items: [
              {
                id: 42,
                bot_uid: 'uid-w42',
                proj_id: 1,
                name: '核心C研发-2',
                role: '研发',
                parent_bot_id: 20,
                parent_bot_uid: 'uid-dev',
                ephemeral: true,
                hidden: true,
                retired_ms: 1766052000123,
                dm_conv_id: 420,
              },
            ],
            total: 1,
            has_more: false,
          },
        };
      }
      if (req.method === 'chat.bot.worker.wake') {
        return {
          ok: true,
          result: {
            ok: true,
            bot: {
              id: 42,
              bot_uid: 'uid-w42',
              proj_id: 1,
              name: '核心C研发-2',
              role: '研发',
              parent_bot_id: 20,
              parent_bot_uid: 'uid-dev',
              ephemeral: true,
              hidden: false,
              retired_ms: 0,
              dm_conv_id: 420,
            },
          },
        };
      }
      return { ok: true, result: {} };
    });

    const spawned = await workspaceStore.spawnWorker(parent);
    expect(spawned.id).toBe(42);
    expect(spawned.ephemeral).toBe(true);
    expect(workspaceStore.getBot(42)?.name).toBe('核心C研发-2');

    await workspaceStore.retireWorker(42, 'wave_done');
    expect(workspaceStore.getBot(42)).toBeUndefined();
    expect(workspaceStore.botsByProject(1, true).some((b) => b.id === 42)).toBe(false);
    expect(workspaceStore.getBotOrRetired(42)?.retiredMs).toBe(1766052000123);

    const retired = await workspaceStore.listRetiredWorkers('uid-dev', 1);
    expect(retired.map((b) => b.id)).toEqual([42]);
    // Second call hits memory cache without another RPC
    const countBefore = rpcCalls.filter((c) => c.method === 'chat.bot.retired.list').length;
    await workspaceStore.listRetiredWorkers('uid-dev', 1);
    expect(rpcCalls.filter((c) => c.method === 'chat.bot.retired.list').length).toBe(countBefore);

    const woken = await workspaceStore.wakeWorker(42);
    expect(woken.retiredMs).toBe(0);
    expect(workspaceStore.getBot(42)?.hidden).toBe(false);
    expect(workspaceStore.retiredById[42]).toBeUndefined();

    // WS bot_retired & bot_woken push
    const pushCtx = {
      getProjects: () => workspaceStore.projects,
      setProjects: (p: ProjectItem[]) => { workspaceStore.projects = p; },
      getBots: () => workspaceStore.bots,
      setBots: (b: BotItem[]) => { workspaceStore.bots = b; },
      getRoles: () => workspaceStore.roles,
      setRoles: () => {},
      scheduleSyncReload: () => {},
      onWorkerRetired: (bot: BotItem) => {
        workspaceStore.retiredById = { ...workspaceStore.retiredById, [bot.id]: bot };
      },
      onWorkerWoken: (bot: BotItem) => {
        const next = { ...workspaceStore.retiredById };
        delete next[bot.id];
        workspaceStore.retiredById = next;
      },
    };
    applyBotPushEvent(
      { event: 'bot_retired', bot_id: 42, proj_id: 1, parent_bot_uid: 'uid-dev', retired_ms: 1766052008888 },
      pushCtx,
    );
    expect(workspaceStore.getBot(42)).toBeUndefined();
    expect(workspaceStore.retiredById[42]?.retiredMs).toBe(1766052008888);

    applyBotPushEvent(
      {
        event: 'bot_woken',
        bot_id: 42,
        proj_id: 1,
        name: '核心C研发-2',
        parent_bot_uid: 'uid-dev',
        ephemeral: true,
        hidden: false,
        retired_ms: 0,
        dm_conv_id: 420,
      },
      pushCtx,
    );
    expect(workspaceStore.getBot(42)?.name).toBe('核心C研发-2');
    expect(workspaceStore.retiredById[42]).toBeUndefined();
  });

  it('indents active ephemeral workers directly under parent with non-draggable tag and excludes retired workers', () => {
    const proj = makeProject();
    const lead = makeBot({ id: 10, bot_uid: 'uid-lead', name: '总监', role: '主控', is_manager: true, sort_order: 0 });
    const devA = makeBot({ id: 20, bot_uid: 'uid-dev-a', name: '研发A', role: '开发', is_manager: false, sort_order: 1 });
    const devB = makeBot({ id: 21, bot_uid: 'uid-dev-b', name: '研发B', role: '测试', is_manager: false, sort_order: 2 });
    const leadWorker = makeBot({
      id: 30,
      bot_uid: 'uid-w-lead',
      name: '总监-2',
      role: '主控',
      is_manager: false,
      parent_bot_id: 10,
      parent_bot_uid: 'uid-lead',
      ephemeral: true,
      retired_ms: 0,
      sort_order: 99,
    });
    const devAWorker = makeBot({
      id: 31,
      bot_uid: 'uid-w-deva',
      name: '研发A-2',
      role: '开发',
      is_manager: false,
      parent_bot_id: 20,
      parent_bot_uid: 'uid-dev-a',
      ephemeral: true,
      retired_ms: 0,
      sort_order: 50,
    });
    const retiredWorker = makeBot({
      id: 32,
      bot_uid: 'uid-w-ret',
      name: '研发A-已收缩',
      role: '开发',
      is_manager: false,
      parent_bot_id: 20,
      parent_bot_uid: 'uid-dev-a',
      ephemeral: true,
      hidden: true,
      retired_ms: 1766052000123,
    });

    workspaceStore.projects = [proj];
    workspaceStore.bots = [lead, devA, devB, leadWorker, devAWorker, retiredWorker];

    const node = buildProjectNode(proj, '');
    // Tier-1 director is pinned leaf (0 children); ephemeral worker with role='主控' must NOT become LeadNode or director
    expect(node.directorBot?.id).toBe(10);
    expect(node.leads).toEqual([]);
    // Order inside directBots: [leadWorker (front), devA, devAWorker (immediately after devA), devB]
    expect(node.directBots.map((b) => b.id)).toEqual([30, 20, 31, 21]);

    sidebarTreeStore.projExpandOverrides = { 1: true };
    sidebarTreeStore.leadExpandOverrides = { 10: true };
    sidebarTreeStore.initialExpandSeeded = true;

    const view = render(SidebarProjectTree, {
      activeProjId: 1,
      activeConvId: null,
      searchQuery: '',
      onSelectBot: () => {},
      onSelectConv: () => {},
      onOpenProjectMenu: () => {},
      onOpenProjectQuickAdd: () => {},
      onOpenBotMenu: () => {},
      onOpenGroupConvMenu: () => {},
    });

    expect(screen.getByTestId('sidebar-bot-ephemeral-tag-31').textContent).toBe('临时');
    expect(screen.queryByTestId('sidebar-bot-32')).toBeNull();

    const workerWrap = screen.getByTestId('sidebar-bot-31').closest('.bf-tree-sub-wrap');
    const devAWrap = screen.getByTestId('sidebar-bot-20').closest('.bf-tree-sub-wrap');
    expect(workerWrap?.classList.contains('is-ephemeral-worker')).toBe(true);
    expect(workerWrap?.getAttribute('draggable')).toBe('false');
    expect(devAWrap?.getAttribute('draggable')).toBe('true');

    view.unmount();
  });

  it('keeps SidebarHiddenDrawer strictly isolated from ephemeral/retired workers', () => {
    const manualHidden = makeBot({
      id: 50,
      name: '手动隐藏岗',
      is_manager: false,
      hidden: true,
      ephemeral: false,
      retired_ms: 0,
    });
    const retiredWorker = makeBot({
      id: 51,
      name: '已收缩分身-2',
      is_manager: false,
      hidden: true,
      ephemeral: true,
      retired_ms: 1766052000123,
    });

    const view = render(SidebarHiddenDrawer, {
      hiddenBots: [manualHidden, retiredWorker],
    });
    const drawer = screen.getByTestId('sidebar-hidden-drawer');
    expect(drawer.textContent).toContain('已隐藏 1 个 Bot');
    expect(drawer.textContent).not.toContain('已收缩分身-2');
    view.unmount();

    // If only ephemeral hidden bots are passed, drawer does not render at all
    const emptyView = render(SidebarHiddenDrawer, { hiddenBots: [retiredWorker] });
    expect(screen.queryByTestId('sidebar-hidden-drawer')).toBeNull();
    emptyView.unmount();
  });

  it('builds role-accurate context menus and surfaces quota/busy errors in BotSidebar', async () => {
    const proj = makeProject();
    const dev = makeBot({ id: 20, bot_uid: 'uid-dev', name: '研发', role: '开发', is_manager: false });
    const worker = makeBot({
      id: 31,
      bot_uid: 'uid-w31',
      name: '研发-2',
      role: '开发',
      is_manager: false,
      parent_bot_id: 20,
      parent_bot_uid: 'uid-dev',
      ephemeral: true,
      retired_ms: 0,
    });

    const permMenuIds = buildBotMenuItems({
      projId: 1,
      bot: dev,
      isManager: false,
      groupNames: [],
      onRequestPause: () => {},
    }).map((i) => i.id);
    expect(permMenuIds).toContain('spawn-worker');
    expect(permMenuIds).toContain('toggle-foreman');
    expect(permMenuIds).toContain('switch-session');
    expect(permMenuIds).not.toContain('set-manager');
    expect(permMenuIds).toContain('hide-bot');
    expect(permMenuIds).not.toContain('retire-worker');

    const workerMenuIds = buildBotMenuItems({
      projId: 1,
      bot: worker,
      isManager: false,
      groupNames: [],
      onRequestPause: () => {},
    }).map((i) => i.id);
    expect(workerMenuIds).toContain('retire-worker');
    expect(workerMenuIds).toContain('switch-session');
    expect(workerMenuIds).not.toContain('spawn-worker');
    expect(workerMenuIds).not.toContain('toggle-foreman');
    expect(workerMenuIds).not.toContain('set-manager');
    expect(workerMenuIds).not.toContain('hide-bot');

    workspaceStore.projects = [proj];
    workspaceStore.bots = [makeBot(), dev, worker];
    sidebarTreeStore.projExpandOverrides = { 1: true };
    sidebarTreeStore.leadExpandOverrides = { 10: true };
    sidebarTreeStore.initialExpandSeeded = true;

    mockRpcTransport(async (req) => {
      if (req.method === 'chat.bot.worker.retire') {
        return {
          ok: false,
          error: { code: BF_ERRORS.BF_CHAT_E_WORKER_BUSY, name: 'BF_CHAT_E_WORKER_BUSY', message: 'busy' },
        };
      }
      return { ok: true, result: { items: [] } };
    });

    const sb = render(BotSidebar, { activeProjId: 1 });
    await fireEvent.contextMenu(screen.getByTestId('sidebar-bot-31'));
    const retireBtn = screen.getByText('归档收缩');
    await fireEvent.click(retireBtn);
    await waitFor(() => {
      expect(screen.getByTestId('sidebar-action-error').textContent).toContain('该分身仍在执行中或有待发消息');
    });
    sb.unmount();
  });

  it('lazy-loads retired workers in ChatConvSwitcher, opens read-only banner in ChatPane, and handles quota + wake recovery', async () => {
    const proj = makeProject();
    const parent = makeBot({
      id: 20,
      bot_uid: 'uid-dev',
      name: '核心C研发',
      role: '开发',
      is_manager: false,
      dm_conv_id: 200,
    });
    const retiredWorkerRaw = {
      id: 42,
      bot_uid: 'uid-w42',
      proj_id: 1,
      name: '核心C研发-2',
      role: '开发',
      vendor: 'claude',
      model: 'claude-sonnet-4-6',
      parent_bot_id: 20,
      parent_bot_uid: 'uid-dev',
      ephemeral: true,
      hidden: true,
      retired_ms: Date.now() - 120_000,
      dm_conv_id: 420,
    };

    workspaceStore.projects = [proj];
    workspaceStore.bots = [makeBot(), parent];
    chatStore.conversations = [
      { id: 200, projId: 1, title: '核心C研发', isGroup: false, kind: 'dm_human', memberBotIds: [20], pinned: false, dissolved: false, unreadCount: 0 },
    ];

    let wakeFailQuota = true;
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.bot.retired.list') {
        return { ok: true, result: { items: [retiredWorkerRaw], total: 1, has_more: false } };
      }
      if (req.method === 'chat.msg.history') {
        return { ok: true, result: { items: [], has_more: false } };
      }
      if (req.method === 'chat.bot.worker.wake') {
        if (wakeFailQuota) {
          return {
            ok: false,
            error: {
              code: BF_ERRORS.BF_CHAT_E_WORKER_QUOTA,
              name: 'BF_CHAT_E_WORKER_QUOTA',
              message: 'quota exceeded',
            },
          };
        }
        return {
          ok: true,
          result: {
            ok: true,
            bot: { ...retiredWorkerRaw, hidden: false, retired_ms: 0 },
          },
        };
      }
      return { ok: true, result: { items: [] } };
    });

    const pane = render(ChatPane, { projId: 1, convId: 200 });

    // Open switcher -> expand retired workers -> lazily fetch -> click worker 42
    await fireEvent.click(screen.getByTestId('chat-conv-switcher-btn'));
    const retiredToggle = screen.getByTestId('chat-conv-retired-toggle');
    await fireEvent.click(retiredToggle);

    const retiredItem = await screen.findByTestId('chat-conv-retired-item-42');
    expect(retiredItem.textContent).toContain('核心C研发-2');
    await fireEvent.click(retiredItem);

    // ChatPane enters read-only retired worker mode
    const banner = await screen.findByTestId('chat-retired-worker-banner');
    expect(banner.textContent).toContain('只读回看模式');

    // First wake attempt hits quota limit (-207015)
    await fireEvent.click(screen.getByTestId('chat-retired-worker-wake-btn'));
    const errEl = await screen.findByTestId('chat-retired-worker-error');
    expect(errEl.textContent).toContain('上限 7 个');

    // Second wake attempt succeeds -> banner closes & bot returns to active store
    wakeFailQuota = false;
    await fireEvent.click(screen.getByTestId('chat-retired-worker-wake-btn'));
    await waitFor(() => {
      expect(screen.queryByTestId('chat-retired-worker-banner')).toBeNull();
    });
    expect(workspaceStore.getBot(42)?.retiredMs).toBe(0);

    pane.unmount();
  });

  it('hides retired section for ephemeral anchor bots and renders zero CJK in en-US mode', async () => {
    prefsStore.setLang('en-US');
    const ephemeralAnchor = makeBot({
      id: 31,
      bot_uid: 'uid-w31',
      name: 'Dev-2',
      ephemeral: true,
      parent_bot_id: 20,
      parent_bot_uid: 'uid-dev',
    });
    const sw = render(ChatConvSwitcher, {
      open: true,
      anchorBot: ephemeralAnchor,
      recentConvs: [],
      onToggle: () => {},
      onSelectConv: () => {},
      onCreateDirect: () => {},
      onCreateGroup: () => {},
    });
    expect(screen.queryByTestId('chat-conv-retired-toggle')).toBeNull();
    sw.unmount();

    const retired = makeBot({
      id: 42,
      bot_uid: 'uid-w42',
      name: 'Dev-2',
      ephemeral: true,
      hidden: true,
      retired_ms: Date.now() - 60_000,
    });
    const bannerView = render(RetiredWorkerBanner, { worker: retired });
    const cjk = (bannerView.container.textContent ?? '').match(/[\u4e00-\u9fff]+/g) ?? [];
    expect(cjk).toEqual([]);
    bannerView.unmount();
  });
});

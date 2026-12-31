import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { BF_ERRORS } from '@botflow/core/protocol';
import { chatStore } from '../bindings/chat.svelte';
import { clearSidebarTreeExpand, prefsStore } from '../bindings/prefs.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { sidebarTreeStore } from '../bindings/sidebar_tree.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import {
  isForemanBot,
  isProjectDirectorBot,
  workspaceStore,
  type BotItem,
  type ProjectItem,
} from '../bindings/workspace.svelte';
import { normalizeBot, normalizeProject } from '../bindings/workspace_normalizers';
import { applyBotPushEvent } from '../bindings/workspace_push';
import BotAvatar from '../components/common/BotAvatar.svelte';
import HomePane from '../shells/wide/home/HomePane.svelte';
import BotSidebar from '../shells/wide/sidebar/BotSidebar.svelte';
import SessionSwitchModal from '../shells/wide/sidebar/SessionSwitchModal.svelte';
import SidebarProjectTree from '../shells/wide/sidebar/SidebarProjectTree.svelte';
import { buildBotMenuItems } from '../shells/wide/sidebar/sidebar_menu_builder';
import { buildProjectNode } from '../shells/wide/sidebar/sidebar_tree_drag';
import {
  isSidebarDirectorBot,
  isSidebarForemanBot,
  isSidebarLeadBot,
} from '../shells/wide/sidebar/sidebar_tree_expand';
import { mockRpcTransport } from './test_harness';

function decodeParams(bodyBytes: Uint8Array): Record<string, unknown> {
  const parsed = JSON.parse(new TextDecoder().decode(bodyBytes)) as {
    params?: Record<string, unknown>;
  };
  return parsed.params ?? {};
}

function makeProject(overrides: Record<string, unknown> = {}): ProjectItem {
  return normalizeProject({
    id: 1,
    proj_uid: 'proj-hier-1',
    name: 'BotFlow',
    work_dir: '/repo/botflow',
    manager_bot_id: 10,
    ...overrides,
  });
}

function makeBot(overrides: Record<string, unknown> = {}): BotItem {
  return normalizeBot({
    id: 10,
    bot_uid: 'uid-10',
    proj_id: 1,
    name: '一级项目管理',
    role: '一级项目管理',
    vendor: 'claude',
    model: 'claude-sonnet-4-5',
    perm_mode: 'default',
    is_manager: true,
    org_role: 'worker',
    dm_conv_id: 100,
    ...overrides,
  });
}

describe('Slice 2 Desktop/iPad UI: 3-tier hierarchy alignment, star badge, foreman styling, and dual-mode SessionSwitchModal', () => {
  beforeEach(() => {
    cleanup();
    mockRpcTransport(null);
    prefsStore.setLang('zh-CN');
    prefsStore.setHomeCardOrder([]);
    clearSidebarTreeExpand();
    sidebarTreeStore.reset();
    workspaceStore.projects = [];
    workspaceStore.groups = [];
    workspaceStore.roles = [];
    workspaceStore.bots = [];
    chatStore.conversations = [];
    presenceStore.byBot = {};
    tasksStore.tasks = [];
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
    mockRpcTransport(null);
    prefsStore.setLang('zh-CN');
  });

  it('1. Store & normalizers preserve org_role across snapshot/push/update, enforce Tier-1 dedup on createProject, and expose setBotOrgRole', async () => {
    // Snapshot preserves org_role and forces Tier-1 director orgRole='worker'
    workspaceStore.applySnapshot({
      projects: [{ id: 1, proj_uid: 'p1', name: 'BotFlow', manager_bot_id: 10 }],
      bots: [
        { id: 10, proj_id: 1, name: '一级项目管理', org_role: 'foreman', is_manager: true },
        { id: 20, proj_id: 1, name: '波次工头', org_role: 'foreman' },
        { id: 30, proj_id: 1, name: '研发', org_role: 'worker' },
        { id: 31, proj_id: 1, name: '临时分身', ephemeral: true, org_role: 'foreman' },
      ],
    });
    expect(workspaceStore.getBot(10)?.orgRole).toBe('worker');
    expect(workspaceStore.getBot(20)?.orgRole).toBe('foreman');
    expect(workspaceStore.getBot(30)?.orgRole).toBe('worker');
    expect(workspaceStore.getBot(31)?.orgRole).toBe('worker');

    // Push updates org_role cleanly while keeping Tier-1 immutable
    const pushCtx = {
      getProjects: () => workspaceStore.projects,
      setProjects: (next: ProjectItem[]) => { workspaceStore.projects = next; },
      getBots: () => workspaceStore.bots,
      setBots: (next: BotItem[]) => { workspaceStore.bots = next; },
      getRoles: () => workspaceStore.roles,
      setRoles: () => {},
      scheduleSyncReload: () => {},
    };
    applyBotPushEvent({ bot_id: 30, org_role: 'foreman' }, pushCtx);
    expect(workspaceStore.getBot(30)?.orgRole).toBe('foreman');
    applyBotPushEvent({ bot_id: 10, org_role: 'foreman' }, pushCtx);
    expect(workspaceStore.getBot(10)?.orgRole).toBe('worker');

    // setBotOrgRole calls chat.bot.update with org_role, and rejects Tier-1 / ephemeral
    const rpcCalls: Array<{ method: string; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      const params = decodeParams(req.bodyBytes);
      rpcCalls.push({ method: req.method, params });
      if (req.method === 'chat.bot.update') {
        return { ok: true, result: { bot: { id: params.bot_id, org_role: params.org_role } } };
      }
      if (req.method === 'chat.proj.create') {
        return { ok: true, result: { id: 9, proj_uid: 'p9', name: params.name, manager_bot_id: 901, dm_conv_id: 9001 } };
      }
      if (req.method === 'chat.bot.list') {
        return {
          ok: true,
          result: {
            bots: [{ id: 901, proj_id: 9, name: '一级项目管理', role: '一级项目管理', org_role: 'worker', dm_conv_id: 9001 }],
          },
        };
      }
      return { ok: true, result: {} };
    });

    await workspaceStore.setBotOrgRole(30, 'worker');
    expect(workspaceStore.getBot(30)?.orgRole).toBe('worker');
    expect(rpcCalls[0]).toEqual({ method: 'chat.bot.update', params: { id: 30, bot_id: 30, org_role: 'worker' } });
    await expect(workspaceStore.setBotOrgRole(10, 'foreman')).rejects.toThrow();
    await expect(workspaceStore.setBotOrgRole(31, 'foreman')).rejects.toThrow();

    // P0-1 dedup: createProject with server manager_bot_id > 0 NEVER invokes chat.bot.create or chat.proj.update
    rpcCalls.length = 0;
    const createdProj = await workspaceStore.createProject({ name: '新项目', description: '', workspacePath: '/tmp/p9' });
    expect(createdProj.managerBotId).toBe(901);
    expect(rpcCalls.map((c) => c.method)).toEqual(['chat.proj.create', 'chat.bot.list']);
    expect(workspaceStore.getBot(901)?.name).toBe('一级项目管理');
    expect(workspaceStore.getBot(901)?.isManager).toBe(true);
  });

  it('2. D-3 Option A: director/foreman classification ignores name/role strings in sidebar-tree-expand & HomePane', () => {
    const proj = makeProject({ id: 1, manager_bot_id: 10 });
    const director = makeBot({ id: 10, name: '普通名字', role: '任意角色', is_manager: true, org_role: 'worker' });
    const fakeNameBot = makeBot({ id: 20, name: '薄主控总监总管', role: 'Manager Director Lead 主控', is_manager: false, org_role: 'worker' });
    const foreman = makeBot({ id: 30, name: '波次协调', role: '协调', is_manager: false, org_role: 'foreman' });

    expect(isProjectDirectorBot(proj, director)).toBe(true);
    expect(isSidebarDirectorBot(proj, director)).toBe(true);
    expect(isSidebarLeadBot(proj, director)).toBe(false);

    expect(isProjectDirectorBot(proj, fakeNameBot)).toBe(false);
    expect(isForemanBot(proj, fakeNameBot)).toBe(false);
    expect(isSidebarDirectorBot(proj, fakeNameBot)).toBe(false);
    expect(isSidebarForemanBot(proj, fakeNameBot)).toBe(false);
    expect(isSidebarLeadBot(proj, fakeNameBot)).toBe(false);

    expect(isForemanBot(proj, foreman)).toBe(true);
    expect(isSidebarForemanBot(proj, foreman)).toBe(true);

    // HomePane compact mode does NOT promote fakeNameBot to a separate compact card
    workspaceStore.projects = [proj];
    workspaceStore.bots = [director, fakeNameBot];
    prefsStore.setHomeCardOrder(['mode:compact']);
    const homeView = render(HomePane, { scopeProjId: 1 });
    expect(screen.getByTestId('home-compact-card-10')).toBeTruthy();
    expect(screen.getByTestId('home-compact-card-10').querySelector('[data-testid="bot-director-star"]')).toBeNull();
    expect(screen.queryByTestId('home-compact-card-20')).toBeNull();
    expect(screen.getByTestId('home-compact-sub-20')).toBeTruthy();
    homeView.unmount();
  });

  it('3. Tier-1 pinned star leaf, drag-lock, Foreman collapsible style (no star), and 0-foreman small project layout', async () => {
    const proj = makeProject({ id: 1, manager_bot_id: 10 });
    const director = makeBot({ id: 10, name: '一级项目管理', sort_order: 99, is_manager: true, org_role: 'worker' });
    const foreman = makeBot({ id: 20, group_id: 200, name: '波次工头', sort_order: 1, is_manager: false, org_role: 'foreman' });
    const groupedDev = makeBot({ id: 30, group_id: 200, name: '核心研发', sort_order: 0, is_manager: false, org_role: 'worker' });
    const directArch = makeBot({ id: 40, group_id: null, name: '架构师', sort_order: 0, is_manager: false, org_role: 'worker' });

    workspaceStore.projects = [proj];
    workspaceStore.bots = [groupedDev, foreman, directArch, director];
    sidebarTreeStore.setProjExpanded(1, true);
    sidebarTreeStore.setLeadExpanded(20, true);

    const node = buildProjectNode(proj, '');
    expect(node.directorBot?.id).toBe(10);
    expect(node.leads.map((l) => l.lead.id)).toEqual([20]);
    expect(node.leads[0]!.subBots.map((b) => b.id)).toEqual([30]);
    expect(node.directBots.map((b) => b.id)).toEqual([40]);

    const view = render(SidebarProjectTree, {
      activeProjId: 1,
      activeConvId: null,
      searchQuery: '',
      onSelectBot: vi.fn(),
      onSelectConv: vi.fn(),
      onOpenProjectMenu: vi.fn(),
      onOpenProjectQuickAdd: vi.fn(),
      onOpenBotMenu: vi.fn(),
      onOpenGroupConvMenu: vi.fn(),
    });
    await tick();

    // Slot #1 is ALWAYS Tier-1 director, leaf (no chevron), yellow star badge, 一级管理 tag, drag-locked
    const branch = view.container.querySelector('.bf-tree-l2')!;
    const firstChild = branch.firstElementChild as HTMLElement;
    expect(firstChild.getAttribute('data-testid')).toBe('sidebar-director-row-10');
    expect(firstChild.getAttribute('draggable')).toBe('false');
    expect(firstChild.getAttribute('data-drag-locked')).toBe('true');
    expect(screen.queryByTestId('sidebar-lead-toggle-10')).toBeNull();
    expect(screen.getByTestId('sidebar-director-tag-10').textContent).toBe('一级管理');
    expect(screen.getByTestId('sidebar-bot-10').querySelector('[data-testid="bot-director-star"]')).toBeTruthy();

    // Tier-2 Foreman has fold chevron, 二级管理 tag, and NO star badge
    expect(screen.getByTestId('sidebar-lead-toggle-20')).toBeTruthy();
    expect(screen.getByTestId('sidebar-foreman-tag-20').textContent).toBe('二级管理');
    expect(screen.getByTestId('sidebar-bot-20').querySelector('[data-testid="bot-director-star"]')).toBeNull();

    // Workers NEVER have star badge
    expect(screen.getByTestId('sidebar-bot-30').querySelector('[data-testid="bot-director-star"]')).toBeNull();
    expect(screen.getByTestId('sidebar-bot-40').querySelector('[data-testid="bot-director-star"]')).toBeNull();

    // Drag-lock negative test: dragging Foreman(20) over Director(10) sets dropEffect='none' and performs 0 RPCs
    const rpcCalls: string[] = [];
    mockRpcTransport(async (req) => {
      rpcCalls.push(req.method);
      return { ok: true, result: { ok: true } };
    });
    const foremanDragEl = view.container.querySelector('[data-drag-level="lead"][data-drag-id="20"]')!;
    const dt = { effectAllowed: 'all', dropEffect: 'move', setData: vi.fn(), getData: vi.fn() };
    await fireEvent.dragStart(foremanDragEl, { dataTransfer: dt as unknown as DataTransfer });
    await fireEvent.dragOver(firstChild, { dataTransfer: dt as unknown as DataTransfer });
    expect(dt.dropEffect).toBe('none');
    await fireEvent.drop(firstChild, { dataTransfer: dt as unknown as DataTransfer });
    await fireEvent.dragEnd(foremanDragEl);
    expect(rpcCalls).toEqual([]);
    view.unmount();

    // Small-project 0-foreman layout: permanent workers & temp clones render directly under pinned Tier-1 leaf
    const projSmall = makeProject({ id: 2, name: 'SmallProj', manager_bot_id: 210 });
    const dirSmall = makeBot({ id: 210, proj_id: 2, name: '一级项目管理', is_manager: true, org_role: 'worker' });
    const workerSmall = makeBot({ id: 220, proj_id: 2, name: '全栈研发', is_manager: false, org_role: 'worker' });
    const cloneSmall = makeBot({ id: 221, proj_id: 2, name: '全栈研发-2', is_manager: false, ephemeral: true, parent_bot_id: 220, org_role: 'worker' });
    workspaceStore.projects = [projSmall];
    workspaceStore.bots = [dirSmall, workerSmall, cloneSmall];
    sidebarTreeStore.setProjExpanded(2, true);
    const vSmall = render(SidebarProjectTree, {
      activeProjId: 2,
      activeConvId: null,
      searchQuery: '',
      onSelectBot: vi.fn(),
      onSelectConv: vi.fn(),
      onOpenProjectMenu: vi.fn(),
      onOpenProjectQuickAdd: vi.fn(),
      onOpenBotMenu: vi.fn(),
      onOpenGroupConvMenu: vi.fn(),
    });
    await tick();
    expect(screen.getByTestId('sidebar-director-row-210')).toBeTruthy();
    expect(screen.queryByTestId('sidebar-lead-toggle-210')).toBeNull();
    expect(screen.getByTestId('sidebar-bot-220')).toBeTruthy();
    expect(screen.getByTestId('sidebar-bot-221')).toBeTruthy();
    vSmall.unmount();

    // Standalone BotAvatar opt-in star check: hidden by default outside Bot sidebar, shown ONLY when showDirectorStar=true on Tier-1
    workspaceStore.projects = [proj];
    workspaceStore.bots = [director, foreman];
    const avDirDefault = render(BotAvatar, { botId: 10, name: '一级项目管理' });
    expect(avDirDefault.container.querySelector('[data-testid="bot-director-star"]')).toBeNull();
    avDirDefault.unmount();
    const avDirOptIn = render(BotAvatar, { botId: 10, name: '一级项目管理', showDirectorStar: true });
    expect(avDirOptIn.container.querySelector('[data-testid="bot-director-star"]')).toBeTruthy();
    avDirOptIn.unmount();
    const avForemanOptIn = render(BotAvatar, { botId: 20, name: '波次工头', showDirectorStar: true });
    expect(avForemanOptIn.container.querySelector('[data-testid="bot-director-star"]')).toBeNull();
    avForemanOptIn.unmount();
  });

  it('4. Bot ... menu enforces Tier-1 immutability, Foreman toggle on permanent bots, and Switch Session on all active bots', () => {
    const proj = makeProject({ id: 1, manager_bot_id: 10 });
    const director = makeBot({ id: 10, name: '一级项目管理', is_manager: true, org_role: 'worker' });
    const worker = makeBot({ id: 20, name: '前端', is_manager: false, org_role: 'worker' });
    const foreman = makeBot({ id: 21, name: '工头A', is_manager: false, org_role: 'foreman' });
    const tempClone = makeBot({ id: 30, name: '前端-2', is_manager: false, ephemeral: true, org_role: 'worker' });
    workspaceStore.projects = [proj];
    workspaceStore.bots = [director, worker, foreman, tempClone];

    const dirItems = buildBotMenuItems({ projId: 1, bot: director, isManager: true, groupNames: [], onRequestPause: vi.fn() });
    const dirIds = dirItems.map((i) => i.id);
    expect(dirIds).toContain('edit-bot');
    expect(dirIds).toContain('switch-session');
    expect(dirIds).not.toContain('set-manager');
    expect(dirIds).not.toContain('toggle-foreman');
    expect(dirIds).not.toContain('hide-bot');
    expect(dirIds).not.toContain('delete-bot');

    const workerItems = buildBotMenuItems({ projId: 1, bot: worker, isManager: false, groupNames: [], onRequestPause: vi.fn() });
    expect(workerItems.map((i) => i.id)).toContain('toggle-foreman');
    expect(workerItems.map((i) => i.id)).toContain('switch-session');
    expect(workerItems.map((i) => i.id)).not.toContain('set-manager');
    expect(workerItems.find((i) => i.id === 'toggle-foreman')?.label).toBe('设为二级管理');

    const foremanItems = buildBotMenuItems({ projId: 1, bot: foreman, isManager: false, groupNames: [], onRequestPause: vi.fn() });
    expect(foremanItems.find((i) => i.id === 'toggle-foreman')?.label).toBe('取消二级管理');
    expect(foremanItems.find((i) => i.id === 'toggle-foreman')?.checked).toBe(true);

    const tempItems = buildBotMenuItems({ projId: 1, bot: tempClone, isManager: false, groupNames: [], onRequestPause: vi.fn() });
    expect(tempItems.map((i) => i.id)).toContain('switch-session');
    expect(tempItems.map((i) => i.id)).not.toContain('toggle-foreman');
    expect(tempItems.map((i) => i.id)).not.toContain('set-manager');
  });

  it('5. Dual-mode SessionSwitchModal handles handoff/clean, busy wait vs force_cancel (D-5A), offline errors, BotSidebar entry, and en-US zero-CJK', async () => {
    const proj = makeProject({ id: 1, manager_bot_id: 10 });
    const director = makeBot({ id: 10, name: '一级项目管理', dm_conv_id: 100 });
    workspaceStore.projects = [proj];
    workspaceStore.bots = [director];
    sidebarTreeStore.setProjExpanded(1, true);

    const rpcCalls: Array<{ method: string; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      const params = decodeParams(req.bodyBytes);
      rpcCalls.push({ method: req.method, params });
      if (req.method === 'chat.handoff.trigger') {
        return { ok: true, result: { ok: true, mode: params.mode, old_sess: 'old_1', new_sess: 'new_2', deferred: Boolean(params.defer_after_turn) } };
      }
      return { ok: true, result: { items: [] } };
    });

    // A) Idle bot: handoff vs clean
    const onClose = vi.fn();
    const onSwitched = vi.fn();
    const v1 = render(SessionSwitchModal, { bot: director, projId: 1, onClose, onSwitched });
    expect(screen.queryByTestId('session-switch-busy-section')).toBeNull();
    await fireEvent.click(screen.getByTestId('session-switch-mode-clean'));
    await fireEvent.click(screen.getByTestId('session-switch-confirm-btn'));
    await waitFor(() => expect(onClose).toHaveBeenCalledTimes(1));
    expect(rpcCalls).toHaveLength(1);
    expect(rpcCalls[0]).toEqual({
      method: 'chat.handoff.trigger',
      params: {
        bot_id: 10,
        conv_id: 100,
        mode: 'clean',
        reason: 'manual_clean_ui',
        defer_after_turn: true,
        skip_summary: true,
        clear_redlines: true,
        force_cancel: false,
      },
    });
    expect(onSwitched).toHaveBeenCalledTimes(1);
    v1.unmount();

    // B) Busy bot (D-5 Option A): offers wait (default) vs force_cancel
    presenceStore.ingestTopicBot({ bot_id: 10, state: 'STREAMING', presence_seq: 1, can_stop: true });
    rpcCalls.length = 0;
    const v2 = render(SessionSwitchModal, { bot: director, projId: 1, onClose: vi.fn() });
    expect(screen.getByTestId('session-switch-busy-section')).toBeTruthy();
    expect(screen.getByTestId('session-switch-busy-wait').getAttribute('aria-checked')).toBe('true');
    await fireEvent.click(screen.getByTestId('session-switch-busy-force'));
    expect(screen.getByTestId('session-switch-confirm-btn').textContent).toContain('立即中断并切换');
    await fireEvent.click(screen.getByTestId('session-switch-confirm-btn'));
    await waitFor(() => expect(rpcCalls.length).toBe(1));
    expect(rpcCalls[0]!.params).toMatchObject({
      bot_id: 10,
      conv_id: 100,
      mode: 'handoff',
      clear_redlines: false,
      skip_summary: false,
      force_cancel: true,
      defer_after_turn: false,
    });
    v2.unmount();

    // C) Offline error stays in modal and surfaces clear message
    mockRpcTransport(async () => ({
      ok: false,
      error: { code: BF_ERRORS.BF_CHAT_E_EXEC_OFFLINE, name: 'BF_CHAT_E_EXEC_OFFLINE', message: 'offline' },
    }));
    const v3 = render(SessionSwitchModal, { bot: director, projId: 1, onClose: vi.fn() });
    await fireEvent.click(screen.getByTestId('session-switch-confirm-btn'));
    await waitFor(() => expect(screen.getByTestId('session-switch-error').textContent).toContain('执行电脑离线'));
    v3.unmount();

    // D) BotSidebar ... menu -> 更换 Session opens SessionSwitchModal cleanly
    const sb = render(BotSidebar, { activeProjId: 1 });
    await fireEvent.click(screen.getByTestId('sidebar-bot-more-10'));
    await fireEvent.click(screen.getByTestId('ctx-item-switch-session'));
    expect(screen.getByTestId('session-switch-modal')).toBeTruthy();
    sb.unmount();

    // E) English mode zero untranslated CJK in SessionSwitchModal
    prefsStore.setLang('en-US');
    const enDirector = { ...director, name: 'Project Director' };
    workspaceStore.bots = [enDirector];
    const vEn = render(SessionSwitchModal, { bot: enDirector, projId: 1, onClose: vi.fn() });
    const cjk = (vEn.container.textContent ?? '').match(/[\u4e00-\u9fff]+/g) ?? [];
    expect(cjk).toEqual([]);
    vEn.unmount();
  });

  it('6. Tier-1 Director left-alignment removes redundant spacer and sets stair-step CSS indents', async () => {
    const proj = makeProject({ id: 1, manager_bot_id: 10 });
    const director = makeBot({ id: 10, bot_uid: 'uid-dir', name: '一级项目管理', is_manager: true, org_role: 'worker' });
    const foreman = makeBot({ id: 20, bot_uid: 'uid-fm', name: '波次工头', is_manager: false, org_role: 'foreman' });
    const directWorker = makeBot({ id: 30, bot_uid: 'uid-w1', name: '直属研发', is_manager: false, org_role: 'worker' });
    const nestedWorker = makeBot({ id: 31, bot_uid: 'uid-w2', name: '组内研发', is_manager: false, org_role: 'worker', parent_bot_uid: 'uid-fm' });

    workspaceStore.projects = [proj];
    workspaceStore.bots = [director, foreman, directWorker, nestedWorker];
    sidebarTreeStore.setProjExpanded(1, true);
    sidebarTreeStore.setLeadExpanded(20, true);

    const view = render(SidebarProjectTree, {
      activeProjId: 1,
      activeConvId: null,
      searchQuery: '',
      onSelectBot: vi.fn(),
      onSelectConv: vi.fn(),
      onOpenProjectMenu: vi.fn(),
      onOpenProjectQuickAdd: vi.fn(),
      onOpenBotMenu: vi.fn(),
      onOpenGroupConvMenu: vi.fn(),
    });
    await tick();

    // Director row MUST NOT contain redundant .bf-tree-lead-spacer
    const dirRow = screen.getByTestId('sidebar-director-row-10');
    expect(dirRow.querySelector('.bf-tree-lead-spacer')).toBeNull();
    // CSS stair-step rules keep Director furthest left, direct Tier-3 indented right of Director, nested L3 further right
    const fsId = ['node', 'fs'].join(':');
    const fsMod = (await import(/* @vite-ignore */ fsId)) as { readFileSync: (p: string, enc: 'utf8') => string };
    const botSidebarCssSrc = `${fsMod.readFileSync('src/shells/wide/sidebar/bot_sidebar.css', 'utf8')}\n${fsMod.readFileSync('src/shells/wide/sidebar/bot_sidebar_items.css', 'utf8')}`;
    expect(botSidebarCssSrc).toMatch(/\.bf-tree-director-wrap\s*\{[^}]*padding-left:\s*0;/);
    expect(botSidebarCssSrc).toMatch(/\.bf-tree-director-wrap\s+\.bf-tree-lead-btn\s*\{[^}]*padding-left:\s*2px;/);
    expect(botSidebarCssSrc).toMatch(/\.bf-tree-direct-list\s*\{[^}]*padding-left:\s*10px;/);
    expect(botSidebarCssSrc).toContain('.bf-tree-lead-wrap.is-drop-into');
    view.unmount();
  });

  it('7. Permanent Tier-3 移至 menu lists Tier-2 Foremen & 项目直属, updates parent_bot_uid, and demoting Foreman detaches children', async () => {
    const proj = makeProject({ id: 1, manager_bot_id: 10 });
    const director = makeBot({ id: 10, bot_uid: 'uid-dir', name: '一级项目管理', is_manager: true, org_role: 'worker' });
    const foremanA = makeBot({ id: 20, bot_uid: 'uid-fa', name: '研发工头', is_manager: false, org_role: 'foreman', sort_order: 0 });
    const foremanB = makeBot({ id: 21, bot_uid: 'uid-fb', name: '测试工头', is_manager: false, org_role: 'foreman', sort_order: 1 });
    const worker = makeBot({ id: 30, bot_uid: 'uid-w', name: '核心研发', is_manager: false, org_role: 'worker' });
    const tempClone = makeBot({ id: 31, bot_uid: 'uid-t', name: '核心研发-2', is_manager: false, ephemeral: true, parent_bot_uid: 'uid-w', org_role: 'worker' });

    workspaceStore.projects = [proj];
    workspaceStore.bots = [director, foremanA, foremanB, worker, tempClone];

    const rpcCalls: Array<{ method: string; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      const params = decodeParams(req.bodyBytes);
      rpcCalls.push({ method: req.method, params });
      return { ok: true, result: { bot: { id: params.bot_id, ...params } } };
    });

    // Initially worker is in directBots (unattached)
    expect(buildProjectNode(proj, '').directBots.map((b) => b.id)).toEqual([30, 31]);

    // Build menu for worker -> 移至 lists both foremen + 项目直属 (checked) + divider + groups
    const workerMenu = buildBotMenuItems({ projId: 1, bot: worker, isManager: false, groupNames: ['核心'], onRequestPause: vi.fn() });
    const moveMenu = workerMenu.find((i) => i.id === 'move-to');
    expect(moveMenu?.children?.map((c) => c.id)).toEqual([
      'move-to-foreman-20',
      'move-to-foreman-21',
      'move-to-project-direct',
      'move-foreman-div',
      'move-to-默认',
      'move-to-核心',
      'move-div',
      'move-new-group',
    ]);
    expect(moveMenu?.children?.find((c) => c.id === 'move-to-project-direct')?.checked).toBe(true);

    // Foremen & ephemeral workers do NOT get foreman-assignment choices
    const foremanMenu = buildBotMenuItems({ projId: 1, bot: foremanA, isManager: false, groupNames: [], onRequestPause: vi.fn() });
    expect(foremanMenu.find((i) => i.id === 'move-to')?.children?.some((c) => c.id.startsWith('move-to-foreman-'))).toBe(false);
    const tempMenu = buildBotMenuItems({ projId: 1, bot: tempClone, isManager: false, groupNames: [], onRequestPause: vi.fn() });
    expect(tempMenu.find((i) => i.id === 'move-to')?.children?.some((c) => c.id.startsWith('move-to-foreman-'))).toBe(false);

    // Click 归属：研发工头 -> calls chat.bot.update with parent_bot_uid='uid-fa' & nests worker (+ its temp clone) under foremanA
    moveMenu?.children?.find((c) => c.id === 'move-to-foreman-20')?.onClick?.();
    await waitFor(() => expect(workspaceStore.getBot(30)?.parentBotUid).toBe('uid-fa'));
    expect(rpcCalls[0]).toEqual({ method: 'chat.bot.update', params: { id: 30, bot_id: 30, parent_bot_uid: 'uid-fa' } });
    const nestedNode = buildProjectNode(proj, '');
    expect(nestedNode.leads.find((l) => l.lead.id === 20)?.subBots.map((b) => b.id)).toEqual([30, 31]);
    expect(nestedNode.directBots).toEqual([]);

    // Re-open menu -> foremanA is checked; click 项目直属 -> clears parent_bot_uid='' & returns to directBots
    const menuAfter = buildBotMenuItems({ projId: 1, bot: workspaceStore.getBot(30)!, isManager: false, groupNames: [], onRequestPause: vi.fn() });
    expect(menuAfter.find((i) => i.id === 'move-to')?.children?.find((c) => c.id === 'move-to-foreman-20')?.checked).toBe(true);
    menuAfter.find((i) => i.id === 'move-to')?.children?.find((c) => c.id === 'move-to-project-direct')?.onClick?.();
    await waitFor(() => expect(workspaceStore.getBot(30)?.parentBotUid).toBe(''));
    expect(rpcCalls[1]).toEqual({ method: 'chat.bot.update', params: { id: 30, bot_id: 30, parent_bot_uid: '' } });
    expect(buildProjectNode(proj, '').directBots.map((b) => b.id)).toEqual([30, 31]);

    // Assign back to foremanA, then demote foremanA -> worker auto-detaches
    await workspaceStore.updateBot(30, { parentBotUid: 'uid-fa' });
    expect(workspaceStore.getBot(30)?.parentBotUid).toBe('uid-fa');
    await workspaceStore.setBotOrgRole(20, 'worker');
    expect(workspaceStore.getBot(30)?.parentBotUid).toBe('');
    expect(workspaceStore.getBot(30)?.parentBotId).toBeNull();
  });

  it('8. Drag-and-drop permanent Tier-3 onto Tier-2 Foreman nests with is-drop-into ring, and dragging onto project header/direct area detaches (cross-project blocked)', async () => {
    const proj1 = makeProject({ id: 1, name: 'Proj1', manager_bot_id: 10 });
    const proj2 = makeProject({ id: 2, proj_uid: 'proj-hier-2', name: 'Proj2', manager_bot_id: 210 });
    const dir1 = makeBot({ id: 10, proj_id: 1, bot_uid: 'uid-d1', name: '总监1', is_manager: true, org_role: 'worker' });
    const fm1 = makeBot({ id: 20, proj_id: 1, bot_uid: 'uid-f1', name: '工头1', is_manager: false, org_role: 'foreman', sort_order: 0 });
    const fm2 = makeBot({ id: 21, proj_id: 1, bot_uid: 'uid-f2', name: '工头2', is_manager: false, org_role: 'foreman', sort_order: 1 });
    const w1 = makeBot({ id: 30, proj_id: 1, bot_uid: 'uid-w1', name: '后端研发', is_manager: false, org_role: 'worker', sort_order: 0 });
    const w2 = makeBot({ id: 31, proj_id: 1, bot_uid: 'uid-w2', name: '前端研发', is_manager: false, org_role: 'worker', sort_order: 1 });
    const dir2 = makeBot({ id: 210, proj_id: 2, bot_uid: 'uid-d2', name: '总监2', is_manager: true, org_role: 'worker' });
    const p2Fm = makeBot({ id: 220, proj_id: 2, bot_uid: 'uid-p2f', name: '跨项目工头', is_manager: false, org_role: 'foreman' });

    workspaceStore.projects = [proj1, proj2];
    workspaceStore.bots = [dir1, fm1, fm2, w1, w2, dir2, p2Fm];
    sidebarTreeStore.setProjExpanded(1, true);
    sidebarTreeStore.setProjExpanded(2, true);
    sidebarTreeStore.setLeadExpanded(20, false);

    const rpcCalls: Array<{ method: string; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      const params = decodeParams(req.bodyBytes);
      rpcCalls.push({ method: req.method, params });
      return { ok: true, result: { ok: true } };
    });

    const view = render(SidebarProjectTree, {
      activeProjId: 1,
      activeConvId: null,
      searchQuery: '',
      onSelectBot: vi.fn(),
      onSelectConv: vi.fn(),
      onOpenProjectMenu: vi.fn(),
      onOpenProjectQuickAdd: vi.fn(),
      onOpenBotMenu: vi.fn(),
      onOpenGroupConvMenu: vi.fn(),
    });
    await tick();
    rpcCalls.length = 0;

    const makeDt = () => ({ effectAllowed: 'all', dropEffect: 'none', setData: vi.fn(), getData: vi.fn() });

    // A) Drag direct w1(30) onto collapsed fm1(20) -> highlights is-drop-into, updates parent_bot_uid='uid-f1', auto-expands fm1
    const w1Row = view.container.querySelector('[data-drag-level="sub"][data-drag-id="30"]')!;
    const fm1Row = view.container.querySelector('[data-drag-level="lead"][data-drag-id="20"]')!;
    const dt1 = makeDt();
    await fireEvent.dragStart(w1Row, { dataTransfer: dt1 as unknown as DataTransfer });
    await fireEvent.dragOver(fm1Row, { dataTransfer: dt1 as unknown as DataTransfer });
    await tick();
    expect(dt1.dropEffect).toBe('move');
    expect(fm1Row.classList.contains('is-drop-into')).toBe(true);
    await fireEvent.drop(fm1Row, { dataTransfer: dt1 as unknown as DataTransfer });
    await fireEvent.dragEnd(w1Row, { dataTransfer: dt1 as unknown as DataTransfer });
    await waitFor(() => expect(workspaceStore.getBot(30)?.parentBotUid).toBe('uid-f1'));
    expect(rpcCalls.filter((c) => c.method === 'chat.bot.update')).toEqual([
      { method: 'chat.bot.update', params: { id: 30, bot_id: 30, parent_bot_uid: 'uid-f1' } },
    ]);
    expect(sidebarTreeStore.leadExpandOverrides[20]).toBe(true);

    // B) Cross-project drag: w1(proj 1) onto p2Fm(220, proj 2) -> blocked (dropEffect='none', 0 RPC)
    await tick();
    rpcCalls.length = 0;
    const w1NestedRow = view.container.querySelector('[data-drag-level="sub"][data-drag-id="30"]')!;
    const p2FmRow = view.container.querySelector('[data-drag-level="lead"][data-drag-id="220"]')!;
    const dtCross = makeDt();
    await fireEvent.dragStart(w1NestedRow, { dataTransfer: dtCross as unknown as DataTransfer });
    await fireEvent.dragOver(p2FmRow, { dataTransfer: dtCross as unknown as DataTransfer });
    expect(dtCross.dropEffect).toBe('none');
    expect(p2FmRow.classList.contains('is-drop-into')).toBe(false);
    await fireEvent.drop(p2FmRow, { dataTransfer: dtCross as unknown as DataTransfer });
    await fireEvent.dragEnd(w1NestedRow, { dataTransfer: dtCross as unknown as DataTransfer });
    expect(rpcCalls.filter((c) => c.method === 'chat.bot.update')).toEqual([]);

    // C) Drag nested w1(30) onto its own project header (proj 1) -> lights is-drop-into & detaches (parent_bot_uid='')
    const proj1Row = view.container.querySelector('[data-drag-level="project"][data-drag-id="1"]')!;
    const dtDetach = makeDt();
    await fireEvent.dragStart(w1NestedRow, { dataTransfer: dtDetach as unknown as DataTransfer });
    await fireEvent.dragOver(proj1Row, { dataTransfer: dtDetach as unknown as DataTransfer });
    await tick();
    expect(dtDetach.dropEffect).toBe('move');
    expect(proj1Row.classList.contains('is-drop-into')).toBe(true);
    await fireEvent.drop(proj1Row, { dataTransfer: dtDetach as unknown as DataTransfer });
    await fireEvent.dragEnd(w1NestedRow, { dataTransfer: dtDetach as unknown as DataTransfer });
    await waitFor(() => expect(workspaceStore.getBot(30)?.parentBotUid).toBe(''));
    expect(rpcCalls.filter((c) => c.method === 'chat.bot.update')).toEqual([
      { method: 'chat.bot.update', params: { id: 30, bot_id: 30, parent_bot_uid: '' } },
    ]);

    // D) Nest w1 under fm2(21), then drag onto .bf-tree-direct-list -> detaches back to directBots
    await workspaceStore.updateBot(30, { parentBotUid: 'uid-f2' });
    sidebarTreeStore.setLeadExpanded(21, true);
    await tick();
    rpcCalls.length = 0;
    const w1UnderFm2 = view.container.querySelector('[data-drag-level="sub"][data-drag-id="30"]')!;
    const directList = view.container.querySelector('.bf-tree-direct-list')!;
    const dtDirect = makeDt();
    await fireEvent.dragStart(w1UnderFm2, { dataTransfer: dtDirect as unknown as DataTransfer });
    await fireEvent.dragOver(directList, { dataTransfer: dtDirect as unknown as DataTransfer });
    await tick();
    expect(dtDirect.dropEffect).toBe('move');
    expect(directList.classList.contains('is-drop-into')).toBe(true);
    await fireEvent.drop(directList, { dataTransfer: dtDirect as unknown as DataTransfer });
    await fireEvent.dragEnd(w1UnderFm2, { dataTransfer: dtDirect as unknown as DataTransfer });
    await waitFor(() => expect(workspaceStore.getBot(30)?.parentBotUid).toBe(''));
    expect(rpcCalls.filter((c) => c.method === 'chat.bot.update')).toEqual([
      { method: 'chat.bot.update', params: { id: 30, bot_id: 30, parent_bot_uid: '' } },
    ]);
    view.unmount();
  });
});

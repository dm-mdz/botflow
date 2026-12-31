import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it } from 'vitest';
import { InteractionRegistry } from '../lib/interaction_registry';
import { chatStore } from '../bindings/chat.svelte';
import { clusterStore, type ClusterNode } from '../bindings/cluster.svelte';
import { clearSidebarTreeExpand } from '../bindings/prefs.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { routerStore } from '../bindings/router.svelte';
import { sidebarTreeStore } from '../bindings/sidebar_tree.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { normalizeTodoItem, todosStore } from '../bindings/todos.svelte';
import { workspaceStore, type BotItem, type ProjectItem } from '../bindings/workspace.svelte';
import InteractionHost from '../components/chat/InteractionHost.svelte';
import ApprovalTodoCard from '../components/chat/cards/ApprovalTodoCard.svelte';
import SecureStoreCard from '../components/chat/cards/SecureStoreCard.svelte';
import StructuredQuestionCard from '../components/chat/cards/StructuredQuestionCard.svelte';
import TakeOverCard from '../components/chat/cards/TakeOverCard.svelte';
import { ensureBuiltinInteractions } from '../components/chat/register_builtin_interactions';
import SidebarProjectTree from '../shells/wide/sidebar/SidebarProjectTree.svelte';
import DeviceSquareCard from '../components/workbench/workbench/DeviceSquareCard.svelte';
import TakeoverSurface from '../components/workbench/workbench/TakeoverSurface.svelte';
import { resolveDefaultRemoteDeviceId } from '../components/workbench/workbench/workbench_pane_helpers';
import { mockRpcTransport } from './test_harness';

function makeProject(id: number, name: string, managerBotId: number): ProjectItem {
  return {
    id,
    projUid: `proj-${id}`,
    name,
    description: '',
    workspacePath: `/repo/${id}`,
    archived: false,
    managerBotId,
    stages: [],
    homeModulesOrder: [],
  };
}

function makeBot(
  id: number,
  projId: number,
  name: string,
  isManager: boolean,
  orgRole: 'worker' | 'foreman' = 'worker',
  parentBotUid = '',
): BotItem {
  return {
    id,
    botUid: `bot-uid-${id}`,
    projId,
    groupId: null,
    name,
    role: isManager ? '一级项目管理' : orgRole === 'foreman' ? '工头' : '研发',
    vendor: 'claude',
    model: 'claude-sonnet-4-5',
    reasoningTier: 'medium',
    permMode: 'default',
    isManager,
    orgRole,
    parentBotUid,
    sortOrder: id,
    hidden: false,
    pinned: false,
    handoffSummary: '',
    execDeviceId: 'dev-local',
    bindEpoch: 1,
    extraDirs: [],
  };
}

function makeNode(overrides: Partial<ClusterNode> & { deviceId: string }): ClusterNode {
  return {
    name: overrides.deviceId,
    osLabel: 'macOS',
    platform: 'darwin',
    deviceType: 'desktop',
    deviceFormFactor: 'desktop',
    roleTier: 20,
    isPrimary: false,
    remoteControlAllowed: true,
    harnessCaps: {},
    online: true,
    isLocal: false,
    rttMs: 8,
    addrLan: '192.168.1.50',
    ...overrides,
  };
}

async function readTextRel(relPath: string): Promise<string> {
  const fsModName = ['node', 'fs'].join(':');
  const fsMod = (await import(/* @vite-ignore */ fsModName)) as {
    readFileSync: (p: string, enc: string) => string;
  };
  return fsMod.readFileSync(relPath, 'utf8');
}

describe('BF-556 / BF-557 / BF-558: Desktop UI polish regression suite', () => {
  beforeEach(() => {
    cleanup();
    workspaceStore.projects = [];
    workspaceStore.bots = [];
    chatStore.conversations = [];
    todosStore.items = [];
    tasksStore.decisions = [];
    clusterStore.nodes = [];
    clusterStore.status = {
      ...clusterStore.status,
      localDeviceId: '',
      remoteControlEnabled: true,
    };
    presenceStore.byBot = {};
    routerStore.secureStoreTodoId = null;
    clearSidebarTreeExpand();
    sidebarTreeStore.reset();
  });

  afterEach(() => {
    cleanup();
  });

  it('BF-556: SidebarProjectTree preserves expanded projects & leads across activeProjId switches and toggles nodes independently', async () => {
    mockRpcTransport(async () => ({ ok: true, result: { items: [], conversations: [] } }));

    workspaceStore.projects = [
      makeProject(1, 'Alpha 项目', 101),
      makeProject(2, 'Beta 项目', 201),
    ];
    workspaceStore.bots = [
      makeBot(101, 1, 'Alpha主控', true),
      makeBot(105, 1, 'Alpha工头', false, 'foreman'),
      makeBot(102, 1, 'Alpha研发', false, 'worker', 'bot-uid-105'),
      makeBot(201, 2, 'Beta主控', true),
      makeBot(205, 2, 'Beta工头', false, 'foreman'),
      makeBot(202, 2, 'Beta测试', false, 'worker', 'bot-uid-205'),
    ];

    const noop = (): void => undefined;
    const view = render(SidebarProjectTree, {
      activeProjId: 1,
      activeConvId: null,
      searchQuery: '',
      onSelectBot: noop,
      onSelectConv: noop,
      onOpenProjectMenu: noop,
      onOpenProjectQuickAdd: noop,
      onOpenBotMenu: noop,
      onOpenGroupConvMenu: noop,
    });

    // Initial render expands active project 1 and its primary foreman 105; project 2 starts collapsed
    // Tier-1 director 101 is always a pinned leaf (no fold chevron).
    expect(screen.getByTestId('sidebar-bot-101')).toBeTruthy();
    expect(screen.queryByTestId('sidebar-lead-toggle-101')).toBeNull();
    expect(screen.getByTestId('sidebar-bot-105')).toBeTruthy();
    expect(screen.getByTestId('sidebar-bot-102')).toBeTruthy();
    expect(screen.queryByTestId('sidebar-bot-201')).toBeNull();

    // Manually expand project 2 and its primary foreman 205
    await fireEvent.click(screen.getByTestId('sidebar-proj-toggle-2'));
    expect(screen.getByTestId('sidebar-bot-201')).toBeTruthy();
    expect(screen.getByTestId('sidebar-bot-205')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('sidebar-lead-toggle-205'));
    expect(screen.getByTestId('sidebar-bot-202')).toBeTruthy();

    // Switching activeProjId to 2 MUST NOT auto-collapse project 1 or foreman 105
    await view.rerender({
      activeProjId: 2,
      activeConvId: null,
      searchQuery: '',
      onSelectBot: noop,
      onSelectConv: noop,
      onOpenProjectMenu: noop,
      onOpenProjectQuickAdd: noop,
      onOpenBotMenu: noop,
      onOpenGroupConvMenu: noop,
    });
    expect(screen.getByTestId('sidebar-bot-101')).toBeTruthy();
    expect(screen.getByTestId('sidebar-bot-102')).toBeTruthy();
    expect(screen.getByTestId('sidebar-bot-201')).toBeTruthy();
    expect(screen.getByTestId('sidebar-bot-202')).toBeTruthy();

    // Switching activeProjId back to 1 MUST NOT auto-collapse project 2 or foreman 205
    await view.rerender({
      activeProjId: 1,
      activeConvId: null,
      searchQuery: '',
      onSelectBot: noop,
      onSelectConv: noop,
      onOpenProjectMenu: noop,
      onOpenProjectQuickAdd: noop,
      onOpenBotMenu: noop,
      onOpenGroupConvMenu: noop,
    });
    expect(screen.getByTestId('sidebar-bot-102')).toBeTruthy();
    expect(screen.getByTestId('sidebar-bot-202')).toBeTruthy();

    // Clicking project 1 toggle collapses ONLY project 1; project 2 stays expanded
    await fireEvent.click(screen.getByTestId('sidebar-proj-toggle-1'));
    expect(screen.queryByTestId('sidebar-bot-101')).toBeNull();
    expect(screen.getByTestId('sidebar-bot-201')).toBeTruthy();
    expect(screen.getByTestId('sidebar-bot-202')).toBeTruthy();

    // Clicking foreman 205 toggle collapses ONLY foreman 205's sub-bots
    await fireEvent.click(screen.getByTestId('sidebar-lead-toggle-205'));
    expect(screen.getByTestId('sidebar-bot-201')).toBeTruthy();
    expect(screen.getByTestId('sidebar-bot-205')).toBeTruthy();
    expect(screen.queryByTestId('sidebar-bot-202')).toBeNull();

    view.unmount();

    const treeSource = await readTextRel('src/shells/wide/sidebar/SidebarProjectTree.svelte');
    expect(treeSource.split('\n').length).toBeLessThanOrEqual(600);
  });

  it('BF-557: hides remote connect button on local DeviceSquareCard, picks remote default device, and guards TakeoverSurface against local/empty self-connect', async () => {
    const localNode = makeNode({ deviceId: 'dev-mac-local', name: 'Mac-Mini', isLocal: true, online: true });
    const remoteOffline = makeNode({ deviceId: 'dev-win-off', name: 'Win-Off', isLocal: false, online: false });
    const remoteOnline = makeNode({ deviceId: 'dev-win-on', name: 'Win-Online', isLocal: false, online: true });

    // 1. DeviceSquareCard hides button for local, shows button for remote
    const localView = render(DeviceSquareCard, {
      node: localNode,
      managed: true,
      isCurrent: true,
      onToggleManaged: () => undefined,
      onConnect: () => undefined,
    });
    expect(screen.queryByTestId('device-connect-btn-dev-mac-local')).toBeNull();
    localView.unmount();

    const remoteView = render(DeviceSquareCard, {
      node: remoteOnline,
      managed: false,
      onToggleManaged: () => undefined,
      onConnect: () => undefined,
    });
    expect(screen.getByTestId('device-connect-btn-dev-win-on').textContent).toContain('远程控制连接');
    remoteView.unmount();

    // 2. resolveDefaultRemoteDeviceId priority: explicit > online remote > any remote > ''
    clusterStore.status = { ...clusterStore.status, localDeviceId: 'dev-mac-local' };
    clusterStore.nodes = [localNode, remoteOffline, remoteOnline];
    expect(resolveDefaultRemoteDeviceId('dev-explicit')).toBe('dev-explicit');
    expect(resolveDefaultRemoteDeviceId()).toBe('dev-win-on');

    clusterStore.nodes = [localNode, remoteOffline];
    expect(resolveDefaultRemoteDeviceId()).toBe('dev-win-off');

    clusterStore.nodes = [localNode];
    expect(resolveDefaultRemoteDeviceId()).toBe('');

    // 3. TakeoverSurface shows friendly notice and emits 0 RPCs for empty, dev_local, or local node
    const rpcCalls: string[] = [];
    mockRpcTransport(async (req) => {
      rpcCalls.push(req.method);
      return { ok: true, result: { allow_desktop_takeover: true } };
    });

    for (const badId of ['', 'dev_local', 'dev-mac-local']) {
      const tk = render(TakeoverSurface, { projId: 1, targetDeviceId: badId });
      await tick();
      expect(screen.getByTestId('takeover-local-empty-notice').textContent).toContain(
        '当前暂无可远程连接的其他设备（本机无需远程控制自己）',
      );
      expect(screen.queryByTestId('takeover-connect-btn')).toBeNull();
      tk.unmount();
    }
    expect(rpcCalls).toEqual([]);

    const takeoverSource = await readTextRel('src/components/workbench/workbench/TakeoverSurface.svelte');
    expect(takeoverSource.split('\n').length).toBeLessThanOrEqual(600);
  });

  it('BF-558: InteractionHost renders 1/N stepper for >=2 items, auto-clamps on resolution, and compact cards keep all testids & single-bar question footer', async () => {
    mockRpcTransport(async () => ({ ok: true, result: { ok: true } }));

    const t1 = normalizeTodoItem({
      todo_id: 'td-1',
      proj_id: 1,
      conv_id: 90,
      kind: 'acp_perm',
      title: '执行 pnpm test',
      command: 'pnpm --dir clients/desktop/ui test',
    })!;
    const t2 = normalizeTodoItem({
      todo_id: 'td-2',
      proj_id: 1,
      conv_id: 90,
      kind: 'cua_takeover',
      title: '完成登录验证',
      detail: '请在右侧窗口完成扫码后点我完成了',
    })!;
    const t3 = normalizeTodoItem({
      todo_id: 'td-3',
      proj_id: 1,
      conv_id: 90,
      kind: 'secure_input',
      title: '录入 API Key',
      vault_key: 'openai_prod_key',
    })!;

    const reg = new InteractionRegistry();
    ensureBuiltinInteractions(reg);

    // Single item -> no stepper bar
    todosStore.items = [t1];
    const singleHost = render(InteractionHost, {
      projId: 1,
      convId: 90,
      registry: reg,
      onOpenWorkbenchTab: () => undefined,
    });
    expect(screen.queryByTestId('interaction-stepper')).toBeNull();
    expect(screen.getByTestId('approval-card-td-1')).toBeTruthy();
    singleHost.unmount();

    // 3 items -> renders 1 / 3 stepper, only 1 card mounted at a time
    todosStore.items = [t1, t2, t3];
    const multiHost = render(InteractionHost, {
      projId: 1,
      convId: 90,
      registry: reg,
      onOpenWorkbenchTab: () => undefined,
    });
    expect(screen.getByTestId('interaction-stepper')).toBeTruthy();
    expect(screen.getByTestId('interaction-stepper-total').textContent).toContain('3');
    expect(screen.getByTestId('interaction-stepper-counter').textContent?.trim()).toBe('1 / 3');
    expect(screen.getByTestId('approval-card-td-1')).toBeTruthy();
    expect(screen.queryByTestId('takeover-card-td-2')).toBeNull();
    expect(screen.queryByTestId('secure-store-card-td-3')).toBeNull();

    // Step Next -> 2 / 3 (TakeOverCard)
    await fireEvent.click(screen.getByTestId('interaction-stepper-next'));
    expect(screen.getByTestId('interaction-stepper-counter').textContent?.trim()).toBe('2 / 3');
    expect(screen.getByTestId('takeover-card-td-2')).toBeTruthy();
    expect(screen.getByTestId('takeover-title-td-2')).toBeTruthy();
    expect(screen.getByTestId('takeover-sub-td-2')).toBeTruthy();
    expect(screen.getByTestId('takeover-skip-td-2')).toBeTruthy();
    expect(screen.getByTestId('takeover-done-td-2')).toBeTruthy();
    expect(screen.getByTestId('takeover-open-td-2')).toBeTruthy();

    // Step Next -> 3 / 3 (SecureStoreCard)
    await fireEvent.click(screen.getByTestId('interaction-stepper-next'));
    expect(screen.getByTestId('interaction-stepper-counter').textContent?.trim()).toBe('3 / 3');
    expect(screen.getByTestId('secure-store-card-td-3')).toBeTruthy();
    expect(screen.getByTestId('secure-store-open-td-3')).toBeTruthy();

    // Removing the last item while viewing 3 / 3 clamps activeIndex to 2 / 2 (td-2)
    todosStore.items = [t1, t2];
    await waitFor(() => {
      expect(screen.getByTestId('interaction-stepper-counter').textContent?.trim()).toBe('2 / 2');
      expect(screen.getByTestId('takeover-card-td-2')).toBeTruthy();
    });

    // Step Prev -> 1 / 2 (td-1), resolving td-1 collapses stepper and shows only td-2
    await fireEvent.click(screen.getByTestId('interaction-stepper-prev'));
    expect(screen.getByTestId('interaction-stepper-counter').textContent?.trim()).toBe('1 / 2');
    await fireEvent.click(screen.getByTestId('approval-allow-td-1'));
    await waitFor(() => {
      expect(screen.queryByTestId('interaction-stepper')).toBeNull();
      expect(screen.getByTestId('takeover-card-td-2')).toBeTruthy();
    });
    multiHost.unmount();

    // StructuredQuestionCard merges free-text input & submit button in single bottom bar
    const qView = render(StructuredQuestionCard, {
      decision: {
        id: 558,
        projId: 1,
        question: '选择默认分支策略',
        options: ['Squash Merge', 'Rebase'],
        status: 'OPEN',
      },
    });
    const footBar = screen.getByTestId('structured-foot-bar');
    expect(footBar.querySelector('[data-testid="structured-free-text"]')).toBeTruthy();
    expect(footBar.querySelector('[data-testid="structured-submit-btn"]')).toBeTruthy();
    qView.unmount();

    // Compact cards standalone smoke (ApprovalTodoCard / TakeOverCard / SecureStoreCard)
    const apView = render(ApprovalTodoCard, { todo: t1 });
    expect(screen.getByTestId('approval-card-td-1').classList.contains('is-compact')).toBe(true);
    apView.unmount();

    const toView = render(TakeOverCard, { todo: t2 });
    expect(screen.getByTestId('takeover-card-td-2').classList.contains('is-compact')).toBe(true);
    toView.unmount();

    const secView = render(SecureStoreCard, { todo: t3 });
    expect(screen.getByTestId('secure-store-card-td-3').classList.contains('is-compact')).toBe(true);
    secView.unmount();

    // CSS compact token verification
    const chatCss = await readTextRel('src/components/chat/chat_pane.css');
    const cardCss = await readTextRel('src/components/chat/cards/chat_approval_cards.css');
    expect(chatCss).toContain('max-width: 680px;');
    expect(cardCss).toContain('padding: 10px 12px;');
    expect(cardCss).toContain('width: 20px;');
    expect(cardCss).toContain('padding: 4px 11px;');
  });
});

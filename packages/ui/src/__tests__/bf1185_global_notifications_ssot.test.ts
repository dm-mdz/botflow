// @vitest-environment jsdom
import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { approvalSelection } from '../app/approval_selection.svelte';
import { routerStore } from '../bindings/router.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { todosStore } from '../bindings/todos.svelte';
import { workspaceStore, type BotItem, type ProjectItem } from '../bindings/workspace.svelte';
import ApprovalsCenterPane from '../components/workbench/tasks/ApprovalsCenterPane.svelte';
import CompactShell from '../shells/compact/CompactShell.svelte';
import BotSidebar from '../shells/wide/sidebar/BotSidebar.svelte';
import { mockHostBridge, mockRpcTransport, resetTestHarness } from './test_harness';

function makeProject(id: number, name: string, managerBotId: number): ProjectItem {
  return {
    id,
    projUid: `proj_${id}`,
    name,
    description: '',
    workspacePath: `/workspace/p${id}`,
    archived: false,
    managerBotId,
    stages: [],
    homeModulesOrder: [],
  };
}

function makeBot(id: number, projId: number, name: string): BotItem {
  return {
    id,
    botUid: `bot_${id}`,
    projId,
    name,
    vendor: 'claude',
    model: 'claude-sonnet-4',
    reasoningTier: 'medium',
    approvalMode: 'default',
    roleTier: 'director',
    dmConvId: 3000 + id,
    sortOrder: id,
    hidden: false,
    retired: false,
    isDefault: true,
  } as unknown as BotItem;
}

describe('P1 BF-1185 (#1520): Global Pending Bell Badge & ApprovalsCenterPane SSOT Parity', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    approvalSelection.reset();
    mockHostBridge({ apiBaseUrl: 'http://127.0.0.1:41688', formFactor: 'phone', hostPlatform: 'ios' });
    mockRpcTransport(async () => ({ ok: true, result: {} }));
    workspaceStore.projects = [
      makeProject(1, 'code', 101),
      makeProject(2, '小助理', 201),
    ];
    workspaceStore.bots = [
      makeBot(101, 1, 'Code Director'),
      makeBot(201, 2, '小助理主控'),
    ];
    routerStore.projId = 1;
    routerStore.activePane = 'home';
    routerStore.convId = 0;
  });

  afterEach(() => {
    cleanup();
    approvalSelection.reset();
    mockHostBridge(null);
    mockRpcTransport(null);
    vi.restoreAllMocks();
  });

  it('(a)-(d) When activeProjId=1 (code) has 0 items and projId=2 (小助理) has 5 pending items, BotSidebar & CompactShell bell BOTH show 5, ApprovalsCenterPane renders ALL 5 with 小助理 badge, and tapping jumps to projId=2', async () => {
    todosStore.items = [
      { id: 'todo-201', projId: 2, convId: 3201, botId: 201, kind: 'approval', title: '批准执行脚本 #1', detail: '来自小助理', createdAtMs: 1001 } as never,
      { id: 'todo-202', projId: 2, convId: 3201, botId: 201, kind: 'approval', title: '批准执行脚本 #2', detail: '来自小助理', createdAtMs: 1002 } as never,
      { id: 'todo-203', projId: 2, convId: 3201, botId: 201, kind: 'approval', title: '批准执行脚本 #3', detail: '来自小助理', createdAtMs: 1003 } as never,
      // Mirror todo of OPEN decision 901 -> deduped cleanly (must NOT count as 6!)
      { id: 'dec:901', projId: 2, convId: 3201, botId: 201, kind: 'decision', title: '方案确认 #1', detail: '', createdAtMs: 1004, decisionId: 901 } as never,
    ];
    tasksStore.decisions = [
      { id: 901, decisionUid: 'dec-901', projId: 2, convId: 3201, botId: 201, question: '方案确认 #1', options: ['同意', '拒绝'], status: 'OPEN', createdAtMs: 1004 } as never,
      { id: 902, decisionUid: 'dec-902', projId: 2, convId: 3201, botId: 201, question: '方案确认 #2', options: ['同意', '拒绝'], status: 'OPEN', createdAtMs: 1005 } as never,
    ];

    // (a) BotSidebar global bell badge === 5
    const sb = render(BotSidebar, { activeProjId: 1 });
    await tick();
    expect(sb.container.querySelector('.bf-sb-badge')?.textContent?.trim() ?? sb.getByText('5').textContent?.trim()).toBe('5');
    sb.unmount();

    // (b) CompactShell TopBar bell red dot & BottomDock badge === 5
    const shell = render(CompactShell);
    await tick();
    expect(screen.getByTestId('phone-nav-approvals-badge').textContent?.trim()).toBe('5');
    expect(screen.getByTestId('phone-topbar-bell-dot')).toBeTruthy();

    // Tapping TopBar bell opens ApprovalsCenterPane showing ALL cross-project items (0 empty state!)
    await fireEvent.click(screen.getByTestId('phone-topbar-bell-btn'));
    await tick();
    expect(screen.getByTestId('approvals-center-pane')).toBeTruthy();
    expect(screen.queryByTestId('approvals-pending-empty')).toBeNull();
    expect(screen.getByTestId('approvals-tab-pending').textContent).toContain('(3)');
    expect(screen.getByTestId('approvals-tab-decisions').textContent).toContain('(2)');
    expect(screen.getByTestId('approvals-pending-item-todo-201')).toBeTruthy();
    expect(screen.getByTestId('approvals-pending-item-todo-202')).toBeTruthy();
    expect(screen.getByTestId('approvals-pending-item-todo-203')).toBeTruthy();

    // (c) Each cross-project item shows 小助理 project badge with .is-other highlight
    const projBadge = screen.getByTestId('approvals-item-proj-todo-201');
    expect(projBadge.textContent?.trim()).toBe('小助理');
    expect(projBadge.classList.contains('is-other')).toBe(true);

    // (d) Tapping the item switches routerStore to projId=2 & opens its conversation convId=3201
    await fireEvent.click(screen.getByTestId('approvals-item-jump-todo-201'));
    await tick();
    expect(routerStore.projId).toBe(2);
    expect(routerStore.convId).toBe(3201);
    expect(routerStore.selectedBotId).toBe(201);
    expect(routerStore.activePane).toBe('chat');
    shell.unmount();
  });

  it('(e) Auto-selects decisions sub-tab when default pending sub-tab has 0 items and decisions has pending items (respecting explicit user tab clicks)', async () => {
    todosStore.items = [];
    tasksStore.decisions = [
      { id: 950, decisionUid: 'dec-950', projId: 2, convId: 3201, botId: 201, question: '请拍板发布窗口', options: ['同意', '拒绝'], status: 'OPEN', createdAtMs: 2001 } as never,
      { id: 951, decisionUid: 'dec-951', projId: 2, convId: 3201, botId: 201, question: '是否开启灰度', options: ['同意', '拒绝'], status: 'OPEN', createdAtMs: 2002 } as never,
    ];

    const view = render(ApprovalsCenterPane, { projId: 1, portraitMode: true });
    await tick();

    // Automatically switched to decisions tab so user NEVER sees an empty pending screen while badge=2!
    expect(screen.getByTestId('approvals-tab-decisions').getAttribute('aria-selected')).toBe('true');
    expect(screen.getByTestId('approvals-decision-item-950')).toBeTruthy();
    expect(screen.getByTestId('approvals-decision-item-951')).toBeTruthy();
    expect(screen.getByTestId('approvals-decision-proj-950').textContent?.trim()).toBe('小助理');

    // Explicit user click on pending tab is honored
    await fireEvent.click(screen.getByTestId('approvals-tab-pending'));
    await tick();
    expect(screen.getByTestId('approvals-tab-pending').getAttribute('aria-selected')).toBe('true');
    expect(screen.getByTestId('approvals-pending-empty')).toBeTruthy();

    // Explicit click back to decisions & tapping decision jumps to projId=2
    await fireEvent.click(screen.getByTestId('approvals-tab-decisions'));
    await tick();
    await fireEvent.click(screen.getByTestId('approvals-decision-jump-950'));
    await tick();
    expect(routerStore.projId).toBe(2);
    expect(routerStore.convId).toBe(3201);
    expect(routerStore.activePane).toBe('chat');
    view.unmount();
  });
});

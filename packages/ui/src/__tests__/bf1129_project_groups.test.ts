// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { cleanup, fireEvent, render } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { accountStore } from '../bindings/account.svelte';
import { purgeAccountStores } from '../bindings/account_switch_purge';
import { prefsStore } from '../bindings/prefs.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { projectGroupsStore } from '../bindings/project_groups.svelte';
import { workspaceStore, type BotItem, type ProjectItem } from '../bindings/workspace.svelte';
import CompactMasterStage from '../shells/compact/CompactMasterStage.svelte';
import HomePane from '../shells/wide/home/HomePane.svelte';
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

function makeBot(id: number, projId: number, name: string, isDirector = true): BotItem {
  return {
    id,
    botUid: `bot_${id}`,
    projId,
    name,
    vendor: 'claude',
    model: 'claude-sonnet-4',
    reasoningTier: 'medium',
    approvalMode: 'default',
    roleTier: isDirector ? 'director' : 'worker',
    dmConvId: 1000 + id,
    sortOrder: id,
    hidden: false,
    retired: false,
    isDefault: isDirector,
  } as unknown as BotItem;
}

describe('P1 BF-1129: Collapsible Project Groups on Portrait & Landscape/Home Boards', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    localStorage.clear();
    projectGroupsStore.setAccountScope('default');
    projectGroupsStore.reset();
    mockHostBridge({ apiBaseUrl: 'http://127.0.0.1:41688', formFactor: 'desktop' });
    mockRpcTransport(async () => ({ ok: true, result: {} }));
    workspaceStore.projects = [
      makeProject(1, 'Alpha Core', 101),
      makeProject(2, 'Beta Studio', 102),
      makeProject(3, 'Gamma Lab', 103),
    ];
    workspaceStore.bots = [
      makeBot(101, 1, 'Director Alpha', true),
      makeBot(102, 2, 'Director Beta', true),
      makeBot(103, 3, 'Director Gamma', true),
    ];
  });

  afterEach(() => {
    cleanup();
    projectGroupsStore.setAccountScope('default');
    projectGroupsStore.reset();
    accountStore.activeAccountId = '';
    accountStore.accounts = [];
    accountStore.invalidateDesktopActiveAccountSync();
    delete (window as { bfHost?: unknown }).bfHost;
    localStorage.clear();
    mockHostBridge(null);
    mockRpcTransport(null);
    vi.unstubAllGlobals();
    vi.restoreAllMocks();
  });

  it('supports full CRUD, single-membership assignment, delete without deleting projects, and account-scoped purge isolation', () => {
    const g1 = projectGroupsStore.createGroup('Core Work', [1, 2]);
    expect(g1).toBeTruthy();
    expect(g1!.projectIds).toEqual([1, 2]);

    const g2 = projectGroupsStore.createGroup('R&D', [2, 3]);
    expect(g2).toBeTruthy();
    // Moving project 2 to g2 cleanly removes it from g1 (no duplicate board cards)
    expect(projectGroupsStore.sortedGroups.find((g) => g.id === g1!.id)?.projectIds).toEqual([1]);
    expect(projectGroupsStore.sortedGroups.find((g) => g.id === g2!.id)?.projectIds).toEqual([2, 3]);

    expect(projectGroupsStore.renameGroup(g1!.id, 'Core Platform')).toBe(true);
    expect(projectGroupsStore.sortedGroups.find((g) => g.id === g1!.id)?.name).toBe('Core Platform');

    expect(projectGroupsStore.toggleCollapsed(g1!.id)).toBe(true);
    expect(projectGroupsStore.sortedGroups.find((g) => g.id === g1!.id)?.collapsed).toBe(true);

    // Deleting group ONLY removes wrapper — projects stay intact in workspaceStore
    expect(projectGroupsStore.deleteGroup(g1!.id)).toBe(true);
    expect(workspaceStore.projects.map((p) => p.id)).toEqual([1, 2, 3]);
    const part = projectGroupsStore.partition(workspaceStore.projects, (p) => p.id);
    expect(part.ungrouped.map((p) => p.id)).toEqual([1]);

    // Account-switch purge isolates & wipes groups via localStorage while keeping purgedStoreCount === 22
    projectGroupsStore.setAccountScope('acct_a');
    const ga = projectGroupsStore.createGroup('Acct A Group', [1]);
    expect(ga).toBeTruthy();
    expect(localStorage.getItem('bf.acct.v1.acct_a.projectGroups')).toContain('Acct A Group');
    // Survives simulated reload via hydrate()
    projectGroupsStore.reset();
    expect(projectGroupsStore.sortedGroups).toEqual([]);
    projectGroupsStore.hydrate();
    expect(projectGroupsStore.sortedGroups.map((g) => g.name)).toEqual(['Acct A Group']);
    // Switching to acct_b sees 0 groups from acct_a (strict per-account isolation)
    const sum = purgeAccountStores({ nextAccountId: 'acct_b', wipeAccountId: 'acct_a' });
    expect(sum.purgedStoreCount).toBe(22);
    expect(projectGroupsStore.sortedGroups).toEqual([]);
    expect(localStorage.getItem('bf.acct.v1.acct_a.projectGroups')).toBeNull();
    projectGroupsStore.setAccountScope('acct_a');
    expect(projectGroupsStore.sortedGroups).toEqual([]);
  });

  it('renders ProjectGroupBar on Portrait CompactMasterStage with live lead avatars, click-to-DM, collapse toggle, and zero card changes', async () => {
    presenceStore.byBot = {
      101: { state: 'RUNNING', updatedAtMs: Date.now() } as never,
    };
    const onSelectProject = vi.fn();
    const onOpenChat = vi.fn();

    // 0 groups -> exact ungrouped list with zero ProjectGroupBar wrapper
    const ungroupedView = render(CompactMasterStage, {
      activeProjId: 1,
      onSelectProject,
      onOpenChat,
      onOpenBotSpace: vi.fn(),
    });
    expect(ungroupedView.container.querySelector('[data-testid^="project-group-bar-"]')).toBeNull();
    expect(ungroupedView.getByTestId('phone-project-card-1')).toBeTruthy();
    ungroupedView.unmount();

    // With group -> renders wide collapsible bar + live animated Tier-1 lead avatars + truncated right tag
    const grp = projectGroupsStore.createGroup('Super Long Group Name That Auto Clips', [1, 2])!;
    const view = render(CompactMasterStage, {
      activeProjId: 1,
      onSelectProject,
      onOpenChat,
      onOpenBotSpace: vi.fn(),
    });

    const bar = view.getByTestId(`project-group-bar-${grp.id}`);
    expect(bar.getAttribute('aria-expanded')).toBe('true');
    expect(view.queryByTestId(`project-group-edit-${grp.id}`)).toBeNull();
    expect(view.getByTestId(`project-group-tag-${grp.id}`).textContent?.trim()).toBe('Super Long Group Name That Auto Clips');
    expect(view.getByTestId(`project-group-avatar-${grp.id}-1`)).toBeTruthy();
    expect(view.getByTestId(`project-group-avatar-${grp.id}-2`)).toBeTruthy();
    // Ungrouped project 3 remains visible outside group
    expect(view.getByTestId('phone-project-card-3')).toBeTruthy();

    // Tapping lead avatar opens that lead bot's DM without collapsing the group
    await fireEvent.click(view.getByTestId(`project-group-avatar-${grp.id}-1`));
    await vi.waitFor(() => {
      expect(onOpenChat).toHaveBeenCalledWith(1101, 1, 101);
    });
    expect(bar.getAttribute('aria-expanded')).toBe('true');

    // Tapping group bar collapses the body; tapping again expands
    await fireEvent.click(bar);
    expect(bar.getAttribute('aria-expanded')).toBe('false');
    expect(view.queryByTestId(`project-group-body-${grp.id}`)).toBeNull();
    await fireEvent.click(bar);
    expect(bar.getAttribute('aria-expanded')).toBe('true');
    expect(view.getByTestId(`project-group-body-${grp.id}`)).toBeTruthy();
    view.unmount();
  });

  it('renders ProjectGroupBar on Wide/Landscape HomePane (compact & detailed) and enforces adaptive horizontal scroll + right tag CSS', async () => {
    prefsStore.setHomeCardOrder(['mode:compact']);
    const onOpenBotConv = vi.fn();
    const grp = projectGroupsStore.createGroup('Desktop Group', [1, 2])!;

    const view = render(HomePane, {
      scopeProjId: null,
      onOpenBotConv,
    });

    const bar = view.getByTestId(`project-group-bar-${grp.id}`);
    expect(bar.getAttribute('aria-expanded')).toBe('true');
    expect(view.queryByTestId(`project-group-edit-${grp.id}`)).toBeNull();
    expect(view.getByTestId(`project-group-avatar-${grp.id}-2`)).toBeTruthy();

    await fireEvent.click(view.getByTestId(`project-group-avatar-${grp.id}-2`));
    expect(onOpenBotConv).toHaveBeenCalledWith(2, expect.objectContaining({ id: 102 }));

    // Collapse hides inner compact cards; ungrouped project 3 remains rendered
    await fireEvent.click(bar);
    expect(view.queryByTestId(`project-group-body-${grp.id}`)).toBeNull();

    // Create a second group so we also verify '已在其他组' section + dimmed badge in Level 2
    const grp2 = projectGroupsStore.createGroup('Lab Group', [3])!;

    // Open manager sheet via Groups button -> Level 1 group list (no inline delete/inputs)
    await fireEvent.click(view.getByTestId('home-groups-btn'));
    expect(view.getByTestId('project-group-manager-modal')).toBeTruthy();
    expect(view.getByTestId('pg-new-group-btn')).toBeTruthy();
    expect(view.queryByTestId('pg-delete-btn')).toBeNull();
    const row1 = view.getByTestId(`pg-group-row-${grp.id}`);
    expect(row1.textContent).toContain('Desktop Group');
    expect(row1.textContent).toContain('2 个项目');

    // Click group row -> Level 2 focused edit with grouped checklist (已在本组 / 已在其他组) + real project avatars
    await fireEvent.click(row1);
    expect(view.getByTestId('pg-level2-form')).toBeTruthy();
    expect(view.getByTestId('pg-sec-current').textContent).toContain('Alpha Core');
    expect(view.getByTestId('pg-sec-other').textContent).toContain('Gamma Lab');
    expect(view.getByTestId('pg-sec-other').textContent).toContain('Lab Group');
    expect(view.getByTestId('pg-proj-check-1').querySelector('.bf-bot-avatar, svg, img')).toBeTruthy();

    // Check project 3 (moves from Lab Group into Desktop Group) + rename + Save -> returns to Level 1
    await fireEvent.click(view.getByTestId('pg-proj-check-3'));
    const nameInput = view.getByTestId('pg-name-input') as HTMLInputElement;
    expect(nameInput.value).toBe('Desktop Group');
    await fireEvent.input(nameInput, { target: { value: 'Desktop Core' } });
    await fireEvent.click(view.getByTestId('pg-save-btn'));
    expect(projectGroupsStore.sortedGroups.find((g) => g.id === grp.id)?.name).toBe('Desktop Core');
    expect(projectGroupsStore.sortedGroups.find((g) => g.id === grp.id)?.projectIds).toEqual([1, 2, 3]);
    expect(projectGroupsStore.sortedGroups.find((g) => g.id === grp2.id)?.projectIds).toEqual([]);

    // Re-enter Level 2 and delete group non-destructively (projects stay intact)
    await fireEvent.click(view.getByTestId(`pg-group-row-${grp.id}`));
    await fireEvent.click(view.getByTestId('pg-delete-btn'));
    expect(projectGroupsStore.sortedGroups.map((g) => g.id)).toEqual([grp2.id]);
    expect(workspaceStore.projects).toHaveLength(3);

    // Level 1 '+ 新建分组' -> Level 2 create with ungrouped projects
    await fireEvent.click(view.getByTestId('pg-new-group-btn'));
    expect(view.getByTestId('pg-sec-ungrouped').textContent).toContain('Alpha Core');
    await fireEvent.input(view.getByTestId('pg-name-input'), { target: { value: 'Fresh Group' } });
    await fireEvent.click(view.getByTestId('pg-proj-check-1'));
    await fireEvent.click(view.getByTestId('pg-save-btn'));
    expect(projectGroupsStore.sortedGroups.some((g) => g.name === 'Fresh Group' && g.projectIds.includes(1))).toBe(true);
    view.unmount();

    const css = fs.readFileSync(path.resolve(__dirname, '../components/common/project_group_bar.css'), 'utf-8');
    expect(css).toContain('overflow-x: auto;');
    expect(css).toContain('text-overflow: ellipsis;');
    expect(css).toContain('min-height: 48px;');
  });

  it('re-hydrates account-scoped project groups on cold-boot applyClusterAccount and wipes them on inactive removeAccount / clearLocalAccountScope', async () => {
    // Persist groups under two distinct accounts before simulated cold boot
    projectGroupsStore.setAccountScope('acct_cold');
    projectGroupsStore.createGroup('Cold Boot Group', [1, 2]);
    projectGroupsStore.setAccountScope('acct_other');
    projectGroupsStore.createGroup('Other Account Group', [3]);
    expect(localStorage.getItem('bf.acct.v1.acct_cold.projectGroups')).toContain('Cold Boot Group');
    expect(localStorage.getItem('bf.acct.v1.acct_other.projectGroups')).toContain('Other Account Group');

    // Simulate cold boot at default scope before dev.cluster.status / login arrives
    projectGroupsStore.setAccountScope(null);
    expect(projectGroupsStore.accountScopeKey).toBe('default');
    expect(projectGroupsStore.sortedGroups).toEqual([]);

    const setActive = vi.fn(async () => ({ ok: true }));
    const wipePartitions = vi.fn(async () => ({ ok: true, wipedPartitions: [] }));
    (window as { bfHost?: unknown }).bfHost = {
      isControlOnly: false,
      setActiveAccount: setActive,
      wipeAccountPartitions: wipePartitions,
    };

    // Cold-boot/login hydration via applyClusterAccount syncs projectGroupsStore scope & re-hydrates persisted groups
    accountStore.applyClusterAccount({ active_account_id: 'acct_cold', account_name: 'Cold User' });
    expect(projectGroupsStore.accountScopeKey).toBe('acct_cold');
    expect(projectGroupsStore.sortedGroups.map((g) => ({ name: g.name, projectIds: g.projectIds }))).toEqual([
      { name: 'Cold Boot Group', projectIds: [1, 2] },
    ]);

    // Applying another active account switches scope & isolates persisted groups
    accountStore.applyClusterAccount({ active_account_id: 'acct_other', account_name: 'Other User' });
    expect(projectGroupsStore.accountScopeKey).toBe('acct_other');
    expect(projectGroupsStore.sortedGroups.map((g) => g.name)).toEqual(['Other Account Group']);

    // Removing inactive account invokes clearLocalAccountScope -> wipes acct_cold projectGroups without touching acct_other
    vi.stubGlobal('fetch', vi.fn(async () => new Response(JSON.stringify({
      ok: true,
      result: { ok: true, active_account_id: 'acct_other', accounts: [] },
    }), { status: 200 })));
    const removed = await accountStore.removeAccount('acct_cold', { confirmAccountName: 'Cold User' });
    expect(removed).toBe(true);
    expect(wipePartitions).toHaveBeenCalledWith('acct_cold');
    expect(localStorage.getItem('bf.acct.v1.acct_cold.projectGroups')).toBeNull();
    expect(projectGroupsStore.sortedGroups.map((g) => g.name)).toEqual(['Other Account Group']);

    // Switching back to removed scope confirms clean empty state
    projectGroupsStore.setAccountScope('acct_cold');
    expect(projectGroupsStore.sortedGroups).toEqual([]);
  });
});

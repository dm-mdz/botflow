import { cleanup, render, screen } from '@testing-library/svelte';
import { afterEach, describe, expect, it } from 'vitest';
import { prefsStore } from '../bindings/prefs.svelte';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore, type BotItem, type ProjectItem } from '../bindings/workspace.svelte';
import HomePane from '../shells/wide/home/HomePane.svelte';
import { mockRpcTransport } from './test_harness';

function makeProject(id: number, name: string, managerBotId: number | null): ProjectItem {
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

function makeBot(overrides: Partial<BotItem> & { id: number; projId: number; name: string }): BotItem {
  return {
    groupId: null,
    role: '研发',
    vendor: 'agy',
    model: 'gemini-4-neon',
    reasoningTier: 'medium',
    permMode: 'default',
    isManager: false,
    sortOrder: overrides.id,
    hidden: false,
    pinned: false,
    handoffSummary: '',
    execDeviceId: 'dev-local',
    bindEpoch: 1,
    extraDirs: [],
    ...overrides,
  };
}

describe('Train-2 W2 Slice B: BF-641 Home Board Hierarchy (1 frame per project)', () => {
  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    workspaceStore.projects = [];
    workspaceStore.bots = [];
    prefsStore.setHomeCardOrder([]);
    routerStore.projId = 0;
    routerStore.homeScopeAll = true;
  });

  it('a) 1 Director + 2 Foremen + 3 Workers renders strictly 1 compact card anchored on Director with Foremen sorted first in subBots', () => {
    mockRpcTransport(async () => ({ ok: true, result: { items: [] } }));
    prefsStore.setHomeCardOrder(['mode:compact']);
    workspaceStore.projects = [makeProject(1, 'BotFlow', 10)];
    workspaceStore.bots = [
      makeBot({ id: 10, projId: 1, name: '总监', isManager: true, sortOrder: 1 }),
      makeBot({ id: 11, projId: 1, name: '研发A', sortOrder: 2 }),
      makeBot({ id: 20, projId: 1, name: '前端架构师', orgRole: 'foreman', sortOrder: 5 }),
      makeBot({ id: 21, projId: 1, name: '后端架构师', orgRole: 'foreman', sortOrder: 6 }),
      makeBot({ id: 12, projId: 1, name: '研发B', sortOrder: 3 }),
      makeBot({ id: 13, projId: 1, name: '研发C', sortOrder: 4 }),
    ];

    const view = render(HomePane, { scopeProjId: null });
    const grid = screen.getByTestId('home-compact-grid');
    expect(grid.querySelectorAll('article.bf-hc-card')).toHaveLength(1);
    expect(screen.getByTestId('home-compact-card-10')).toBeTruthy();
    expect(screen.queryByTestId('home-compact-card-20')).toBeNull();
    expect(screen.queryByTestId('home-compact-card-21')).toBeNull();

    const subIds = Array.from(grid.querySelectorAll('.bf-hc-sub-bot')).map((el) =>
      el.getAttribute('data-testid'),
    );
    expect(subIds).toEqual([
      'home-compact-sub-20',
      'home-compact-sub-21',
      'home-compact-sub-11',
      'home-compact-sub-12',
      'home-compact-sub-13',
    ]);
    view.unmount();
  });

  it('b) 0 Directors + 1 Foreman + 2 Workers promotes Foreman ahead of lower-sortOrder Workers', () => {
    mockRpcTransport(async () => ({ ok: true, result: { items: [] } }));
    prefsStore.setHomeCardOrder(['mode:compact']);
    workspaceStore.projects = [makeProject(2, 'NoDirectorProj', null)];
    workspaceStore.bots = [
      makeBot({ id: 31, projId: 2, name: '一线A', sortOrder: 1 }),
      makeBot({ id: 32, projId: 2, name: '一线B', sortOrder: 2 }),
      makeBot({ id: 33, projId: 2, name: '工头', orgRole: 'foreman', sortOrder: 9 }),
    ];

    const view = render(HomePane, { scopeProjId: null });
    const grid = screen.getByTestId('home-compact-grid');
    expect(grid.querySelectorAll('article.bf-hc-card')).toHaveLength(1);
    expect(screen.getByTestId('home-compact-card-33')).toBeTruthy();
    expect(screen.queryByTestId('home-compact-card-31')).toBeNull();
    expect(screen.getByTestId('home-compact-sub-31')).toBeTruthy();
    expect(screen.getByTestId('home-compact-sub-32')).toBeTruthy();
    view.unmount();
  });

  it('c) 0-bot project preserves empty compact card and d) detailed mode renders strictly 1 HomeProjectCard per project', () => {
    mockRpcTransport(async () => ({ ok: true, result: { items: [] } }));
    prefsStore.setHomeCardOrder(['mode:compact']);
    workspaceStore.projects = [makeProject(3, 'EmptyProj', null), makeProject(4, 'DetailProj', 40)];
    workspaceStore.bots = [
      makeBot({ id: 40, projId: 4, name: '主控', isManager: true }),
      makeBot({ id: 41, projId: 4, name: '二级管理', orgRole: 'foreman' }),
    ];

    const compactView = render(HomePane, { scopeProjId: null });
    expect(screen.getByTestId('home-compact-empty-3')).toBeTruthy();
    expect(screen.getByTestId('home-compact-card-40')).toBeTruthy();
    expect(screen.queryByTestId('home-compact-card-41')).toBeNull();
    compactView.unmount();

    prefsStore.setHomeCardOrder(['mode:detailed']);
    const detailView = render(HomePane, { scopeProjId: null });
    const stack = detailView.container.querySelector('.bf-projects-stack');
    expect(stack?.children).toHaveLength(2);
    detailView.unmount();
  });
});

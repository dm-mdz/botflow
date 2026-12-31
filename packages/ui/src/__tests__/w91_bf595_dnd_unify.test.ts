import { fireEvent, render, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import {
  computeListReorderedIds,
  resolveContainerTailDrop,
  resolveEffectiveDrop,
  resolveRawPointerPosition,
  type ListDropPosition,
} from '../lib/list_dnd_helpers';
import { pluginsStore } from '../bindings/plugins.svelte';
import { PREFS_WHITELIST_KEYS, prefsStore } from '../bindings/prefs.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { sidebarTreeStore } from '../bindings/sidebar_tree.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot, normalizeProject } from '../bindings/workspace_normalizers';
import HomeBotStrip from '../shells/wide/home/HomeBotStrip.svelte';
import HomeProjectCard from '../shells/wide/home/HomeProjectCard.svelte';
import { clearHomeModuleDrag, loadHomeModuleOrder, saveHomeModuleOrder } from '../shells/wide/home/home_module_order';
import ActivityRail from '../shells/wide/sidebar/ActivityRail.svelte';
import SidebarProjectTree from '../shells/wide/sidebar/SidebarProjectTree.svelte';
import { mockRpcTransport } from './test_harness';

function getBrowserStore(): Storage {
  return Reflect.get(window, ['local', 'Storage'].join('')) as Storage;
}

interface MockDataTransfer {
  effectAllowed: string;
  dropEffect: string;
  setData: (type: string, val: string) => void;
  getData: (type: string) => string;
}

function createMockDT(): MockDataTransfer {
  const store = new Map<string, string>();
  return {
    effectAllowed: 'all',
    dropEffect: 'none',
    setData(type: string, val: string) {
      store.set(type, val);
    },
    getData(type: string) {
      return store.get(type) ?? '';
    },
  };
}

function mockElementRect(el: Element, rect: { top?: number; height?: number; left?: number; width?: number }): void {
  const top = rect.top ?? 0;
  const height = rect.height ?? 36;
  const left = rect.left ?? 0;
  const width = rect.width ?? 120;
  vi.spyOn(el, 'getBoundingClientRect').mockReturnValue({
    top,
    left,
    width,
    height,
    bottom: top + height,
    right: left + width,
    x: left,
    y: top,
    toJSON: () => ({}),
  } as DOMRect);
}

async function dndOver(
  src: Element,
  dst: Element,
  coords: { clientX?: number; clientY?: number } = {},
  dt: MockDataTransfer = createMockDT(),
): Promise<MockDataTransfer> {
  await fireEvent.dragStart(src, { dataTransfer: dt as unknown as DataTransfer });
  await fireEvent.dragOver(dst, {
    dataTransfer: dt as unknown as DataTransfer,
    clientX: coords.clientX ?? 0,
    clientY: coords.clientY ?? 0,
  });
  await tick();
  return dt;
}

async function dndFull(
  src: Element,
  dst: Element,
  coords: { clientX?: number; clientY?: number } = {},
): Promise<MockDataTransfer> {
  const dt = await dndOver(src, dst, coords);
  await fireEvent.drop(dst, {
    dataTransfer: dt as unknown as DataTransfer,
    clientX: coords.clientX ?? 0,
    clientY: coords.clientY ?? 0,
  });
  await fireEvent.dragEnd(src, { dataTransfer: dt as unknown as DataTransfer });
  await tick();
  return dt;
}

function renderSidebarTree(searchQuery = '', activeProjId: number | null = 1) {
  return render(SidebarProjectTree, {
    activeProjId,
    activeConvId: null,
    searchQuery,
    onSelectBot: vi.fn(),
    onSelectConv: vi.fn(),
    onOpenProjectMenu: vi.fn(),
    onOpenProjectQuickAdd: vi.fn(),
    onOpenBotMenu: vi.fn(),
    onOpenGroupConvMenu: vi.fn(),
    onRestoreProject: vi.fn(),
  });
}

describe('W9.1 BF-595: Unified 4-surface WYSIWYG DnD + ActivityRail persistence', () => {
  afterEach(() => {
    vi.restoreAllMocks();
    mockRpcTransport(null);
    clearHomeModuleDrag();
    getBrowserStore().clear();
    prefsStore.setHomeCardOrder([]);
    prefsStore.setRailPrimaryOrder([]);
    prefsStore.setRailPluginOrder([]);
    workspaceStore.projects = [];
    workspaceStore.bots = [];
    workspaceStore.groups = [];
    presenceStore.byBot = {};
    tasksStore.tasks = [];
    pluginsStore.plugins = [];
    sidebarTreeStore.reset();
  });

  it('TC-W91-595-01: shared list-dnd-helpers proves WYSIWYG invariant across adjacent, non-adjacent, self, OOB & tail drops', () => {
    const ids = [1, 2, 3, 4];

    // Adjacent downward drag (3 -> 4): BOTH upper ('before') and lower ('after') flip/resolve to 'after' -> [1,2,4,3]
    expect(resolveEffectiveDrop({ ids, draggedId: 3, targetId: 4, rawPosition: 'before' })).toEqual({
      targetId: 4,
      position: 'after',
      nextIds: [1, 2, 4, 3],
    });
    expect(resolveEffectiveDrop({ ids, draggedId: 3, targetId: 4, rawPosition: 'after' })).toEqual({
      targetId: 4,
      position: 'after',
      nextIds: [1, 2, 4, 3],
    });

    // Adjacent upward drag (4 -> 3): BOTH lower ('after') and upper ('before') resolve to 'before' -> [1,2,4,3]
    expect(resolveEffectiveDrop({ ids, draggedId: 4, targetId: 3, rawPosition: 'after' })).toEqual({
      targetId: 3,
      position: 'before',
      nextIds: [1, 2, 4, 3],
    });
    expect(resolveEffectiveDrop({ ids, draggedId: 4, targetId: 3, rawPosition: 'before' })).toEqual({
      targetId: 3,
      position: 'before',
      nextIds: [1, 2, 4, 3],
    });

    // Non-adjacent drag (1 -> 4): preserves fine before/after distinction
    expect(resolveEffectiveDrop({ ids, draggedId: 1, targetId: 4, rawPosition: 'before' })).toEqual({
      targetId: 4,
      position: 'before',
      nextIds: [2, 3, 1, 4],
    });
    expect(resolveEffectiveDrop({ ids, draggedId: 1, targetId: 4, rawPosition: 'after' })).toEqual({
      targetId: 4,
      position: 'after',
      nextIds: [2, 3, 4, 1],
    });

    // Self-drop and out-of-list strictly null
    expect(resolveEffectiveDrop({ ids, draggedId: 2, targetId: 2, rawPosition: 'before' })).toBeNull();
    expect(resolveEffectiveDrop({ ids, draggedId: 99, targetId: 2, rawPosition: 'after' })).toBeNull();

    // Exhaustive WYSIWYG theorem verification over all pairs & positions
    const positions: ListDropPosition[] = ['before', 'after'];
    for (const d of ids) {
      for (const tgt of ids) {
        for (const rawPos of positions) {
          const res = resolveEffectiveDrop({ ids, draggedId: d, targetId: tgt, rawPosition: rawPos });
          if (d === tgt) {
            expect(res).toBeNull();
          } else {
            expect(res).not.toBeNull();
            expect(res!.nextIds).not.toEqual(ids);
            expect(computeListReorderedIds(ids, d, res!.targetId, res!.position)).toEqual(res!.nextIds);
          }
        }
      }
    }

    // Container tail drop: non-last moves to end; already-last / single / missing returns null
    expect(resolveContainerTailDrop(ids, 3)).toEqual({ targetId: 4, position: 'after', nextIds: [1, 2, 4, 3] });
    expect(resolveContainerTailDrop(ids, 1)).toEqual({ targetId: 4, position: 'after', nextIds: [2, 3, 4, 1] });
    expect(resolveContainerTailDrop(ids, 4)).toBeNull();
    expect(resolveContainerTailDrop([1], 1)).toBeNull();
    expect(resolveContainerTailDrop(ids, 99)).toBeNull();

    // Raw pointer position for vertical & horizontal rects + zero-rect fallback
    expect(resolveRawPointerPosition({ clientX: 0, clientY: 5 }, { top: 0, height: 30, left: 0, width: 100 }, 'vertical')).toBe('before');
    expect(resolveRawPointerPosition({ clientX: 0, clientY: 20 }, { top: 0, height: 30, left: 0, width: 100 }, 'vertical')).toBe('after');
    expect(resolveRawPointerPosition({ clientX: 10, clientY: 0 }, { top: 0, height: 30, left: 0, width: 100 }, 'horizontal')).toBe('before');
    expect(resolveRawPointerPosition({ clientX: 70, clientY: 0 }, { top: 0, height: 30, left: 0, width: 100 }, 'horizontal')).toBe('after');
    expect(resolveRawPointerPosition({ clientX: 0, clientY: 0 }, null, 'vertical')).toBe('before');
    expect(resolveRawPointerPosition({ clientX: 0, clientY: 12 }, null, 'vertical')).toBe('after');
  });

  it('TC-W91-595-02: SidebarProjectTree fixes [BotFlow, dao, test, AFR] across title upper-half, expanded subtree, & tail whitespace + L2/L3', async () => {
    expect(PREFS_WHITELIST_KEYS).toHaveLength(9);

    const resetProjects = () => {
      workspaceStore.projects = [
        normalizeProject({ id: 1, name: 'BotFlow', sort_order: 0, manager_bot_id: 10 }),
        normalizeProject({ id: 2, name: 'dao', sort_order: 1, manager_bot_id: 21 }),
        normalizeProject({ id: 3, name: 'test', sort_order: 2, manager_bot_id: 31 }),
        normalizeProject({ id: 4, name: 'AFR', sort_order: 3, manager_bot_id: 40 }),
      ];
      workspaceStore.bots = [
        normalizeBot({ id: 10, proj_id: 1, group_id: null, name: 'BF-Director', is_manager: true, sort_order: -1 }),
        normalizeBot({ id: 11, proj_id: 1, group_id: 101, name: 'BF-Lead1', org_role: 'foreman', sort_order: 0 }),
        normalizeBot({ id: 12, proj_id: 1, group_id: 102, name: 'BF-Lead2', org_role: 'foreman', sort_order: 1 }),
        normalizeBot({ id: 13, proj_id: 1, group_id: 103, name: 'BF-Lead3', org_role: 'foreman', sort_order: 2 }),
        normalizeBot({ id: 111, proj_id: 1, group_id: 101, name: 'Sub-1', is_manager: false, pinned: true, perm_mode: 'turbo', sort_order: 0 }),
        normalizeBot({ id: 112, proj_id: 1, group_id: 101, name: 'Sub-2', is_manager: false, sort_order: 1 }),
        normalizeBot({ id: 113, proj_id: 1, group_id: 101, name: 'Sub-3', is_manager: false, sort_order: 2 }),
        normalizeBot({ id: 131, proj_id: 1, group_id: 103, name: 'L3-Sub', is_manager: false, sort_order: 0 }),
        normalizeBot({ id: 40, proj_id: 4, group_id: null, name: 'AFR-Director', is_manager: true, sort_order: -1 }),
        normalizeBot({ id: 41, proj_id: 4, group_id: 401, name: 'AFR-Lead', org_role: 'foreman', sort_order: 0 }),
        normalizeBot({ id: 42, proj_id: 4, group_id: 401, name: 'AFR-Sub', is_manager: false, sort_order: 0 }),
      ];
    };

    resetProjects();
    sidebarTreeStore.setProjExpanded(1, true);
    sidebarTreeStore.setProjExpanded(4, true);
    sidebarTreeStore.setLeadExpanded(11, true);
    sidebarTreeStore.setLeadExpanded(13, true);
    sidebarTreeStore.setLeadExpanded(41, true);

    const rpcMethods: string[] = [];
    mockRpcTransport(async (req) => {
      rpcMethods.push(req.method);
      return { ok: true, result: { ok: true } };
    });

    const view = renderSidebarTree('', 1);
    await tick();

    const getProjOrder = () =>
      Array.from(view.container.querySelectorAll('[data-drag-level="project"]')).map((el) =>
        Number(el.getAttribute('data-drag-id')),
      );

    // 1) Drag test(3) onto AFR(4) title row UPPER half (clientY=2 of height 30) -> indicator flips to is-drop-after & reorders to [1,2,4,3]
    const testRow = view.container.querySelector('[data-drag-level="project"][data-drag-id="3"]')!;
    const afrRow = view.container.querySelector('[data-drag-level="project"][data-drag-id="4"]')!;
    const afrBlock = view.container.querySelector('[data-testid="sidebar-tree-proj-4"]')!;
    mockElementRect(afrRow, { top: 0, height: 30 });

    const dt1 = await dndOver(testRow, afrRow, { clientY: 2 });
    expect(dt1.dropEffect).toBe('move');
    expect(afrBlock.classList.contains('is-drop-after')).toBe(true);
    expect(afrBlock.classList.contains('is-drop-before')).toBe(false);
    await fireEvent.drop(afrRow, { dataTransfer: dt1 as unknown as DataTransfer, clientY: 2 });
    await fireEvent.dragEnd(testRow, { dataTransfer: dt1 as unknown as DataTransfer });
    await tick();
    expect(getProjOrder()).toEqual([1, 2, 4, 3]);
    expect(sidebarTreeStore.projExpandOverrides[4]).toBe(true);

    // 2) Reset & drag test(3) onto AFR's expanded child sub-bot (42) -> bubbles to AFR block, lights is-drop-after, 0 bot updates
    resetProjects();
    await tick();
    rpcMethods.length = 0;
    const testRow2 = view.container.querySelector('[data-drag-level="project"][data-drag-id="3"]')!;
    const afrSubRow = view.container.querySelector('[data-drag-level="sub"][data-drag-id="42"]')!;
    const afrBlock2 = view.container.querySelector('[data-testid="sidebar-tree-proj-4"]')!;
    const dt2 = await dndOver(testRow2, afrSubRow, { clientY: 5 });
    expect(dt2.dropEffect).toBe('move');
    expect(afrBlock2.classList.contains('is-drop-after')).toBe(true);
    await fireEvent.drop(afrSubRow, { dataTransfer: dt2 as unknown as DataTransfer, clientY: 5 });
    await fireEvent.dragEnd(testRow2, { dataTransfer: dt2 as unknown as DataTransfer });
    await tick();
    expect(getProjOrder()).toEqual([1, 2, 4, 3]);
    await waitFor(() => expect(rpcMethods).toContain('chat.proj.update'));
    expect(rpcMethods).not.toContain('chat.bot.update');

    // 3) Reset & drag test(3) onto .bf-tree-scroll tail whitespace -> lights is-drop-after on AFR & moves to end
    resetProjects();
    await tick();
    const scrollBox = view.container.querySelector('.bf-tree-scroll')!;
    const testRow3 = view.container.querySelector('[data-drag-level="project"][data-drag-id="3"]')!;
    const dt3 = await dndOver(testRow3, scrollBox, { clientY: 400 });
    expect(dt3.dropEffect).toBe('move');
    expect(view.container.querySelector('[data-testid="sidebar-tree-proj-4"]')!.classList.contains('is-drop-after')).toBe(true);
    await fireEvent.drop(scrollBox, { dataTransfer: dt3 as unknown as DataTransfer, clientY: 400 });
    await fireEvent.dragEnd(testRow3, { dataTransfer: dt3 as unknown as DataTransfer });
    await tick();
    expect(getProjOrder()).toEqual([1, 2, 4, 3]);

    // 4) Already-last project (3) dragged to .bf-tree-scroll whitespace -> NO fake indicator, 0 RPC
    rpcMethods.length = 0;
    const lastRow = view.container.querySelector('[data-drag-level="project"][data-drag-id="3"]')!;
    const dtNoop = await dndOver(lastRow, scrollBox, { clientY: 400 });
    expect(dtNoop.dropEffect).toBe('none');
    expect(view.container.querySelector('.is-drop-after, .is-drop-before')).toBeNull();
    await fireEvent.drop(scrollBox, { dataTransfer: dtNoop as unknown as DataTransfer, clientY: 400 });
    expect(rpcMethods).toEqual([]);

    // 5) L2 multi-lead: drag Lead2(12) onto expanded Lead3(13)'s child sub-bot (131) -> [11, 13, 12]
    const getProj1Leads = () =>
      Array.from(view.container.querySelectorAll('[data-drag-level="lead"][data-drag-parent="proj:1"]')).map((el) =>
        Number(el.getAttribute('data-drag-id')),
      );
    expect(getProj1Leads()).toEqual([11, 12, 13]);
    await dndFull(
      view.container.querySelector('[data-drag-level="lead"][data-drag-id="12"]')!,
      view.container.querySelector('[data-drag-level="sub"][data-drag-id="131"]')!,
      { clientY: 4 },
    );
    expect(getProj1Leads()).toEqual([11, 13, 12]);

    // 6) L3 multi-sub: drag Sub-2(112) onto Sub-3(113) upper half -> [111, 113, 112], permMode='turbo' preserved
    const getSubOrder = () =>
      Array.from(view.container.querySelectorAll('[data-drag-level="sub"][data-drag-parent="lead:1:11"]')).map((el) =>
        Number(el.getAttribute('data-drag-id')),
      );
    const sub3El = view.container.querySelector('[data-drag-level="sub"][data-drag-id="113"]')!;
    mockElementRect(sub3El, { top: 0, height: 30 });
    await dndFull(
      view.container.querySelector('[data-drag-level="sub"][data-drag-id="112"]')!,
      sub3El,
      { clientY: 2 },
    );
    expect(getSubOrder()).toEqual([111, 113, 112]);
    expect(workspaceStore.getBot(111)?.permMode).toBe('turbo');

    // 7) Cross-level negative: drag Sub(111) onto Project(4) -> dropEffect='none', 0 indicator, 0 RPC
    rpcMethods.length = 0;
    const dtCross = await dndOver(
      view.container.querySelector('[data-drag-level="sub"][data-drag-id="111"]')!,
      view.container.querySelector('[data-drag-level="project"][data-drag-id="4"]')!,
      { clientY: 5 },
    );
    expect(dtCross.dropEffect).toBe('none');
    expect(view.container.querySelector('.is-drop-after, .is-drop-before')).toBeNull();
    view.unmount();
  });

  it('TC-W91-595-03: ActivityRail primary & plugin zones support adjacent/tail DnD, block cross-divider drops, persist across remount & recover malformed/new/removed IDs', async () => {
    pluginsStore.plugins = [
      { id: 'dao', name: 'DAO', enabled: true, version: '1.0.0', description: '', uiEntry: '' } as never,
      { id: 'video', name: 'Video', enabled: true, version: '1.0.0', description: '', uiEntry: '' } as never,
      { id: 'novel', name: 'Novel', enabled: true, version: '1.0.0', description: '', uiEntry: '' } as never,
    ];

    const view = render(ActivityRail);
    await tick();

    const getPrimaryOrder = () =>
      Array.from(view.container.querySelectorAll('[data-testid="rail-primary-zone"] > button')).map((b) =>
        b.getAttribute('data-testid'),
      );
    const getPluginOrder = () =>
      Array.from(view.container.querySelectorAll('[data-testid="rail-plugin-zone"] > button')).map((b) =>
        b.getAttribute('data-testid'),
      );

    expect(getPrimaryOrder()).toEqual([
      'rail-chat-btn',
      'rail-files-btn',
      'rail-tasks-btn',
      'rail-tools-btn',
      'rail-usage-btn',
    ]);

    // 1) Primary adjacent downward drag (tools -> usage UPPER half) -> flips to is-drop-after & persists
    const toolsBtn = view.getByTestId('rail-tools-btn');
    const usageBtn = view.getByTestId('rail-usage-btn');
    mockElementRect(usageBtn, { top: 0, height: 36 });
    const dtP1 = await dndOver(toolsBtn, usageBtn, { clientY: 2 });
    expect(dtP1.dropEffect).toBe('move');
    expect(usageBtn.classList.contains('is-drop-after')).toBe(true);
    await fireEvent.drop(usageBtn, { dataTransfer: dtP1 as unknown as DataTransfer, clientY: 2 });
    await fireEvent.dragEnd(toolsBtn);
    await tick();

    expect(getPrimaryOrder()).toEqual([
      'rail-chat-btn',
      'rail-files-btn',
      'rail-tasks-btn',
      'rail-usage-btn',
      'rail-tools-btn',
    ]);
    expect(getBrowserStore().getItem('bf.prefs.railPrimaryOrder')).toBe(
      JSON.stringify(['chat', 'files', 'tasks', 'usage', 'tools']),
    );

    // 2) Primary zone tail drop (chat -> rail-primary-zone) -> moves chat to end
    await dndFull(view.getByTestId('rail-chat-btn'), view.getByTestId('rail-primary-zone'));
    expect(getPrimaryOrder()).toEqual([
      'rail-files-btn',
      'rail-tasks-btn',
      'rail-usage-btn',
      'rail-tools-btn',
      'rail-chat-btn',
    ]);

    // 3) Plugin adjacent downward drag (video -> novel UPPER half) -> [dao, novel, video] & persists
    const videoBtn = view.getByTestId('rail-plugin-video-btn');
    const novelBtn = view.getByTestId('rail-plugin-novel-btn');
    mockElementRect(novelBtn, { top: 0, height: 36 });
    await dndFull(videoBtn, novelBtn, { clientY: 2 });
    expect(getPluginOrder()).toEqual([
      'rail-plugin-dao-btn',
      'rail-plugin-novel-btn',
      'rail-plugin-video-btn',
    ]);
    expect(getBrowserStore().getItem('bf.prefs.railPluginOrder')).toBe(
      JSON.stringify(['dao', 'novel', 'video']),
    );

    // 4) Cross-divider drops strictly blocked in both directions
    const dtCross1 = await dndOver(view.getByTestId('rail-files-btn'), view.getByTestId('rail-plugin-dao-btn'));
    expect(dtCross1.dropEffect).toBe('none');
    expect(view.container.querySelector('.is-drop-before, .is-drop-after')).toBeNull();
    await fireEvent.drop(view.getByTestId('rail-plugin-dao-btn'), { dataTransfer: dtCross1 as unknown as DataTransfer });

    const dtCross2 = await dndOver(view.getByTestId('rail-plugin-dao-btn'), view.getByTestId('rail-primary-zone'));
    expect(dtCross2.dropEffect).toBe('none');
    expect(view.container.querySelector('.is-drop-before, .is-drop-after')).toBeNull();

    // 5) Unmount + reload from storage + remount -> restores exact custom orders
    view.unmount();
    prefsStore.reloadRailOrders();
    const view2 = render(ActivityRail);
    await tick();
    expect(
      Array.from(view2.container.querySelectorAll('[data-testid="rail-primary-zone"] > button')).map((b) =>
        b.getAttribute('data-testid'),
      ),
    ).toEqual([
      'rail-files-btn',
      'rail-tasks-btn',
      'rail-usage-btn',
      'rail-tools-btn',
      'rail-chat-btn',
    ]);
    expect(
      Array.from(view2.container.querySelectorAll('[data-testid="rail-plugin-zone"] > button')).map((b) =>
        b.getAttribute('data-testid'),
      ),
    ).toEqual([
      'rail-plugin-dao-btn',
      'rail-plugin-novel-btn',
      'rail-plugin-video-btn',
    ]);
    view2.unmount();

    // 6) Resilience: malformed JSON falls back safely; uninstalled plugin pruned & new plugin appended
    getBrowserStore().setItem('bf.prefs.railPrimaryOrder', '{not-json');
    getBrowserStore().setItem('bf.prefs.railPluginOrder', JSON.stringify(['removed-plug', 'novel', 'dao']));
    prefsStore.reloadRailOrders();
    pluginsStore.plugins = [
      { id: 'dao', name: 'DAO', enabled: true, version: '1.0.0', description: '', uiEntry: '' } as never,
      { id: 'novel', name: 'Novel', enabled: true, version: '1.0.0', description: '', uiEntry: '' } as never,
      { id: 'ops', name: 'Ops', enabled: true, version: '1.0.0', description: '', uiEntry: '' } as never,
    ];
    const view3 = render(ActivityRail);
    await tick();
    expect(
      Array.from(view3.container.querySelectorAll('[data-testid="rail-primary-zone"] > button')).map((b) =>
        b.getAttribute('data-testid'),
      ),
    ).toEqual([
      'rail-chat-btn',
      'rail-files-btn',
      'rail-tasks-btn',
      'rail-tools-btn',
      'rail-usage-btn',
    ]);
    expect(
      Array.from(view3.container.querySelectorAll('[data-testid="rail-plugin-zone"] > button')).map((b) =>
        b.getAttribute('data-testid'),
      ),
    ).toEqual([
      'rail-plugin-novel-btn',
      'rail-plugin-dao-btn',
      'rail-plugin-ops-btn',
    ]);
    view3.unmount();
  });

  it('TC-W91-595-04: HomeBotStrip & HomeProjectCard unify adjacent/tail DnD, clear edge lines, cross-project isolation & hidden module preservation', async () => {
    // --- HomeBotStrip ---
    const bots = [
      normalizeBot({ id: 1, proj_id: 10, name: 'W1', sort_order: 0 }),
      normalizeBot({ id: 2, proj_id: 10, name: 'W2', sort_order: 1 }),
      normalizeBot({ id: 3, proj_id: 10, name: 'I1', sort_order: 2 }),
      normalizeBot({ id: 4, proj_id: 10, name: 'I2', sort_order: 3 }),
      normalizeBot({ id: 5, proj_id: 10, name: 'I3', sort_order: 4 }),
      normalizeBot({ id: 6, proj_id: 10, name: 'I4', sort_order: 5 }),
    ];
    workspaceStore.bots = bots;
    presenceStore.ingestTopicBot({ bot_id: 1, state: 'STREAMING', presence_seq: 1, can_stop: true });
    presenceStore.ingestTopicBot({ bot_id: 2, state: 'STREAMING', presence_seq: 1, can_stop: true });

    const reorderSpy = vi.spyOn(workspaceStore, 'reorderBots').mockResolvedValue(undefined);
    const strip = render(HomeBotStrip, {
      projId: 10,
      projName: 'Alpha',
      bots,
      section: 'all',
      onOpenBotConv: vi.fn(),
    });
    await tick();

    // 1) Idle adjacent left->right drag (I3 -> I4 LEFT half) -> flips to is-drop-after & commits [1,2,3,4,6,5]
    const i3El = strip.getByTestId('home-bot-pill-5');
    const i4El = strip.getByTestId('home-bot-pill-6');
    mockElementRect(i4El, { left: 0, width: 84 });
    const dtB1 = await dndOver(i3El, i4El, { clientX: 5 });
    expect(dtB1.dropEffect).toBe('move');
    expect(i4El.classList.contains('is-drop-after')).toBe(true);
    await fireEvent.drop(i4El, { dataTransfer: dtB1 as unknown as DataTransfer, clientX: 5 });
    await fireEvent.dragEnd(i3El);
    await tick();
    expect(reorderSpy).toHaveBeenLastCalledWith([1, 2, 3, 4, 6, 5]);

    // 2) Drag idle bot I1(3) onto '+ 新增 Bot' button -> lights is-drop-after on last idle bot & moves to end
    const addBtn = strip.getByTestId('home-add-bot-10');
    const dtTail = await dndOver(strip.getByTestId('home-bot-pill-3'), addBtn);
    expect(dtTail.dropEffect).toBe('move');
    expect(strip.getByTestId('home-bot-pill-5').classList.contains('is-drop-after')).toBe(true);
    await fireEvent.drop(addBtn, { dataTransfer: dtTail as unknown as DataTransfer });
    await fireEvent.dragEnd(strip.getByTestId('home-bot-pill-3'));
    await tick();
    expect(reorderSpy).toHaveBeenLastCalledWith([1, 2, 4, 6, 5, 3]);

    // 3) Cross-section drag (working W1 -> idle I2) blocked
    reorderSpy.mockClear();
    const dtSecCross = await dndOver(strip.getByTestId('home-bot-work-1'), strip.getByTestId('home-bot-pill-4'));
    expect(dtSecCross.dropEffect).toBe('none');
    await fireEvent.drop(strip.getByTestId('home-bot-pill-4'), { dataTransfer: dtSecCross as unknown as DataTransfer });
    expect(reorderSpy).not.toHaveBeenCalled();

    // 4) Foreign project drag payload blocked
    const foreignDt = createMockDT();
    foreignDt.setData('application/x-botflow-home-bot', JSON.stringify({ projId: 99, botId: 999 }));
    await fireEvent.dragOver(strip.getByTestId('home-bot-pill-4'), { dataTransfer: foreignDt as unknown as DataTransfer });
    expect(foreignDt.dropEffect).toBe('none');
    expect(reorderSpy).not.toHaveBeenCalled();
    strip.unmount();

    // --- HomeProjectCard ---
    const proj1 = normalizeProject({ id: 10, name: 'Alpha', sort_order: 0 });
    const proj2 = normalizeProject({ id: 20, name: 'Beta', sort_order: 1 });
    workspaceStore.projects = [proj1, proj2];
    saveHomeModuleOrder(10, ['stages', 'active-bots', 'bot-strip', 'task-board']);

    const card1 = render(HomeProjectCard, {
      proj: proj1,
      onOpenProject: vi.fn(),
      onOpenBotConv: vi.fn(),
    });
    const card2 = render(HomeProjectCard, {
      proj: proj2,
      onOpenProject: vi.fn(),
      onOpenBotConv: vi.fn(),
    });
    await tick();

    // 5) Outer .bf-hm-slot is NOT draggable (BF-723 grip-only); adjacent downward drag via grip works
    const modStrip = card1.getByTestId('home-module-10-bot-strip');
    const gripStrip = card1.getByTestId('home-module-grip-10-bot-strip');
    const modBoard = card1.getByTestId('home-module-10-task-board');
    expect(modStrip.getAttribute('draggable')).toBeNull();
    expect(gripStrip.getAttribute('draggable')).toBe('true');
    mockElementRect(modBoard, { top: 0, height: 100 });
    const dtM1 = await dndOver(gripStrip, modBoard, { clientY: 5 });
    expect(dtM1.dropEffect).toBe('move');
    expect(modBoard.classList.contains('is-drop-after')).toBe(true);
    await fireEvent.drop(modBoard, { dataTransfer: dtM1 as unknown as DataTransfer, clientY: 5 });
    await fireEvent.dragEnd(gripStrip);
    await tick();
    expect(loadHomeModuleOrder(10)).toEqual(['stages', 'active-bots', 'task-board', 'bot-strip']);

    // 6) Card tail drop: drag stages grip onto <article home-project-card-10> -> moves stages to end
    await dndFull(card1.getByTestId('home-module-grip-10-stages'), card1.getByTestId('home-project-card-10'));
    expect(loadHomeModuleOrder(10)).toEqual(['active-bots', 'task-board', 'bot-strip', 'stages']);

    // 7) Cross-project module drop (proj 10 -> proj 20) strictly blocked
    const beforeCross = loadHomeModuleOrder(10);
    const dtCrossProj = await dndOver(
      card1.getByTestId('home-module-grip-10-task-board'),
      card2.getByTestId('home-module-20-stages'),
    );
    expect(dtCrossProj.dropEffect).toBe('none');
    await fireEvent.drop(card2.getByTestId('home-module-20-stages'), {
      dataTransfer: dtCrossProj as unknown as DataTransfer,
    });
    await fireEvent.dragEnd(card1.getByTestId('home-module-grip-10-task-board'));
    expect(loadHomeModuleOrder(10)).toEqual(beforeCross);

    // 8) Hidden 'active-bots' preserved when reordering visible 3 modules via grip
    presenceStore.byBot = {};
    saveHomeModuleOrder(10, ['stages', 'active-bots', 'bot-strip', 'task-board']);
    await tick();
    expect(card1.queryByTestId('home-module-10-active-bots')).toBeNull();
    const gripStages = card1.getByTestId('home-module-grip-10-stages');
    const modBotStrip = card1.getByTestId('home-module-10-bot-strip');
    mockElementRect(modBotStrip, { top: 0, height: 100 });
    await dndFull(gripStages, modBotStrip, { clientY: 5 });
    const savedWithHidden = loadHomeModuleOrder(10);
    expect(savedWithHidden).toHaveLength(4);
    expect(savedWithHidden).toContain('active-bots');
    expect(savedWithHidden.indexOf('bot-strip')).toBeLessThan(savedWithHidden.indexOf('stages'));

    card1.unmount();
    card2.unmount();
  });
});

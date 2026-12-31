import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import type { RpcTransportRequest } from '../rpc/client';
import { formatRpcError, isDmBusyError } from '../rpc/error_format';
import { catalogStore } from '../bindings/catalog.svelte';
import { chatStore } from '../bindings/chat.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { presenceStore, type BotPresenceState } from '../bindings/presence.svelte';
import { routerStore } from '../bindings/router.svelte';
import { sidebarTreeStore } from '../bindings/sidebar_tree.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot, normalizeProject } from '../bindings/workspace_normalizers';
import { positionAnchoredTip } from '../components/chat/voice_wave_meter';
import { parseMarkdownBlocksIncremental } from '../components/common/markdown_blocks';
import SidebarProjectTree from '../shells/wide/sidebar/SidebarProjectTree.svelte';
import {
  canDropSidebarItem,
  computeReorderedIds,
  isInteractiveSubControl,
  makeSidebarParentKey,
} from '../shells/wide/sidebar/sidebar_tree_drag';
import { mockRpcTransport } from './test_harness';

const CJK_RE = /[\u4e00-\u9fff]/;
const EMOJI_RE = /\p{Extended_Pictographic}/u;

async function readUiText(relPath: string): Promise<string> {
  const fsMod = (await import(/* @vite-ignore */ ['node', 'fs'].join(':'))) as {
    readFileSync: (p: string, enc: 'utf8') => string;
  };
  return fsMod.readFileSync(relPath, 'utf8');
}

function parseParams(req: RpcTransportRequest): Record<string, unknown> {
  if (!req.bodyBytes || req.bodyBytes.byteLength === 0) return {};
  try {
    const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as {
      params?: Record<string, unknown>;
    };
    return parsed.params ?? {};
  } catch {
    return {};
  }
}

function createDragDataTransfer() {
  const store = new Map<string, string>();
  return {
    effectAllowed: 'uninitialized',
    dropEffect: 'none',
    setData: (k: string, v: string) => store.set(k, v),
    getData: (k: string) => store.get(k) ?? '',
  };
}

async function dragAndDrop(source: Element, target: Element, clientY = 0): Promise<void> {
  const dt = createDragDataTransfer();
  await fireEvent(source, Object.assign(new Event('dragstart', { bubbles: true, cancelable: true }), { dataTransfer: dt }));
  await fireEvent(
    target,
    Object.assign(new Event('dragover', { bubbles: true, cancelable: true }), { dataTransfer: dt, clientY }),
  );
  await fireEvent(
    target,
    Object.assign(new Event('drop', { bubbles: true, cancelable: true }), { dataTransfer: dt, clientY }),
  );
  await fireEvent(source, Object.assign(new Event('dragend', { bubbles: true, cancelable: true }), { dataTransfer: dt }));
  await tick();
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

describe('W8 L1 regressions: BF-589 3-level sibling DnD + BF-590 Plan A & anti-occlusion', () => {
  afterEach(() => {
    vi.restoreAllMocks();
    workspaceStore.projects = [];
    workspaceStore.bots = [];
    workspaceStore.groups = [];
    chatStore.conversations = [];
    chatStore.messagesByConv = {};
    chatStore.queuedByConv = {};
    chatStore.withdrawError = null;
    chatStore.lastTurnStatusByConv = {};
    presenceStore.byBot = {};
    streamStore.clearConv(5901);
    streamStore.clearConv(5902);
    sidebarTreeStore.reset();
    prefsStore.setLang('zh-CN');
    catalogStore.supportsSteerByVendor = {};
  });

  it('TC-W8-589-L1-01 & L1-07: Level 1 active project DnD reorders via chat.proj.update and ignores self-drop/archived', async () => {
    workspaceStore.projects = [
      normalizeProject({ id: 1, name: 'Proj-1', work_dir: '/p1', sort_order: 0, manager_bot_id: 11 }),
      normalizeProject({ id: 2, name: 'Proj-2', work_dir: '/p2', sort_order: 1, manager_bot_id: 21 }),
      normalizeProject({ id: 3, name: 'Proj-3', work_dir: '/p3', sort_order: 2, manager_bot_id: 31 }),
      normalizeProject({ id: 4, name: 'Proj-Arch', work_dir: '/p4', archived: true, sort_order: 0 }),
    ];

    const rpcLog: Array<{ method: string; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      rpcLog.push({ method: req.method, params: parseParams(req) });
      return { ok: true, result: { ok: true } };
    });

    const view = renderSidebarTree('', 1);
    await tick();

    const getActiveProjOrder = () =>
      Array.from(view.container.querySelectorAll('[data-drag-level="project"]')).map((el) =>
        Number(el.getAttribute('data-drag-id')),
      );
    expect(getActiveProjOrder()).toEqual([1, 2, 3]);

    // Drag P3 before P1 (clientY=0 -> before)
    const row3 = view.container.querySelector('[data-drag-level="project"][data-drag-id="3"]')!;
    const row1 = view.container.querySelector('[data-drag-level="project"][data-drag-id="1"]')!;
    await dragAndDrop(row3, row1, 0);

    expect(getActiveProjOrder()).toEqual([3, 1, 2]);
    await waitFor(() => expect(rpcLog.filter((c) => c.method === 'chat.proj.update').length).toBe(3));
    const projUpdates = rpcLog.filter((c) => c.method === 'chat.proj.update');
    expect(projUpdates.map((c) => c.params)).toEqual([
      { id: 3, sort_order: 0 },
      { id: 1, sort_order: 1 },
      { id: 2, sort_order: 2 },
    ]);
    // Must not overwrite name/work_dir/archived/manager_bot_id
    for (const u of projUpdates) {
      expect(Object.keys(u.params).sort()).toEqual(['id', 'sort_order']);
    }

    // No-op self drop triggers 0 extra RPCs
    const rpcBeforeSelf = rpcLog.length;
    await dragAndDrop(row3, row3, 0);
    expect(rpcLog.length).toBe(rpcBeforeSelf);

    // Drag P1 after P2 (clientY=30 -> after) -> [3, 2, 1]
    const row1Again = view.container.querySelector('[data-drag-level="project"][data-drag-id="1"]')!;
    const row2 = view.container.querySelector('[data-drag-level="project"][data-drag-id="2"]')!;
    await dragAndDrop(row1Again, row2, 30);
    expect(getActiveProjOrder()).toEqual([3, 2, 1]);

    // Archived project is not draggable and unaffected
    expect(view.container.querySelector('[data-drag-id="4"]')).toBeNull();
    expect(workspaceStore.getProject(4)?.archived).toBe(true);
    view.unmount();
  });

  it('TC-W8-589-L1-02 & L1-03: Level 2 multi-foreman DnD (with locked Tier-1 Director) & Level 3 subBot DnD (mixed pinned + permMode=turbo) stay ordered without bouncing or downgrading perm_mode', async () => {
    workspaceStore.projects = [
      normalizeProject({ id: 1, name: 'Alpha', sort_order: 0, manager_bot_id: 100 }),
    ];
    workspaceStore.bots = [
      normalizeBot({ id: 100, proj_id: 1, group_id: null, name: 'Director', role: '一级项目管理', is_manager: true, sort_order: -1, perm_mode: 'default' }),
      normalizeBot({ id: 101, proj_id: 1, group_id: 10, name: 'Lead-1', role: 'foreman', org_role: 'foreman', sort_order: 0, perm_mode: 'default' }),
      normalizeBot({ id: 102, proj_id: 1, group_id: 20, name: 'Lead-2', role: 'foreman', org_role: 'foreman', sort_order: 1, perm_mode: 'default' }),
      normalizeBot({ id: 103, proj_id: 1, group_id: 30, name: 'Lead-3', role: 'foreman', org_role: 'foreman', sort_order: 2, perm_mode: 'default' }),
      normalizeBot({ id: 201, proj_id: 1, group_id: 10, name: 'Sub-1', role: 'dev', is_manager: false, pinned: true, sort_order: 0, perm_mode: 'turbo' }),
      normalizeBot({ id: 202, proj_id: 1, group_id: 10, name: 'Sub-2', role: 'qa', is_manager: false, pinned: false, sort_order: 1, perm_mode: 'default' }),
      normalizeBot({ id: 203, proj_id: 1, group_id: 10, name: 'Sub-3', role: 'ui', is_manager: false, pinned: false, sort_order: 2, perm_mode: 'default' }),
    ];
    sidebarTreeStore.setProjExpanded(1, true);
    sidebarTreeStore.setLeadExpanded(101, true);

    const rpcLog: Array<{ method: string; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      rpcLog.push({ method: req.method, params: parseParams(req) });
      return { ok: true, result: { ok: true } };
    });

    const onOpenBotMenu = vi.fn();
    const view = render(SidebarProjectTree, {
      activeProjId: 1,
      activeConvId: null,
      searchQuery: '',
      onSelectBot: vi.fn(),
      onSelectConv: vi.fn(),
      onOpenProjectMenu: vi.fn(),
      onOpenProjectQuickAdd: vi.fn(),
      onOpenBotMenu,
      onOpenGroupConvMenu: vi.fn(),
    });
    await tick();

    const getLeadOrder = () =>
      Array.from(view.container.querySelectorAll('[data-drag-level="lead"]')).map((el) =>
        Number(el.getAttribute('data-drag-id')),
      );
    const getSubOrder = () =>
      Array.from(view.container.querySelectorAll('[data-drag-level="sub"]')).map((el) =>
        Number(el.getAttribute('data-drag-id')),
      );
    expect(getLeadOrder()).toEqual([101, 102, 103]);
    expect(getSubOrder()).toEqual([201, 202, 203]);

    // Drag Lead-3 before primary Lead-1 -> MUST NOT bounce back to [101, 102, 103]
    await dragAndDrop(
      view.container.querySelector('[data-drag-level="lead"][data-drag-id="103"]')!,
      view.container.querySelector('[data-drag-level="lead"][data-drag-id="101"]')!,
      0,
    );
    expect(getLeadOrder()).toEqual([103, 101, 102]);

    // Tier-1 director (id=100) stays locked & reports isPrimaryManager=true on context menu
    await fireEvent.contextMenu(view.container.querySelector('[data-testid="sidebar-director-row-100"]')!);
    expect(onOpenBotMenu).toHaveBeenLastCalledWith(expect.anything(), 1, expect.objectContaining({ id: 100 }), true);

    // Drag non-pinned Sub-3 before pinned Sub-1 (permMode='turbo') -> stays [203, 201, 202]
    rpcLog.length = 0;
    await dragAndDrop(
      view.container.querySelector('[data-drag-level="sub"][data-drag-id="203"]')!,
      view.container.querySelector('[data-drag-level="sub"][data-drag-id="201"]')!,
      0,
    );
    expect(getSubOrder()).toEqual([203, 201, 202]);
    await waitFor(() => expect(rpcLog.filter((c) => c.method === 'chat.bot.update').length).toBe(3));
    for (const c of rpcLog.filter((x) => x.method === 'chat.bot.update')) {
      expect(c.params.perm_mode).toBeUndefined();
      expect(c.params.group_id).toBeUndefined();
      expect(c.params.is_manager).toBeUndefined();
    }
    expect(workspaceStore.getBot(201)?.permMode).toBe('turbo');
    view.unmount();
  });

  it('TC-W8-589-L1-04: all cross-level & cross-parent drag pairs are 100% blocked with 0 RPCs and 0 mutations', async () => {
    // Pure guard exhaustive matrix
    const p1 = { level: 'project' as const, id: 1, parentKey: 'root' };
    const l1a = { level: 'lead' as const, id: 101, parentKey: makeSidebarParentKey('lead', 1) };
    const l2a = { level: 'lead' as const, id: 201, parentKey: makeSidebarParentKey('lead', 2) };
    const b1a = { level: 'sub' as const, id: 301, parentKey: makeSidebarParentKey('sub', 1, 101) };
    const b1b = { level: 'sub' as const, id: 302, parentKey: makeSidebarParentKey('sub', 1, 102) };
    const b2a = { level: 'sub' as const, id: 401, parentKey: makeSidebarParentKey('sub', 2, 201) };

    const forbiddenPairs = [
      [p1, l1a], [l1a, p1],
      [p1, b1a], [b1a, p1],
      [l1a, b1a], [b1a, l1a],
      [l1a, l2a], [l2a, l1a],
      [b1a, b1b], [b1b, b1a],
      [b1a, b2a], [b2a, b1a],
    ] as const;
    for (const [src, dst] of forbiddenPairs) {
      expect(canDropSidebarItem(src, dst)).toBe(false);
    }
    expect(computeReorderedIds([1, 2, 3], 2, 2, 'before')).toBeNull();
    expect(computeReorderedIds([1, 2, 3], 1, 2, 'before')).toBeNull();

    // DOM-level negative verification
    workspaceStore.projects = [
      normalizeProject({ id: 1, name: 'P1', sort_order: 0, manager_bot_id: 100 }),
      normalizeProject({ id: 2, name: 'P2', sort_order: 1, manager_bot_id: 200 }),
    ];
    workspaceStore.bots = [
      normalizeBot({ id: 100, proj_id: 1, group_id: null, name: 'Dir1', is_manager: true, sort_order: -1 }),
      normalizeBot({ id: 101, proj_id: 1, group_id: 10, name: 'L1a', org_role: 'foreman', sort_order: 0 }),
      normalizeBot({ id: 102, proj_id: 1, group_id: 11, name: 'L1b', org_role: 'foreman', sort_order: 1 }),
      normalizeBot({ id: 301, proj_id: 1, group_id: 10, name: 'B1a1', is_manager: false, sort_order: 0 }),
      normalizeBot({ id: 302, proj_id: 1, group_id: 11, name: 'B1b1', is_manager: false, sort_order: 0 }),
      normalizeBot({ id: 200, proj_id: 2, group_id: null, name: 'Dir2', is_manager: true, sort_order: -1 }),
      normalizeBot({ id: 201, proj_id: 2, group_id: 20, name: 'L2a', org_role: 'foreman', sort_order: 0 }),
      normalizeBot({ id: 401, proj_id: 2, group_id: 20, name: 'B2a1', is_manager: false, sort_order: 0 }),
    ];
    sidebarTreeStore.setProjExpanded(1, true);
    sidebarTreeStore.setProjExpanded(2, true);
    sidebarTreeStore.setLeadExpanded(101, true);
    sidebarTreeStore.setLeadExpanded(102, true);
    sidebarTreeStore.setLeadExpanded(201, true);

    const rpcLog: string[] = [];
    mockRpcTransport(async (req) => {
      rpcLog.push(req.method);
      return { ok: true, result: { ok: true } };
    });

    const view = renderSidebarTree('', 1);
    await tick();
    rpcLog.length = 0;

    const rowP1 = view.container.querySelector('[data-drag-level="project"][data-drag-id="1"]')!;
    const rowL1a = view.container.querySelector('[data-drag-level="lead"][data-drag-id="101"]')!;
    const rowL2a = view.container.querySelector('[data-drag-level="lead"][data-drag-id="201"]')!;
    const rowB1a = view.container.querySelector('[data-drag-level="sub"][data-drag-id="301"]')!;
    const rowB1b = view.container.querySelector('[data-drag-level="sub"][data-drag-id="302"]')!;
    const rowB2a = view.container.querySelector('[data-drag-level="sub"][data-drag-id="401"]')!;

    await dragAndDrop(rowP1, rowL1a, 0);
    await dragAndDrop(rowL1a, rowB1a, 0);
    await dragAndDrop(rowL1a, rowL2a, 0);
    await dragAndDrop(rowB1a, rowB1b, 0);
    await dragAndDrop(rowB1a, rowB2a, 0);

    expect(rpcLog).toEqual([]);
    expect(workspaceStore.getBot(301)?.projId).toBe(1);
    expect(workspaceStore.getBot(301)?.groupId).toBe(10);
    expect(workspaceStore.getBot(201)?.projId).toBe(2);
    view.unmount();
  });

  it('TC-W8-589-L1-05: search filter disables draggable across all 3 levels, sub-controls block dragstart, and RPC failure rolls back optimistically', async () => {
    workspaceStore.projects = [
      normalizeProject({ id: 1, name: 'Alpha', sort_order: 0, manager_bot_id: 11 }),
      normalizeProject({ id: 2, name: 'Alpha-2', sort_order: 1, manager_bot_id: 21 }),
    ];
    workspaceStore.bots = [
      normalizeBot({ id: 11, proj_id: 1, name: 'AlphaDirector', is_manager: true, sort_order: -1 }),
      normalizeBot({ id: 13, proj_id: 1, name: 'AlphaForeman', org_role: 'foreman', sort_order: 0 }),
      normalizeBot({ id: 12, proj_id: 1, name: 'AlphaSub', is_manager: false, sort_order: 1 }),
    ];

    const rpcLog: string[] = [];
    mockRpcTransport(async (req) => {
      rpcLog.push(req.method);
      if (req.method === 'chat.proj.update') {
        return { ok: false, error: { code: -8, name: 'DM_IO', message: 'disk error' } };
      }
      return { ok: true, result: { projects: workspaceStore.projects, bots: workspaceStore.bots } };
    });

    // 1) Search active -> all draggable === 'false'
    const view = renderSidebarTree('Alpha', 1);
    await tick();
    rpcLog.length = 0;
    const dragRows = Array.from(view.container.querySelectorAll('[data-drag-level]'));
    expect(dragRows.length).toBeGreaterThanOrEqual(4);
    for (const el of dragRows) {
      expect(el.getAttribute('draggable')).toBe('false');
    }
    await dragAndDrop(
      view.container.querySelector('[data-drag-level="project"][data-drag-id="2"]')!,
      view.container.querySelector('[data-drag-level="project"][data-drag-id="1"]')!,
      0,
    );
    expect(rpcLog).toEqual([]);

    // 2) Clear search -> draggable restored & interactive sub-control guard works
    await view.rerender({
      activeProjId: 1,
      activeConvId: null,
      searchQuery: '',
      onSelectBot: vi.fn(),
      onSelectConv: vi.fn(),
      onOpenProjectMenu: vi.fn(),
      onOpenProjectQuickAdd: vi.fn(),
      onOpenBotMenu: vi.fn(),
      onOpenGroupConvMenu: vi.fn(),
      onRestoreProject: vi.fn(),
    });
    await tick();
    const addBtn = screen.getByTestId('sidebar-proj-add-1');
    expect(isInteractiveSubControl(addBtn)).toBe(true);
    expect(
      view.container.querySelector('[data-drag-level="project"][data-drag-id="1"]')?.getAttribute('draggable'),
    ).toBe('true');

    // 3) RPC failure rolls back optimistic project order cleanly
    await expect(workspaceStore.reorderProjects([2, 1])).rejects.toThrow();
    expect(workspaceStore.projects.map((p) => p.id)).toEqual([1, 2]);
    expect(workspaceStore.getProject(1)?.sortOrder).toBe(0);
    expect(workspaceStore.getProject(2)?.sortOrder).toBe(1);

    // 4) Cold restart snapshot preserves persisted sort_order
    workspaceStore.applySnapshot({
      projects: [
        { id: 1, name: 'Alpha', sort_order: 1 },
        { id: 2, name: 'Alpha-2', sort_order: 0 },
      ],
    });
    expect(workspaceStore.projects.map((p) => p.id)).toEqual([2, 1]);
    view.unmount();
  });

  it('TC-W8-590-L1-01 & L1-04 (BF-622/623 migrated): chat-pane.css has 0 legacy queue rules, DM_BUSY/QUEUE_FULL copy updated, positionAnchoredTip positions cleanly, and incremental Markdown freezes closed blocks', async () => {
    const chatPaneCss = await readUiText('src/components/chat/chat_pane.css');
    expect(chatPaneCss).not.toContain('.bf-busy-dock');
    expect(chatPaneCss).not.toContain('.bf-q-box');
    expect(chatPaneCss).not.toContain('.bf-q-head');

    const dmBusyErr = { code: -7, errorName: 'DM_BUSY', message: 'DM_BUSY' };
    expect(isDmBusyError(dmBusyErr)).toBe(true);
    expect(formatRpcError(dmBusyErr)).not.toContain('暂不可插队');
    expect(formatRpcError({ code: -207012, message: 'queue full' })).toContain('离线待发');

    const anchor = document.createElement('button');
    anchor.getBoundingClientRect = () =>
      ({ top: 744, bottom: 774, left: 950, right: 980, width: 30, height: 30, x: 950, y: 744, toJSON: () => ({}) });
    const tip = document.createElement('div');
    tip.getBoundingClientRect = () =>
      ({ top: 0, bottom: 44, left: 0, right: 260, width: 260, height: 44, x: 0, y: 0, toJSON: () => ({}) });
    document.body.append(anchor, tip);

    positionAnchoredTip(anchor, tip);
    const tipTop = parseFloat(tip.style.top);
    expect(tipTop + 44).toBeLessThanOrEqual(744);
    anchor.remove();
    tip.remove();

    // BF-623: 5000-char incremental Markdown keeps === references for closed blocks
    const paragraphs = Array.from({ length: 50 }, (_, i) => `Paragraph ${i}: ${'x'.repeat(95)}`).join('\n\n');
    const blocks1 = parseMarkdownBlocksIncremental('w8-stream-key', `${paragraphs}\n\nTail frame 1`, 'light', true);
    const blocks2 = parseMarkdownBlocksIncremental('w8-stream-key', `${paragraphs}\n\nTail frame 1 more tokens`, 'light', true);
    expect(blocks1.length).toBeGreaterThanOrEqual(50);
    expect(blocks2.length).toBe(blocks1.length);
    for (let i = 0; i < blocks1.length - 1; i += 1) {
      expect(blocks2[i]).toBe(blocks1[i]);
    }
  });
});

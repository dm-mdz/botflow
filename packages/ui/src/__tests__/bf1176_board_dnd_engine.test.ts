// @vitest-environment jsdom
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { projectGroupsStore } from '../bindings/project_groups.svelte';
import {
  attachBoardLongPressDnd,
  BOARD_LONGPRESS_CANCEL_PX,
  BOARD_LONGPRESS_DELAY_MS,
  IDLE_BOARD_DRAG_STATE,
  resolveBoardDropAction,
  type BoardDragSnapshot,
  type BoardDragState,
  type BoardDropAction,
} from '../lib/board_longpress_dnd';
import { mockRpcTransport, resetTestHarness } from './test_harness';

function mockRect(el: HTMLElement, top: number, height: number): void {
  el.getBoundingClientRect = () =>
    ({ top, bottom: top + height, left: 0, right: 320, width: 320, height, x: 0, y: top, toJSON: () => ({}) }) as DOMRect;
}

function makeTouchEvent(type: string, x: number, y: number, count = 1): Event {
  const ev = new Event(type, { bubbles: true, cancelable: true });
  const touch = { clientX: x, clientY: y };
  Object.defineProperty(ev, 'touches', { value: Array.from({ length: count }, () => touch) });
  Object.defineProperty(ev, 'changedTouches', { value: [touch] });
  return ev;
}

describe('BF-1176 (#1510 A): ProjectGroups Reorder + Pure Long-Press DnD Engine', () => {
  beforeEach(() => {
    resetTestHarness();
    projectGroupsStore.reset();
  });

  afterEach(() => {
    mockRpcTransport(null);
    projectGroupsStore.reset();
    vi.useRealTimers();
    vi.restoreAllMocks();
  });

  it('projectGroupsStore.reorderGroups reorders with sequential sortOrder, preserves unlisted tail, skips no-op, and persists RPC 5943', async () => {
    const saves: Array<Record<string, unknown>> = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'workspace.proj_groups.set') {
        const body = req.bodyBytes ? JSON.parse(new TextDecoder().decode(req.bodyBytes)) : {};
        saves.push(body.params ?? {});
        return { ok: true, result: { ok: true, updated_ms: Date.now() } };
      }
      return { ok: true, result: {} };
    });

    const g1 = projectGroupsStore.createGroup('code', [101, 102])!;
    const g2 = projectGroupsStore.createGroup('搞钱', [201])!;
    const g3 = projectGroupsStore.createGroup('其他', [301])!;
    await projectGroupsStore.pushToServer();
    saves.length = 0;

    // No-op order returns false with 0 RPC calls
    expect(projectGroupsStore.reorderGroups([g1.id, g2.id, g3.id])).toBe(false);
    expect(saves).toHaveLength(0);

    // Partial list preserves unlisted g3 at tail & assigns sequential sortOrder 0..2
    expect(projectGroupsStore.reorderGroups([g2.id, g1.id])).toBe(true);
    expect(projectGroupsStore.sortedGroups.map((g) => [g.id, g.sortOrder])).toEqual([
      [g2.id, 0],
      [g1.id, 1],
      [g3.id, 2],
    ]);
    for (let i = 0; i < 8; i += 1) await Promise.resolve();
    expect(saves).toHaveLength(1);
  });

  it('projectGroupsStore.moveProjectInGroup handles intra-group, cross-group, drag-out to ungrouped, clamping, invalid inputs, and no-op', async () => {
    let saveCalls = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'workspace.proj_groups.set') {
        saveCalls += 1;
        return { ok: true, result: { ok: true, updated_ms: Date.now() } };
      }
      return { ok: true, result: {} };
    });

    const g1 = projectGroupsStore.createGroup('code', [11, 12, 13])!;
    const g2 = projectGroupsStore.createGroup('搞钱', [21])!;
    await projectGroupsStore.pushToServer();
    saveCalls = 0;

    // Invalid projId & nonexistent group rejected
    expect(projectGroupsStore.moveProjectInGroup(0, g1.id, 0)).toBe(false);
    expect(projectGroupsStore.moveProjectInGroup(11, 'pg_missing', 0)).toBe(false);
    // Same group & same index -> no-op
    expect(projectGroupsStore.moveProjectInGroup(11, g1.id, 0)).toBe(false);
    // Already ungrouped -> null -> no-op
    expect(projectGroupsStore.moveProjectInGroup(99, null)).toBe(false);
    expect(saveCalls).toBe(0);

    // Intra-group reorder: move 13 to index 0
    expect(projectGroupsStore.moveProjectInGroup(13, g1.id, 0)).toBe(true);
    expect(projectGroupsStore.groups.find((g) => g.id === g1.id)?.projectIds).toEqual([13, 11, 12]);

    // Cross-group move with clamped index (12 -> g2 at index 0)
    expect(projectGroupsStore.moveProjectInGroup(12, g2.id, 0)).toBe(true);
    expect(projectGroupsStore.groups.find((g) => g.id === g1.id)?.projectIds).toEqual([13, 11]);
    expect(projectGroupsStore.groups.find((g) => g.id === g2.id)?.projectIds).toEqual([12, 21]);

    // Ungrouped project into g2 (default end)
    expect(projectGroupsStore.moveProjectInGroup(99, g2.id)).toBe(true);
    expect(projectGroupsStore.groups.find((g) => g.id === g2.id)?.projectIds).toEqual([12, 21, 99]);

    // Drag-out to ungrouped (targetGroupId = null)
    expect(projectGroupsStore.moveProjectInGroup(21, null)).toBe(true);
    expect(projectGroupsStore.groups.find((g) => g.id === g2.id)?.projectIds).toEqual([12, 99]);
    for (let i = 0; i < 8; i += 1) await Promise.resolve();
    expect(saveCalls).toBeGreaterThanOrEqual(1);
  });

  it('resolveBoardDropAction covers all 4 outcomes (reorder-groups, reorder-ungrouped, move-to-group, move-to-ungrouped) and no-ops', () => {
    const snap: BoardDragSnapshot = {
      groupIds: ['g1', 'g2'],
      groupProjectIds: { g1: [10, 11], g2: [20] },
      ungroupedProjectIds: [30, 31],
    };

    // 1) reorder-groups
    expect(
      resolveBoardDropAction({ kind: 'group', dragId: 'g2', sourceGroupId: null }, { kind: 'group', targetId: 'g1', mode: 'before', targetGroupId: null }, snap),
    ).toEqual({ type: 'reorder-groups', orderedIds: ['g2', 'g1'] });
    expect(
      resolveBoardDropAction({ kind: 'group', dragId: 'g1', sourceGroupId: null }, { kind: 'group', targetId: 'g1', mode: 'before', targetGroupId: null }, snap),
    ).toBeNull();

    // 2) reorder-ungrouped
    expect(
      resolveBoardDropAction({ kind: 'project', dragId: 31, sourceGroupId: null }, { kind: 'project', targetId: 30, mode: 'before', targetGroupId: null }, snap),
    ).toEqual({ type: 'reorder-ungrouped', orderedIds: [31, 30] });

    // 3) move-to-group (intra-group, cross-group card, group bar 'into')
    expect(
      resolveBoardDropAction({ kind: 'project', dragId: 11, sourceGroupId: 'g1' }, { kind: 'project', targetId: 10, mode: 'before', targetGroupId: 'g1' }, snap),
    ).toEqual({ type: 'move-to-group', projId: 11, targetGroupId: 'g1', targetIndex: 0 });
    expect(
      resolveBoardDropAction({ kind: 'project', dragId: 10, sourceGroupId: 'g1' }, { kind: 'project', targetId: 20, mode: 'after', targetGroupId: 'g2' }, snap),
    ).toEqual({ type: 'move-to-group', projId: 10, targetGroupId: 'g2', targetIndex: 1 });
    expect(
      resolveBoardDropAction({ kind: 'project', dragId: 30, sourceGroupId: null }, { kind: 'group', targetId: 'g2', mode: 'into', targetGroupId: 'g2' }, snap),
    ).toEqual({ type: 'move-to-group', projId: 30, targetGroupId: 'g2', targetIndex: 1 });
    // Dropping onto own group bar -> null
    expect(
      resolveBoardDropAction({ kind: 'project', dragId: 10, sourceGroupId: 'g1' }, { kind: 'group', targetId: 'g1', mode: 'into', targetGroupId: 'g1' }, snap),
    ).toBeNull();

    // 4) move-to-ungrouped (ungrouped-zone & onto ungrouped card)
    expect(
      resolveBoardDropAction({ kind: 'project', dragId: 10, sourceGroupId: 'g1' }, { kind: 'ungrouped-zone', targetId: 'ungrouped', mode: 'into', targetGroupId: null }, snap),
    ).toEqual({ type: 'move-to-ungrouped', projId: 10, orderedUngroupedIds: [30, 31, 10] });
    expect(
      resolveBoardDropAction({ kind: 'project', dragId: 10, sourceGroupId: 'g1' }, { kind: 'project', targetId: 30, mode: 'before', targetGroupId: null }, snap),
    ).toEqual({ type: 'move-to-ungrouped', projId: 10, orderedUngroupedIds: [10, 30, 31] });
    // Already ungrouped onto ungrouped-zone -> null
    expect(
      resolveBoardDropAction({ kind: 'project', dragId: 30, sourceGroupId: null }, { kind: 'ungrouped-zone', targetId: 'ungrouped', mode: 'into', targetGroupId: null }, snap),
    ).toBeNull();
  });

  it('attachBoardLongPressDnd: 380ms activation + 1-shot haptic + preventDefault ONLY when active + >8px scroll cancel + quick tap click intact + excluded controls', () => {
    vi.useFakeTimers();
    const scrollEl = document.createElement('div');
    mockRect(scrollEl, 0, 500);
    const g1El = document.createElement('div');
    g1El.dataset.boardDragKind = 'group';
    g1El.dataset.boardDragId = 'g1';
    mockRect(g1El, 0, 60);
    const g2El = document.createElement('div');
    g2El.dataset.boardDragKind = 'group';
    g2El.dataset.boardDragId = 'g2';
    mockRect(g2El, 60, 60);
    const chipBtn = document.createElement('button');
    chipBtn.className = 'bf-pg-avatar-btn';
    g1El.appendChild(chipBtn);
    const p1El = document.createElement('div');
    p1El.dataset.boardDragKind = 'project';
    p1El.dataset.boardDragId = '10';
    p1El.dataset.boardGroupId = 'g1';
    mockRect(p1El, 130, 80);
    const ungroupedZone = document.createElement('div');
    ungroupedZone.dataset.boardDropZone = 'ungrouped';
    mockRect(ungroupedZone, 240, 120);
    scrollEl.append(g1El, g2El, p1El, ungroupedZone);
    document.body.appendChild(scrollEl);

    const states: BoardDragState[] = [];
    const commits: BoardDropAction[] = [];
    let haptics = 0;
    const snap: BoardDragSnapshot = { groupIds: ['g1', 'g2'], groupProjectIds: { g1: [10], g2: [20] }, ungroupedProjectIds: [30] };
    const detach = attachBoardLongPressDnd(scrollEl, {
      getSnapshot: () => snap,
      onStateChange: (s) => states.push(s),
      onCommit: (a) => commits.push(a),
      triggerHaptic: () => { haptics += 1; },
    });

    try {
      // 1) Excluded interactive sub-control never arms
      chipBtn.dispatchEvent(makeTouchEvent('touchstart', 20, 20));
      vi.advanceTimersByTime(BOARD_LONGPRESS_DELAY_MS + 50);
      expect(haptics).toBe(0);
      expect(states).toEqual([]);
      chipBtn.dispatchEvent(makeTouchEvent('touchend', 20, 20));

      // 2) >8px movement before 380ms cancels timer with ZERO preventDefault (preserves native scroll/pull-to-refresh)
      g1El.dispatchEvent(makeTouchEvent('touchstart', 20, 20));
      const moveScroll = makeTouchEvent('touchmove', 20, 20 + BOARD_LONGPRESS_CANCEL_PX + 4);
      g1El.dispatchEvent(moveScroll);
      expect(moveScroll.defaultPrevented).toBe(false);
      vi.advanceTimersByTime(BOARD_LONGPRESS_DELAY_MS + 50);
      expect(haptics).toBe(0);
      expect(states).toEqual([]);
      g1El.dispatchEvent(makeTouchEvent('touchend', 20, 35));

      // 3) Quick tap (<380ms) never activates and never suppresses click!
      g1El.dispatchEvent(makeTouchEvent('touchstart', 20, 20));
      vi.advanceTimersByTime(120);
      g1El.dispatchEvent(makeTouchEvent('touchend', 20, 20));
      let tapClicks = 0;
      g1El.addEventListener('click', () => { tapClicks += 1; });
      g1El.dispatchEvent(new MouseEvent('click', { bubbles: true, cancelable: true }));
      expect(tapClicks).toBe(1);
      expect(haptics).toBe(0);

      // 4) Hold >= 380ms activates drag, fires 1-shot haptic, calls preventDefault on touchmove ONLY while active, commits reorder-groups, suppresses trailing synthetic click
      g1El.dispatchEvent(makeTouchEvent('touchstart', 20, 20));
      const preActiveMove = makeTouchEvent('touchmove', 20, 24);
      g1El.dispatchEvent(preActiveMove);
      expect(preActiveMove.defaultPrevented).toBe(false);
      vi.advanceTimersByTime(BOARD_LONGPRESS_DELAY_MS);
      expect(haptics).toBe(1);
      expect(states[states.length - 1]?.active).toBe(true);

      const dragMove = makeTouchEvent('touchmove', 20, 100);
      g1El.dispatchEvent(dragMove);
      expect(dragMove.defaultPrevented).toBe(true);
      expect(states[states.length - 1]?.dropTarget).toEqual({ kind: 'group', targetId: 'g2', mode: 'after', targetGroupId: null });

      g1El.dispatchEvent(makeTouchEvent('touchend', 20, 100));
      expect(commits).toEqual([{ type: 'reorder-groups', orderedIds: ['g2', 'g1'] }]);
      expect(states[states.length - 1]).toEqual(IDLE_BOARD_DRAG_STATE);

      // Trailing click within 250ms is suppressed
      g1El.dispatchEvent(new MouseEvent('click', { bubbles: true, cancelable: true }));
      expect(tapClicks).toBe(1);
      // After 250ms, normal clicks work again
      vi.advanceTimersByTime(260);
      g1El.dispatchEvent(new MouseEvent('click', { bubbles: true, cancelable: true }));
      expect(tapClicks).toBe(2);

      // 5) Grouped project dragged onto ungrouped drop zone commits move-to-ungrouped
      p1El.dispatchEvent(makeTouchEvent('touchstart', 20, 160));
      vi.advanceTimersByTime(BOARD_LONGPRESS_DELAY_MS);
      expect(haptics).toBe(2);
      p1El.dispatchEvent(makeTouchEvent('touchmove', 20, 280));
      p1El.dispatchEvent(makeTouchEvent('touchend', 20, 280));
      expect(commits[1]).toEqual({ type: 'move-to-ungrouped', projId: 10, orderedUngroupedIds: [30, 10] });
    } finally {
      detach();
      scrollEl.remove();
    }
  });
});

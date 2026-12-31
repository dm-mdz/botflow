import { hostBridge } from '../rpc/host_bridge';
import { computeListReorderedIds, resolveEffectiveDrop } from './list_dnd_helpers';

export const BOARD_LONGPRESS_DELAY_MS = 380;
export const BOARD_LONGPRESS_CANCEL_PX = 8;
const CFG = { edgeZone: 48, edgeMax: 10, clickSuppressMs: 250, touchDedupMs: 400 } as const;
const EXCLUDED_CONTROL_SELECTOR = 'input, textarea, select, [contenteditable="true"], .ph-proj-bot-more, .ph-util-corner, .ph-proj-bot-chip, .bf-pg-avatar-btn, .ph-summary-grp-btn';

export type BoardDragKind = 'group' | 'project';
export type BoardDropMode = 'before' | 'after' | 'into';
export interface BoardDropTarget { kind: BoardDragKind | 'ungrouped-zone'; targetId: string | number; mode: BoardDropMode; targetGroupId: string | null; }
export type BoardDropAction = { type: 'reorder-groups'; orderedIds: string[] } | { type: 'reorder-ungrouped'; orderedIds: number[] } | { type: 'move-to-group'; projId: number; targetGroupId: string; targetIndex: number } | { type: 'move-to-ungrouped'; projId: number; orderedUngroupedIds: number[] };
export interface BoardDragState { active: boolean; kind: BoardDragKind | null; dragId: string | number | null; sourceGroupId: string | null; deltaY: number; dropTarget: BoardDropTarget | null; }
export interface BoardDragSnapshot { groupIds: readonly string[]; groupProjectIds: Readonly<Record<string, readonly number[]>>; ungroupedProjectIds: readonly number[]; }
export interface BoardLongPressDndOptions { getSnapshot: () => BoardDragSnapshot; onStateChange: (state: BoardDragState) => void; onCommit: (action: BoardDropAction) => void; delayMs?: number; cancelPx?: number; triggerHaptic?: () => void; }
export const IDLE_BOARD_DRAG_STATE: BoardDragState = Object.freeze({ active: false, kind: null, dragId: null, sourceGroupId: null, deltaY: 0, dropTarget: null });

export function resolveBoardDropAction(state: Pick<BoardDragState, 'kind' | 'dragId' | 'sourceGroupId'>, target: BoardDropTarget | null, snapshot: BoardDragSnapshot): BoardDropAction | null {
  if (!target || !state.kind || state.dragId === null) return null;
  if (state.kind === 'group') {
    if (target.kind !== 'group' || target.mode === 'into') return null;
    const orderedIds = computeListReorderedIds(snapshot.groupIds, String(state.dragId), String(target.targetId), target.mode);
    return orderedIds ? { type: 'reorder-groups', orderedIds } : null;
  }
  const projId = Number(state.dragId);
  if (!Number.isSafeInteger(projId) || projId <= 0) return null;
  if (target.kind === 'group') {
    const targetGroupId = String(target.targetId);
    if (!snapshot.groupIds.includes(targetGroupId) || state.sourceGroupId === targetGroupId) return null;
    return { type: 'move-to-group', projId, targetGroupId, targetIndex: (snapshot.groupProjectIds[targetGroupId] ?? []).length };
  }
  if (target.kind === 'ungrouped-zone') {
    return state.sourceGroupId === null ? null : { type: 'move-to-ungrouped', projId, orderedUngroupedIds: [...snapshot.ungroupedProjectIds.filter((id) => id !== projId), projId] };
  }
  const targetProjId = Number(target.targetId);
  if (target.mode === 'into' || !Number.isSafeInteger(targetProjId) || targetProjId <= 0 || targetProjId === projId) return null;
  if (target.targetGroupId !== null) {
    if (!snapshot.groupIds.includes(target.targetGroupId)) return null;
    const members = snapshot.groupProjectIds[target.targetGroupId] ?? [];
    if (state.sourceGroupId === target.targetGroupId) {
      const next = computeListReorderedIds(members, projId, targetProjId, target.mode);
      return next ? { type: 'move-to-group', projId, targetGroupId: target.targetGroupId, targetIndex: next.indexOf(projId) } : null;
    }
    const idx = members.filter((id) => id !== projId).indexOf(targetProjId);
    return idx < 0 ? null : { type: 'move-to-group', projId, targetGroupId: target.targetGroupId, targetIndex: target.mode === 'before' ? idx : idx + 1 };
  }
  if (state.sourceGroupId === null) {
    const orderedIds = computeListReorderedIds(snapshot.ungroupedProjectIds, projId, targetProjId, target.mode);
    return orderedIds ? { type: 'reorder-ungrouped', orderedIds } : null;
  }
  const without = snapshot.ungroupedProjectIds.filter((id) => id !== projId);
  const idx = without.indexOf(targetProjId);
  if (idx < 0) return null;
  const insertAt = target.mode === 'before' ? idx : idx + 1;
  return { type: 'move-to-ungrouped', projId, orderedUngroupedIds: [...without.slice(0, insertAt), projId, ...without.slice(insertAt)] };
}

function extractDragHandle(scrollEl: HTMLElement, target: EventTarget | null): { kind: BoardDragKind; dragId: string | number; sourceGroupId: string | null } | null {
  if (!target || typeof Element === 'undefined' || !(target instanceof Element) || target.closest(EXCLUDED_CONTROL_SELECTOR)) return null;
  const handle = target.closest<HTMLElement>('[data-board-drag-kind]');
  if (!handle || !scrollEl.contains(handle)) return null;
  const kind = handle.dataset.boardDragKind === 'group' ? 'group' : handle.dataset.boardDragKind === 'project' ? 'project' : null;
  const rawId = (handle.dataset.boardDragId ?? '').trim();
  const dragId = kind === 'project' ? Number(rawId) : rawId;
  if (!kind || !rawId || (kind === 'project' && (!Number.isSafeInteger(dragId) || Number(dragId) <= 0))) return null;
  return { kind, dragId, sourceGroupId: handle.dataset.boardGroupId?.trim() || null };
}

function hitTestBoardDropTarget(scrollEl: HTMLElement, clientY: number, state: BoardDragState, snapshot: BoardDragSnapshot): BoardDropTarget | null {
  if (!state.active || !state.kind || state.dragId === null) return null;
  if (state.kind === 'group') {
    const dragId = String(state.dragId);
    let best: { id: string; rect: DOMRect; dist: number } | null = null;
    for (const el of scrollEl.querySelectorAll<HTMLElement>('[data-board-drag-kind="group"]')) {
      const id = (el.dataset.boardDragId ?? '').trim();
      const rect = el.getBoundingClientRect();
      if (!id || id === dragId || rect.height <= 0) continue;
      const dist = clientY < rect.top ? rect.top - clientY : clientY > rect.bottom ? clientY - rect.bottom : 0;
      if (!best || dist < best.dist) best = { id, rect, dist };
    }
    if (!best) return null;
    const rawPosition = clientY < best.rect.top + best.rect.height / 2 ? 'before' : 'after';
    const res = resolveEffectiveDrop({ ids: snapshot.groupIds, draggedId: dragId, targetId: best.id, rawPosition });
    return res ? { kind: 'group', targetId: res.targetId, mode: res.position, targetGroupId: null } : null;
  }
  const dragProjId = Number(state.dragId);
  for (const el of scrollEl.querySelectorAll<HTMLElement>('[data-board-drag-kind="project"]')) {
    const targetId = Number(el.dataset.boardDragId ?? '');
    const rect = el.getBoundingClientRect();
    if (!Number.isSafeInteger(targetId) || targetId <= 0 || targetId === dragProjId || rect.height <= 0 || clientY < rect.top || clientY > rect.bottom) continue;
    const rawPosition = clientY < rect.top + rect.height / 2 ? 'before' : 'after';
    const targetGroupId = el.dataset.boardGroupId?.trim() || null;
    if (targetGroupId !== state.sourceGroupId) return { kind: 'project', targetId, mode: rawPosition, targetGroupId };
    const list = targetGroupId !== null ? (snapshot.groupProjectIds[targetGroupId] ?? []) : snapshot.ungroupedProjectIds;
    const res = resolveEffectiveDrop({ ids: list, draggedId: dragProjId, targetId, rawPosition });
    return res ? { kind: 'project', targetId: res.targetId, mode: res.position, targetGroupId } : null;
  }
  for (const el of scrollEl.querySelectorAll<HTMLElement>('[data-board-drag-kind="group"]')) {
    const gid = (el.dataset.boardDragId ?? '').trim();
    const rect = el.getBoundingClientRect();
    if (gid && gid !== state.sourceGroupId && rect.height > 0 && clientY >= rect.top && clientY <= rect.bottom) return { kind: 'group', targetId: gid, mode: 'into', targetGroupId: gid };
  }
  const rect = state.sourceGroupId !== null ? scrollEl.querySelector<HTMLElement>('[data-board-drop-zone="ungrouped"]')?.getBoundingClientRect() : undefined;
  return rect && rect.height > 0 && clientY >= rect.top && clientY <= rect.bottom ? { kind: 'ungrouped-zone', targetId: 'ungrouped', mode: 'into', targetGroupId: null } : null;
}

function computeEdgeScrollStep(scrollEl: HTMLElement, clientY: number): number {
  const rect = scrollEl.getBoundingClientRect();
  if (rect.height <= 0) return 0;
  if (clientY < rect.top + CFG.edgeZone) return -Math.ceil(((rect.top + CFG.edgeZone - clientY) / CFG.edgeZone) * CFG.edgeMax);
  if (clientY > rect.bottom - CFG.edgeZone) return Math.ceil(((clientY - (rect.bottom - CFG.edgeZone)) / CFG.edgeZone) * CFG.edgeMax);
  return 0;
}

const fireDefaultBoardHaptic = (): void => { try { void hostBridge.triggerHaptic?.('light')?.catch?.(() => undefined); } catch (err) { void err; } };

export function attachBoardLongPressDnd(scrollEl: HTMLElement, opts: BoardLongPressDndOptions): () => void {
  const [delayMs, cancelPx] = [opts.delayMs ?? BOARD_LONGPRESS_DELAY_MS, opts.cancelPx ?? BOARD_LONGPRESS_CANCEL_PX];
  const fireHaptic = opts.triggerHaptic ?? fireDefaultBoardHaptic;
  let [disposed, activePointerId, startX, startY, lastY, lastTouchEndAt, suppressClickUntil] = [false, -1, 0, 0, 0, 0, 0];
  let source: 'touch' | 'pointer' | null = null;
  let armTimer: ReturnType<typeof setTimeout> | null = null;
  let autoScrollRaf: number | null = null;
  let state: BoardDragState = IDLE_BOARD_DRAG_STATE;

  const clearTimers = (stopScroll = true): void => {
    if (armTimer !== null) clearTimeout(armTimer);
    if (stopScroll && autoScrollRaf !== null && typeof cancelAnimationFrame === 'function') cancelAnimationFrame(autoScrollRaf);
    [armTimer, autoScrollRaf] = [null, stopScroll ? null : autoScrollRaf];
  };
  const emit = (next: BoardDragState): void => {
    state = next;
    opts.onStateChange(next);
  };
  const cancel = (): void => {
    clearTimers();
    const hadState = state.active || state.kind !== null;
    [source, activePointerId] = [null, -1];
    if (hadState) emit(IDLE_BOARD_DRAG_STATE);
  };
  const tickScroll = (): void => {
    autoScrollRaf = null;
    const step = disposed || !state.active ? 0 : computeEdgeScrollStep(scrollEl, lastY);
    if (step === 0) return;
    const prevTop = scrollEl.scrollTop;
    scrollEl.scrollTop = Math.max(0, prevTop + step);
    if (scrollEl.scrollTop !== prevTop && typeof requestAnimationFrame === 'function') autoScrollRaf = requestAnimationFrame(tickScroll);
  };
  const ensureScroll = (): void => {
    if (state.active && autoScrollRaf === null && typeof requestAnimationFrame === 'function' && computeEdgeScrollStep(scrollEl, lastY) !== 0) autoScrollRaf = requestAnimationFrame(tickScroll);
  };
  const arm = (target: EventTarget | null, x: number, y: number, kindSrc: 'touch' | 'pointer', pointerId: number): void => {
    const picked = disposed ? null : extractDragHandle(scrollEl, target);
    if (!picked) return;
    clearTimers(false);
    [source, activePointerId, startX, startY, lastY] = [kindSrc, pointerId, x, y, y];
    armTimer = setTimeout(() => {
      armTimer = null;
      if (disposed || source !== kindSrc) return;
      fireHaptic();
      const act: BoardDragState = { active: true, kind: picked.kind, dragId: picked.dragId, sourceGroupId: picked.sourceGroupId, deltaY: lastY - startY, dropTarget: null };
      act.dropTarget = hitTestBoardDropTarget(scrollEl, lastY, act, opts.getSnapshot());
      emit(act);
      ensureScroll();
    }, delayMs);
  };
  const move = (x: number, y: number): boolean => {
    lastY = y;
    if (!state.active) {
      if (Math.hypot(x - startX, y - startY) > cancelPx) cancel();
      return false;
    }
    emit({ ...state, deltaY: y - startY, dropTarget: hitTestBoardDropTarget(scrollEl, y, state, opts.getSnapshot()) });
    ensureScroll();
    return true;
  };
  const finish = (commit: boolean): void => {
    clearTimers();
    const prev = state;
    [source, activePointerId] = [null, -1];
    if (!prev.active) return;
    suppressClickUntil = Date.now() + CFG.clickSuppressMs;
    const action = commit ? resolveBoardDropAction(prev, prev.dropTarget, opts.getSnapshot()) : null;
    emit(IDLE_BOARD_DRAG_STATE);
    if (action) opts.onCommit(action);
  };
  const onTouchStart = (ev: TouchEvent): void => (ev.touches.length !== 1 ? cancel() : ev.touches[0] && arm(ev.target, ev.touches[0].clientX, ev.touches[0].clientY, 'touch', -1));
  const onTouchMove = (ev: TouchEvent): void => {
    if (source !== 'touch') return;
    if (ev.touches.length !== 1) return cancel();
    if (ev.touches[0] && move(ev.touches[0].clientX, ev.touches[0].clientY) && ev.cancelable) ev.preventDefault();
  };
  const endTouch = (commit: boolean): void => {
    if (source !== 'touch') return;
    lastTouchEndAt = Date.now();
    if (commit) finish(true);
    else cancel();
  };
  const onPointerDown = (ev: PointerEvent): void => {
    if (ev.pointerType === 'touch' || source === 'touch' || Date.now() - lastTouchEndAt < CFG.touchDedupMs || (ev.pointerType === 'mouse' && ev.button !== 0)) return;
    arm(ev.target, ev.clientX, ev.clientY, 'pointer', ev.pointerId);
  };
  const onPointerMove = (ev: PointerEvent): void => { if (source === 'pointer' && ev.pointerId === activePointerId) move(ev.clientX, ev.clientY); };
  const onPointerUp = (ev: PointerEvent): void => { if (source === 'pointer' && ev.pointerId === activePointerId) finish(true); };
  const onPointerCancel = (ev: PointerEvent): void => { if (source === 'pointer' && ev.pointerId === activePointerId) cancel(); };
  const onContextMenu = (ev: Event): void => { if (armTimer !== null || state.active) ev.preventDefault(); };
  const onClickCapture = (ev: Event): void => {
    if (Date.now() >= suppressClickUntil) return;
    ev.preventDefault();
    ev.stopPropagation();
  };
  const bindings: Array<[EventTarget, string, EventListener, AddEventListenerOptions?]> = [
    [scrollEl, 'touchstart', onTouchStart as EventListener, { passive: true }], [scrollEl, 'touchmove', onTouchMove as EventListener, { passive: false }],
    [scrollEl, 'touchend', (() => endTouch(true)) as EventListener, { passive: true }], [scrollEl, 'touchcancel', (() => endTouch(false)) as EventListener, { passive: true }],
    [scrollEl, 'pointerdown', onPointerDown as EventListener], [scrollEl, 'contextmenu', onContextMenu as EventListener],
    [scrollEl, 'click', onClickCapture as EventListener, { capture: true }], [window, 'pointermove', onPointerMove as EventListener],
    [window, 'pointerup', onPointerUp as EventListener], [window, 'pointercancel', onPointerCancel as EventListener], [window, 'blur', cancel as EventListener],
  ];
  for (const [el, evt, fn, opt] of bindings) el.addEventListener(evt, fn, opt);
  return () => {
    disposed = true;
    cancel();
    for (const [el, evt, fn, opt] of bindings) el.removeEventListener(evt, fn, opt);
  };
}

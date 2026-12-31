import {
  computeListReorderedIds,
  resolveContainerTailDrop,
  resolveEffectiveDrop,
  resolveElementDropRect,
  resolveRawPointerPosition,
  type ListDropPosition,
} from '../../../lib/list_dnd_helpers';
import { canManageSubordinate } from '../../../bindings/org_role_policy';
import { workspaceStore, type BotItem } from '../../../bindings/workspace.svelte';

export {
  buildProjectNode, buildProjectTreeNode, formatConvTitle, matchesSidebarBot,
  resolveSidebarRowStatus, sortActiveSidebarProjects,
  type LeadNode, type ProjectTreeNode,
} from './sidebar_tree_model';

export type SidebarDragLevel = 'project' | 'lead' | 'sub';
export type SidebarDropPosition = ListDropPosition;
export type SidebarDropTargetPosition = SidebarDropPosition | 'into';

export interface SidebarDragItem { level: SidebarDragLevel; id: number; parentKey: string }
export interface SidebarDropIndicator { level: SidebarDragLevel; parentKey: string; targetId: number; position: SidebarDropTargetPosition }

export interface SidebarDragRowBindings {
  draggable: boolean;
  'data-drag-level': SidebarDragLevel;
  'data-drag-parent': string;
  'data-drag-id': number;
  ondragstart: (ev: DragEvent) => void;
  ondragover: (ev: DragEvent) => void;
  ondrop: (ev: DragEvent) => void;
  ondragend: (ev: DragEvent) => void;
}

export interface SidebarDropContainerBindings {
  ondragover: (ev: DragEvent) => void;
  ondrop: (ev: DragEvent) => void;
}

interface SidebarDragStateAccess {
  enabled: boolean;
  getDragging: () => SidebarDragItem | null;
  setDragging: (v: SidebarDragItem | null) => void;
  getIndicator: () => SidebarDropIndicator | null;
  setIndicator: (v: SidebarDropIndicator | null) => void;
  onCommitOrder: (level: SidebarDragLevel, nextIds: number[]) => void;
  onReparentSub?: (subBotId: number, projId: number, targetLeadId: number | null) => void;
}

const LEVEL_RANK: Record<SidebarDragLevel, number> = { project: 0, lead: 1, sub: 2 };

export function makeSidebarParentKey(level: SidebarDragLevel, projId: number, leadId?: number): string {
  if (level === 'project') return 'root';
  return level === 'lead' ? `proj:${projId}` : `lead:${projId}:${leadId ?? 0}`;
}

export function parseLeadParentKey(parentKey: string): number | null {
  const m = /^proj:(\d+)$/.exec(parentKey);
  return m ? Number(m[1]) : null;
}

export function parseSubParentKey(parentKey: string): { projId: number; leadId: number } | null {
  const m = /^lead:(\d+):(\d+)$/.exec(parentKey);
  return m ? { projId: Number(m[1]), leadId: Number(m[2]) } : null;
}

export function canReparentSubToLead(drag: SidebarDragItem | null, projId: number, leadId: number): boolean {
  if (!drag || drag.level !== 'sub' || projId <= 0 || leadId <= 0 || drag.id === leadId) return false;
  const parsed = parseSubParentKey(drag.parentKey);
  return Boolean(parsed && parsed.projId === projId && parsed.leadId !== leadId);
}

export function canDetachSubToProject(drag: SidebarDragItem | null, projId: number): boolean {
  if (!drag || drag.level !== 'sub' || projId <= 0) return false;
  const parsed = parseSubParentKey(drag.parentKey);
  return Boolean(parsed && parsed.projId === projId && parsed.leadId > 0);
}

export function commitSidebarSubReparent(
  subBotId: number,
  projId: number,
  targetLeadId: number | null,
  onExpandLead?: (leadId: number) => void,
): void {
  const sub = workspaceStore.getBot(subBotId);
  if (!sub || sub.ephemeral || sub.projId !== projId) return;
  if (targetLeadId !== null) {
    const proj = workspaceStore.getProject(projId);
    const lead = workspaceStore.getBot(targetLeadId);
    const leadUid = lead?.botUid?.trim() ?? '';
    if (!lead || !leadUid || lead.projId !== projId || !canManageSubordinate(proj, lead, sub)) return;
    onExpandLead?.(lead.id);
    void workspaceStore.updateBot(sub.id, { parentBotUid: leadUid }).catch(() => {});
  } else {
    const patch: Partial<BotItem> =
      sub.groupId !== null ? { parentBotUid: '', groupId: null } : { parentBotUid: '' };
    void workspaceStore.updateBot(sub.id, patch).catch(() => {});
  }
}

export function canDropSidebarItem(drag: SidebarDragItem | null, target: SidebarDragItem): boolean {
  return drag !== null && drag.level === target.level && drag.parentKey === target.parentKey && drag.id !== target.id;
}

export function computeReorderedIds(ids: readonly number[], draggedId: number, targetId: number, position: SidebarDropPosition): number[] | null {
  return computeListReorderedIds(ids, draggedId, targetId, position);
}

export function isInteractiveSubControl(target: EventTarget | null): boolean {
  return typeof Element !== 'undefined' && target instanceof Element && Boolean(target.closest('.bf-tree-act, .bf-edit-bot, .bf-tree-lead-chev'));
}

export function resolveSidebarDropPosition(ev: DragEvent, currentTarget: EventTarget | null): SidebarDropPosition {
  return resolveRawPointerPosition(ev, resolveElementDropRect(currentTarget), 'vertical');
}

export function isSameDragItem(cur: SidebarDragItem | null, level: SidebarDragLevel, id: number, parentKey: string): boolean {
  return Boolean(cur && cur.level === level && cur.id === id && cur.parentKey === parentKey);
}

export function dropPosForItem(indicator: SidebarDropIndicator | null, level: SidebarDragLevel, id: number, parentKey: string): SidebarDropTargetPosition | null {
  if (!indicator || indicator.level !== level || indicator.parentKey !== parentKey || indicator.targetId !== id) return null;
  return indicator.position;
}

function shouldBubbleToAncestorBlock(dragLevel: SidebarDragLevel, rowLevel: SidebarDragLevel): boolean {
  return LEVEL_RANK[dragLevel] < LEVEL_RANK[rowLevel];
}

function applyIndicatorIfChanged(
  getIndicator: () => SidebarDropIndicator | null,
  setIndicator: (v: SidebarDropIndicator | null) => void,
  next: SidebarDropIndicator,
): void {
  const cur = getIndicator();
  if (cur?.level === next.level && cur.parentKey === next.parentKey && cur.targetId === next.targetId && cur.position === next.position) {
    return;
  }
  setIndicator(next);
}

function applyDropOver(
  ev: DragEvent,
  access: SidebarDragStateAccess,
  level: SidebarDragLevel,
  parentKey: string,
  resolved: { targetId: number; position: SidebarDropTargetPosition } | null,
): void {
  if (!resolved) {
    if (ev.dataTransfer) ev.dataTransfer.dropEffect = 'none';
    access.setIndicator(null);
    return;
  }
  ev.preventDefault();
  if (ev.dataTransfer) ev.dataTransfer.dropEffect = 'move';
  applyIndicatorIfChanged(access.getIndicator, access.setIndicator, {
    level, parentKey, targetId: resolved.targetId, position: resolved.position,
  });
}

function clearDragState(access: SidebarDragStateAccess): void {
  access.setDragging(null);
  access.setIndicator(null);
}

function resolveSubReparentIntent(
  drag: SidebarDragItem,
  item: SidebarDragItem,
): { level: 'lead' | 'project'; parentKey: string; projId: number; targetLeadId: number | null; allowed: boolean } | null {
  if (drag.level !== 'sub') return null;
  if (item.level === 'lead') {
    const projId = parseLeadParentKey(item.parentKey) ?? 0;
    return { level: 'lead', parentKey: item.parentKey, projId, targetLeadId: item.id, allowed: canReparentSubToLead(drag, projId, item.id) };
  }
  if (item.level === 'project') {
    return { level: 'project', parentKey: 'root', projId: item.id, targetLeadId: null, allowed: canDetachSubToProject(drag, item.id) };
  }
  return null;
}

function commitReorderDrop(
  ev: DragEvent,
  access: SidebarDragStateAccess,
  drag: SidebarDragItem,
  target: SidebarDragItem,
  siblingIds: readonly number[],
  fallbackPosition: SidebarDropPosition,
): void {
  const ind = access.getIndicator();
  const rawPosition =
    ind?.level === target.level && ind.parentKey === target.parentKey && ind.targetId === target.id && ind.position !== 'into'
      ? ind.position
      : fallbackPosition;
  clearDragState(access);
  if (!canDropSidebarItem(drag, target)) return;
  const resolved = resolveEffectiveDrop({ ids: siblingIds, draggedId: drag.id, targetId: target.id, rawPosition });
  if (!resolved) return;
  ev.preventDefault();
  access.onCommitOrder(target.level, resolved.nextIds);
}

export function buildSidebarDragRowBindings(
  opts: SidebarDragStateAccess & { item: SidebarDragItem; siblingIds: readonly number[] },
): SidebarDragRowBindings {
  const { enabled, item, siblingIds } = opts;
  return {
    draggable: enabled,
    'data-drag-level': item.level,
    'data-drag-parent': item.parentKey,
    'data-drag-id': item.id,
    ondragstart: (ev: DragEvent) => {
      ev.stopPropagation();
      if (!enabled || isInteractiveSubControl(ev.target)) { ev.preventDefault(); return; }
      opts.setDragging(item);
      opts.setIndicator(null);
      if (ev.dataTransfer) {
        ev.dataTransfer.effectAllowed = 'move';
        ev.dataTransfer.setData('text/plain', `${item.level}:${item.parentKey}:${item.id}`);
      }
    },
    ondragover: (ev: DragEvent) => {
      const drag = opts.getDragging();
      if (!enabled || !drag || shouldBubbleToAncestorBlock(drag.level, item.level)) return;
      ev.stopPropagation();
      const reparent = resolveSubReparentIntent(drag, item);
      if (reparent) {
        applyDropOver(ev, opts, reparent.level, reparent.parentKey, reparent.allowed ? { targetId: item.id, position: 'into' } : null);
        return;
      }
      const resolved = canDropSidebarItem(drag, item)
        ? resolveEffectiveDrop({ ids: siblingIds, draggedId: drag.id, targetId: item.id, rawPosition: resolveSidebarDropPosition(ev, ev.currentTarget) })
        : null;
      applyDropOver(ev, opts, item.level, item.parentKey, resolved);
    },
    ondrop: (ev: DragEvent) => {
      const drag = opts.getDragging();
      if (!enabled || !drag || shouldBubbleToAncestorBlock(drag.level, item.level)) return;
      ev.stopPropagation();
      const reparent = resolveSubReparentIntent(drag, item);
      if (reparent) {
        clearDragState(opts);
        if (!reparent.allowed) return;
        ev.preventDefault();
        opts.onReparentSub?.(drag.id, reparent.projId, reparent.targetLeadId);
        return;
      }
      commitReorderDrop(ev, opts, drag, item, siblingIds, resolveSidebarDropPosition(ev, ev.currentTarget));
    },
    ondragend: (ev: DragEvent) => { ev.stopPropagation(); clearDragState(opts); },
  };
}

export function buildSidebarBlockDropBindings(
  opts: SidebarDragStateAccess & {
    level: 'project' | 'lead';
    id: number;
    parentKey: string;
    siblingIds: readonly number[];
    headerSelector: string;
  },
): SidebarDropContainerBindings {
  const { enabled, level, id, parentKey, siblingIds, headerSelector } = opts;
  const blockItem: SidebarDragItem = { level, id, parentKey };
  const resolveBlockRawPos = (ev: DragEvent): SidebarDropPosition => {
    const inHeader = typeof Element !== 'undefined' && ev.target instanceof Element ? ev.target.closest(headerSelector) : null;
    if (inHeader) return resolveSidebarDropPosition(ev, inHeader);
    return ev.target === ev.currentTarget ? resolveSidebarDropPosition(ev, ev.currentTarget) : 'after';
  };
  return {
    ondragover: (ev: DragEvent) => {
      const drag = opts.getDragging();
      if (!enabled || !drag || drag.level !== level) return;
      ev.stopPropagation();
      const resolved = canDropSidebarItem(drag, blockItem)
        ? resolveEffectiveDrop({ ids: siblingIds, draggedId: drag.id, targetId: id, rawPosition: resolveBlockRawPos(ev) })
        : null;
      applyDropOver(ev, opts, level, parentKey, resolved);
    },
    ondrop: (ev: DragEvent) => {
      const drag = opts.getDragging();
      if (!enabled || !drag || drag.level !== level) return;
      ev.stopPropagation();
      commitReorderDrop(ev, opts, drag, blockItem, siblingIds, resolveBlockRawPos(ev));
    },
  };
}

export function buildSidebarLockedRowDropBindings(
  opts: Pick<SidebarDragStateAccess, 'getDragging' | 'setIndicator'>,
): SidebarDropContainerBindings {
  return {
    ondragover: (ev: DragEvent) => {
      const drag = opts.getDragging();
      if (!drag || drag.level === 'project') return;
      ev.stopPropagation();
      if (ev.dataTransfer) ev.dataTransfer.dropEffect = 'none';
      opts.setIndicator(null);
    },
    ondrop: (ev: DragEvent) => {
      const drag = opts.getDragging();
      if (!drag || drag.level === 'project') return;
      ev.stopPropagation();
      opts.setIndicator(null);
    },
  };
}

export function buildSidebarTailDropBindings(
  opts: SidebarDragStateAccess & {
    level: SidebarDragLevel;
    parentKey: string;
    siblingIds: readonly number[];
    ignoreSelector?: string;
  },
): SidebarDropContainerBindings {
  const { enabled, level, parentKey, siblingIds, ignoreSelector } = opts;
  const isIgnored = (target: EventTarget | null): boolean =>
    Boolean(ignoreSelector && typeof Element !== 'undefined' && target instanceof Element && target.closest(ignoreSelector));
  const resolveTailDetachProjId = (drag: SidebarDragItem, target: EventTarget | null): number | null => {
    const dst = level === 'sub' ? parseSubParentKey(parentKey) : null;
    return dst && dst.leadId === 0 && !isIgnored(target) && canDetachSubToProject(drag, dst.projId) ? dst.projId : null;
  };
  return {
    ondragover: (ev: DragEvent) => {
      const drag = opts.getDragging();
      if (!enabled || !drag || drag.level !== level) return;
      if (drag.parentKey !== parentKey) {
        if (resolveTailDetachProjId(drag, ev.target) !== null) {
          ev.stopPropagation();
          applyDropOver(ev, opts, 'sub', parentKey, { targetId: 0, position: 'into' });
        }
        return;
      }
      const resolved = isIgnored(ev.target) ? null : resolveContainerTailDrop(siblingIds, drag.id);
      if (resolved) ev.stopPropagation();
      applyDropOver(ev, opts, level, parentKey, resolved);
    },
    ondrop: (ev: DragEvent) => {
      const drag = opts.getDragging();
      if (!enabled || !drag || drag.level !== level) return;
      if (drag.parentKey !== parentKey) {
        const detachProjId = resolveTailDetachProjId(drag, ev.target);
        if (detachProjId !== null) {
          ev.stopPropagation();
          clearDragState(opts);
          ev.preventDefault();
          opts.onReparentSub?.(drag.id, detachProjId, null);
        }
        return;
      }
      if (isIgnored(ev.target)) { clearDragState(opts); return; }
      ev.stopPropagation();
      const resolved = resolveContainerTailDrop(siblingIds, drag.id);
      clearDragState(opts);
      if (!resolved) return;
      ev.preventDefault();
      opts.onCommitOrder(level, resolved.nextIds);
    },
  };
}

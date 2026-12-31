import { botStatusLabel, resolveBotStatusDisplay } from '../../../lib/bot_status';
import {
  computeListReorderedIds,
  resolveContainerTailDrop,
  resolveEffectiveDrop,
  resolveElementDropRect,
  resolveRawPointerPosition,
  type ListDropPosition,
  type ListDropResolution,
} from '../../../lib/list_dnd_helpers';
import type { BotItem, ProjectItem } from '../../../bindings/workspace.svelte';
import type { BotAvatarStatus } from '../../../components/common';
import type { IconName } from '../../../components/common';

export type PrimaryPageSection = 'files' | 'tasks' | 'tools' | 'usage';
export type PrimarySection = 'home' | 'chat' | PrimaryPageSection | 'plugin';
export type RailZone = 'primary' | 'plugin';

export interface RailNavItem {
  id: string;
  label: string;
  icon: IconName;
  section?: PrimaryPageSection;
  kind?: 'chat';
}

export interface RailDropIndicator {
  zone: RailZone;
  targetId: string;
  position: ListDropPosition;
}

export interface RailLeadSlide {
  projId: number;
  projName: string;
  bot: BotItem;
  status: BotAvatarStatus;
  statusLabel: string;
  statusTitle: string;
}

export const PRIMARY_RAIL_NAV: readonly RailNavItem[] = [
  { id: 'chat', kind: 'chat', label: 'Bot 视图', icon: 'bot' },
  { id: 'files', section: 'files', label: '资料文件', icon: 'folder' },
  { id: 'tasks', section: 'tasks', label: '定时任务', icon: 'clock' },
  { id: 'tools', section: 'tools', label: '工具与插件', icon: 'blocks' },
  { id: 'usage', section: 'usage', label: '用量统计', icon: 'bar-chart' },
];

export function sortRailNav(order: readonly string[]): RailNavItem[] {
  if (!order.length) return [...PRIMARY_RAIL_NAV];
  const map = new Map(PRIMARY_RAIL_NAV.map((it) => [it.id, it]));
  const out: RailNavItem[] = [];
  for (const id of order) {
    const hit = map.get(id);
    if (hit) {
      out.push(hit);
      map.delete(id);
    }
  }
  for (const rest of map.values()) out.push(rest);
  return out;
}

export function sortRailPlugins<T extends { id: string }>(
  plugins: readonly T[],
  order: readonly string[],
): T[] {
  if (!order.length) return [...plugins];
  const map = new Map(plugins.map((p) => [p.id, p]));
  const out: T[] = [];
  for (const id of order) {
    const hit = map.get(id);
    if (hit) {
      out.push(hit);
      map.delete(id);
    }
  }
  for (const rest of map.values()) out.push(rest);
  return out;
}

export function buildRailLeadSlides(
  projects: readonly ProjectItem[],
  botsByProject: (projId: number) => readonly BotItem[],
): RailLeadSlide[] {
  const slides: RailLeadSlide[] = [];
  for (const proj of projects) {
    if (proj.archived) continue;
    const bots = botsByProject(proj.id);
    const lead =
      (proj.managerBotId ? bots.find((b) => b.id === proj.managerBotId) : null) ??
      bots.find((b) => b.isManager) ??
      bots[0] ??
      null;
    if (!lead) continue;
    const info = resolveBotStatusDisplay(lead);
    slides.push({
      projId: proj.id,
      projName: proj.name,
      bot: lead,
      status: info.status,
      statusLabel: botStatusLabel(info.status),
      statusTitle: info.title,
    });
  }
  return slides;
}

export function canDropInRailZone(
  dragZone: RailZone | null,
  targetZone: RailZone,
  dragId: string | null,
  targetId: string,
): boolean {
  return dragZone !== null && dragZone === targetZone && dragId !== null && dragId !== targetId;
}

export function resolveRailItemDrop(opts: {
  zone: RailZone;
  ids: readonly string[];
  dragZone: RailZone | null;
  dragId: string | null;
  targetId: string;
  rawPosition: ListDropPosition;
}): ListDropResolution<string> | null {
  const { zone, ids, dragZone, dragId, targetId, rawPosition } = opts;
  if (!canDropInRailZone(dragZone, zone, dragId, targetId) || !dragId) return null;
  return resolveEffectiveDrop({ ids, draggedId: dragId, targetId, rawPosition });
}

export function resolveRailTailDrop(opts: {
  zone: RailZone;
  ids: readonly string[];
  dragZone: RailZone | null;
  dragId: string | null;
}): ListDropResolution<string> | null {
  const { zone, ids, dragZone, dragId } = opts;
  if (dragZone === null || dragZone !== zone || !dragId) return null;
  return resolveContainerTailDrop(ids, dragId);
}

export interface RailDragController {
  itemBindings: (zone: RailZone, id: string) => {
    draggable: true;
    ondragstart: (ev: DragEvent) => void;
    ondragover: (ev: DragEvent) => void;
    ondrop: (ev: DragEvent) => void;
    ondragend: () => void;
  };
  zoneBindings: (zone: RailZone) => {
    ondragover: (ev: DragEvent) => void;
    ondrop: (ev: DragEvent) => void;
  };
  clear: () => void;
}

export function createRailDragController(opts: {
  getZoneIds: (zone: RailZone) => string[];
  getDragZone: () => RailZone | null;
  setDragZone: (z: RailZone | null) => void;
  getDragId: () => string | null;
  setDragId: (id: string | null) => void;
  getIndicator: () => RailDropIndicator | null;
  setIndicator: (ind: RailDropIndicator | null) => void;
  onCommitOrder: (zone: RailZone, nextIds: string[]) => void;
}): RailDragController {
  const clear = (): void => {
    opts.setDragZone(null);
    opts.setDragId(null);
    opts.setIndicator(null);
  };
  return {
    clear,
    itemBindings: (zone, id) => ({
      draggable: true,
      ondragstart: (ev: DragEvent) => {
        ev.stopPropagation();
        opts.setDragZone(zone);
        opts.setDragId(id);
        opts.setIndicator(null);
        if (ev.dataTransfer) {
          ev.dataTransfer.effectAllowed = 'move';
          ev.dataTransfer.setData('text/plain', `${zone}:${id}`);
        }
      },
      ondragover: (ev: DragEvent) => {
        ev.stopPropagation();
        const rawPosition = resolveRawPointerPosition(ev, resolveElementDropRect(ev.currentTarget), 'vertical');
        const resolved = resolveRailItemDrop({
          zone,
          ids: opts.getZoneIds(zone),
          dragZone: opts.getDragZone(),
          dragId: opts.getDragId(),
          targetId: id,
          rawPosition,
        });
        if (!resolved) {
          if (ev.dataTransfer) ev.dataTransfer.dropEffect = 'none';
          opts.setIndicator(null);
          return;
        }
        ev.preventDefault();
        if (ev.dataTransfer) ev.dataTransfer.dropEffect = 'move';
        opts.setIndicator({ zone, targetId: resolved.targetId, position: resolved.position });
      },
      ondrop: (ev: DragEvent) => {
        ev.stopPropagation();
        const ind = opts.getIndicator();
        const rawPosition =
          ind?.zone === zone && ind.targetId === id
            ? ind.position
            : resolveRawPointerPosition(ev, resolveElementDropRect(ev.currentTarget), 'vertical');
        const resolved = resolveRailItemDrop({
          zone,
          ids: opts.getZoneIds(zone),
          dragZone: opts.getDragZone(),
          dragId: opts.getDragId(),
          targetId: id,
          rawPosition,
        });
        clear();
        if (!resolved) return;
        ev.preventDefault();
        opts.onCommitOrder(zone, resolved.nextIds);
      },
      ondragend: clear,
    }),
    zoneBindings: (zone) => ({
      ondragover: (ev: DragEvent) => {
        const dragZone = opts.getDragZone();
        const resolved = resolveRailTailDrop({
          zone,
          ids: opts.getZoneIds(zone),
          dragZone,
          dragId: opts.getDragId(),
        });
        if (!resolved) {
          if (dragZone !== null && ev.dataTransfer) ev.dataTransfer.dropEffect = 'none';
          opts.setIndicator(null);
          return;
        }
        ev.preventDefault();
        if (ev.dataTransfer) ev.dataTransfer.dropEffect = 'move';
        opts.setIndicator({ zone, targetId: resolved.targetId, position: resolved.position });
      },
      ondrop: (ev: DragEvent) => {
        const resolved = resolveRailTailDrop({
          zone,
          ids: opts.getZoneIds(zone),
          dragZone: opts.getDragZone(),
          dragId: opts.getDragId(),
        });
        clear();
        if (!resolved) return;
        ev.preventDefault();
        opts.onCommitOrder(zone, resolved.nextIds);
      },
    }),
  };
}

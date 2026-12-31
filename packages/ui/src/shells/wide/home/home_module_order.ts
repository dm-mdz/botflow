import {
  computeListReorderedIds,
  type ListDropPosition,
} from '../../../lib/list_dnd_helpers';
import { prefsStore } from '../../../bindings/prefs.svelte';

export type HomeModuleId = 'stages' | 'active-bots' | 'bot-strip' | 'task-board';

export const DEFAULT_HOME_MODULE_ORDER: readonly HomeModuleId[] = [
  'stages',
  'active-bots',
  'bot-strip',
  'task-board',
];

export const HOME_MODULE_DND_MIME = 'application/x-botflow-home-module';

export const HOME_MODULE_LABELS: Record<HomeModuleId, string> = {
  stages: '阶段与任务统计',
  'active-bots': '正在进行中的 Bot',
  'bot-strip': '团队成员',
  'task-board': '任务进行看板',
};

export interface HomeModuleDragPayload {
  projId: number;
  moduleId: HomeModuleId;
}

const VALID_MODULE_SET = new Set<string>(DEFAULT_HOME_MODULE_ORDER);
let activeModuleDrag: HomeModuleDragPayload | null = null;

export function isHomeModuleId(value: unknown): value is HomeModuleId {
  return typeof value === 'string' && VALID_MODULE_SET.has(value);
}

export function normalizeHomeModuleOrder(raw: unknown): HomeModuleId[] {
  const seen = new Set<HomeModuleId>();
  const out: HomeModuleId[] = [];
  if (Array.isArray(raw)) {
    for (const item of raw) {
      if (isHomeModuleId(item) && !seen.has(item)) {
        seen.add(item);
        out.push(item);
      }
    }
  }
  for (const id of DEFAULT_HOME_MODULE_ORDER) {
    if (!seen.has(id)) {
      seen.add(id);
      out.push(id);
    }
  }
  return out;
}

export function loadHomeModuleOrder(_projId: number): HomeModuleId[] {
  return normalizeHomeModuleOrder(prefsStore.homeCardOrder);
}

export function saveHomeModuleOrder(
  _projId: number,
  order: readonly HomeModuleId[],
): HomeModuleId[] {
  const normalized = normalizeHomeModuleOrder(order);
  const modeTags = prefsStore.homeCardOrder.filter((k) => k.startsWith('mode:'));
  prefsStore.setHomeCardOrder([...normalized, ...modeTags]);
  return normalized;
}

export function reorderHomeModules(
  order: readonly HomeModuleId[],
  fromId: HomeModuleId,
  toId: HomeModuleId,
  position?: ListDropPosition,
): HomeModuleId[] {
  const next = normalizeHomeModuleOrder(order);
  if (position) {
    return computeListReorderedIds(next, fromId, toId, position) ?? next;
  }
  const fromIdx = next.indexOf(fromId);
  const toIdx = next.indexOf(toId);
  if (fromIdx === -1 || toIdx === -1 || fromIdx === toIdx) return next;
  const [moved] = next.splice(fromIdx, 1);
  if (moved !== undefined) next.splice(toIdx, 0, moved);
  return next;
}

export function shiftHomeModule(
  order: readonly HomeModuleId[],
  id: HomeModuleId,
  delta: -1 | 1,
  visibleIds?: readonly HomeModuleId[],
): HomeModuleId[] {
  const next = normalizeHomeModuleOrder(order);
  const scope =
    visibleIds && visibleIds.length > 0 ? next.filter((m) => visibleIds.includes(m)) : next;
  const visIdx = scope.indexOf(id);
  const targetVisIdx = visIdx + delta;
  if (visIdx === -1 || targetVisIdx < 0 || targetVisIdx >= scope.length) return next;
  const targetId = scope[targetVisIdx];
  if (!targetId) return next;
  return reorderHomeModules(next, id, targetId);
}

export function startHomeModuleDrag(
  payload: HomeModuleDragPayload,
  dataTransfer?: DataTransfer | null,
): void {
  activeModuleDrag = { projId: payload.projId, moduleId: payload.moduleId };
  if (dataTransfer) {
    try {
      dataTransfer.effectAllowed = 'move';
      dataTransfer.setData(HOME_MODULE_DND_MIME, JSON.stringify(activeModuleDrag));
      dataTransfer.setData(
        'text/plain',
        `botflow-home-module:${activeModuleDrag.projId}:${activeModuleDrag.moduleId}`,
      );
    } catch (err) {
      // Ignore synthetic DataTransfer restrictions.
      void err;
    }
  }
}

export function clearHomeModuleDrag(): void {
  activeModuleDrag = null;
}

export function readHomeModuleDrag(
  dataTransfer?: DataTransfer | null,
): HomeModuleDragPayload | null {
  if (activeModuleDrag) return activeModuleDrag;
  if (!dataTransfer) return null;
  try {
    const raw = dataTransfer.getData(HOME_MODULE_DND_MIME);
    if (!raw) return null;
    const parsed = JSON.parse(raw) as Partial<HomeModuleDragPayload>;
    if (typeof parsed.projId === 'number' && isHomeModuleId(parsed.moduleId)) {
      return { projId: parsed.projId, moduleId: parsed.moduleId };
    }
  } catch (err) {
    // Ignore malformed drag data.
    void err;
  }
  return null;
}

export function canAcceptHomeModuleDrop(
  targetProjId: number,
  targetModuleId: HomeModuleId,
  drag: HomeModuleDragPayload | null,
): boolean {
  if (!drag) return false;
  if (drag.projId !== targetProjId) return false;
  return drag.moduleId !== targetModuleId;
}

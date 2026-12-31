/**
 * Progress calculation and drag-and-drop helpers for HomeBotStrip.svelte.
 * Keeps bot status presentation and section-local drag state reusable and compact.
 */
import { botStatusLabel, type resolveBotStatusDisplay } from '../../../lib/bot_status';
import { t } from '../../../lib/i18n/index.svelte';
import {
  resolveContainerTailDrop,
  resolveEffectiveDrop,
  resolveElementDropRect,
  resolveRawPointerPosition,
  type ListDropPosition,
} from '../../../lib/list_dnd_helpers';
import { chatStore } from '../../../bindings/chat.svelte';
import type { TurnStreamState } from '../../../bindings/stream.svelte';
import type { TaskItem } from '../../../bindings/tasks.svelte';
import {
  formatTurnPhaseSummary,
  stripMarkdownToPlainText,
} from './home_task_board_helpers';

export type BotStripSection = 'working' | 'idle';
export const HOME_BOT_DND_MIME = 'application/x-botflow-home-bot';

export interface BotProgressDisplay {
  hasDenominator: boolean;
  indeterminate: boolean;
  pct: number;
  label: string;
}

export interface BotStripDropIndicator {
  section: BotStripSection;
  targetId: number;
  position: ListDropPosition;
}

export function pickPrimaryBotTask(mine: readonly TaskItem[]): TaskItem | null {
  return (
    mine.find((tk) => tk.status === 'IN_PROGRESS') ??
    mine.find((tk) => tk.status === 'BLOCKED' || tk.status === 'REVIEW') ??
    mine[0] ??
    null
  );
}

export function resolveBotProgress(
  effStatus: ReturnType<typeof resolveBotStatusDisplay>['status'],
  mine: readonly TaskItem[],
  liveStream: TurnStreamState | null,
): BotProgressDisplay {
  if (liveStream && liveStream.plan.length > 0) {
    const done = liveStream.plan.filter((p) => p.status === 'done').length;
    const total = liveStream.plan.length;
    const pct = Math.min(100, Math.round((done / total) * 100));
    return { hasDenominator: true, indeterminate: false, pct, label: `${done}/${total} · ${pct}%` };
  }
  if (mine.length > 0) {
    const done = mine.filter((tk) => tk.status === 'DONE').length;
    const total = mine.length;
    const pct = Math.min(100, Math.round((done / total) * 100));
    return { hasDenominator: true, indeterminate: false, pct, label: `${done}/${total} · ${pct}%` };
  }
  const liveMsg = liveStream
    ? chatStore.getStreamingMessage(liveStream.convId, liveStream.activeMsgId, liveStream.turnId)
    : null;
  const liveTools = liveMsg?.toolSteps ?? [];
  if (liveStream && liveTools.length > 0) {
    const doneSteps = liveTools.filter((s) => s.status === 'done').length;
    return {
      hasDenominator: false,
      indeterminate: effStatus !== 'error',
      pct: effStatus === 'error' ? 100 : 0,
      label:
        doneSteps > 0
          ? t('已完成 {count} 步', { count: doneSteps })
          : t('执行中 · {count} 步', { count: liveTools.length }),
    };
  }
  if (effStatus === 'error') {
    return { hasDenominator: false, indeterminate: false, pct: 100, label: t('异常') };
  }
  const phaseText = liveStream ? formatTurnPhaseSummary(liveStream) : botStatusLabel(effStatus);
  const resolvedPhaseLabel = t(phaseText);
  const leftBadgeLabel = t(
    liveStream && (effStatus === 'busy' || effStatus === 'thinking')
      ? phaseText
      : botStatusLabel(effStatus),
  );
  return {
    hasDenominator: false,
    indeterminate: effStatus === 'busy' || effStatus === 'thinking',
    pct: 0,
    label: resolvedPhaseLabel === leftBadgeLabel ? '' : resolvedPhaseLabel,
  };
}

export function resolveBotWorkSummary(
  task: TaskItem | null,
  liveStream: TurnStreamState | null,
): string {
  const taskTitle = task ? stripMarkdownToPlainText(task.title) : '';
  if (taskTitle) return taskTitle;
  const liveMsg = liveStream
    ? chatStore.getStreamingMessage(liveStream.convId, liveStream.activeMsgId, liveStream.turnId)
    : null;
  const liveSnippet = liveMsg ? stripMarkdownToPlainText(liveMsg.content) : '';
  if (liveSnippet) {
    return liveSnippet.length > 48 ? `${liveSnippet.slice(0, 48)}…` : liveSnippet;
  }
  return t('正在推进工作区任务…');
}

export interface BotStripDndDeps {
  getProjId: () => number;
  getSectionIds: (sec: BotStripSection) => number[];
  getDraggingSection: () => BotStripSection | null;
  setDraggingSection: (v: BotStripSection | null) => void;
  getDraggingBotId: () => number | null;
  setDraggingBotId: (v: number | null) => void;
  getDropIndicator: () => BotStripDropIndicator | null;
  setDropIndicator: (v: BotStripDropIndicator | null) => void;
  onCommitSectionOrder: (sec: BotStripSection, nextIds: number[]) => void;
}

function hasForeignBotDrag(dt: DataTransfer | null | undefined, projId: number): boolean {
  if (!dt) return false;
  try {
    const raw = dt.getData(HOME_BOT_DND_MIME);
    if (!raw) return false;
    const parsed = JSON.parse(raw) as { projId?: unknown };
    return typeof parsed.projId === 'number' && parsed.projId !== projId;
  } catch {
    return false;
  }
}

function rejectDrop(ev: DragEvent, clearIndicator: () => void): void {
  if (ev.dataTransfer) ev.dataTransfer.dropEffect = 'none';
  clearIndicator();
}

export function createBotStripDnd(deps: BotStripDndDeps) {
  const clear = (): void => {
    deps.setDraggingSection(null);
    deps.setDraggingBotId(null);
    deps.setDropIndicator(null);
  };
  const guardDrag = (ev: DragEvent, sec: BotStripSection): number | null => {
    const dragId = deps.getDraggingBotId();
    if (dragId === null) {
      if (hasForeignBotDrag(ev.dataTransfer, deps.getProjId())) {
        ev.stopPropagation();
        if (ev.dataTransfer) ev.dataTransfer.dropEffect = 'none';
      }
      return null;
    }
    ev.stopPropagation();
    if (deps.getDraggingSection() !== sec) {
      rejectDrop(ev, () => deps.setDropIndicator(null));
      return null;
    }
    return dragId;
  };
  const onDragStart = (ev: DragEvent, sec: BotStripSection, botId: number): void => {
    ev.stopPropagation();
    deps.setDraggingSection(sec);
    deps.setDraggingBotId(botId);
    deps.setDropIndicator(null);
    if (ev.dataTransfer) {
      try {
        ev.dataTransfer.effectAllowed = 'move';
        ev.dataTransfer.setData(HOME_BOT_DND_MIME, JSON.stringify({ projId: deps.getProjId(), botId, section: sec }));
      } catch (err) { void err; }
    }
  };
  const onDragOver = (ev: DragEvent, sec: BotStripSection, targetId: number): void => {
    const dragId = guardDrag(ev, sec);
    if (dragId === null) return;
    const rawPosition = resolveRawPointerPosition(ev, resolveElementDropRect(ev.currentTarget), 'horizontal');
    const resolved = resolveEffectiveDrop({ ids: deps.getSectionIds(sec), draggedId: dragId, targetId, rawPosition });
    if (!resolved) return rejectDrop(ev, () => deps.setDropIndicator(null));
    ev.preventDefault();
    if (ev.dataTransfer) ev.dataTransfer.dropEffect = 'move';
    deps.setDropIndicator({ section: sec, targetId: resolved.targetId, position: resolved.position });
  };
  const onDrop = (ev: DragEvent, sec: BotStripSection, targetId: number): void => {
    const curDragId = deps.getDraggingBotId();
    if (curDragId === null) {
      if (hasForeignBotDrag(ev.dataTransfer, deps.getProjId())) ev.stopPropagation();
      return;
    }
    ev.stopPropagation();
    const curSec = deps.getDraggingSection();
    const ind = deps.getDropIndicator();
    const rawPosition = ind?.section === sec && ind.targetId === targetId
      ? ind.position
      : resolveRawPointerPosition(ev, resolveElementDropRect(ev.currentTarget), 'horizontal');
    clear();
    if (curSec !== sec) return;
    const resolved = resolveEffectiveDrop({ ids: deps.getSectionIds(sec), draggedId: curDragId, targetId, rawPosition });
    if (!resolved) return;
    ev.preventDefault();
    deps.onCommitSectionOrder(sec, resolved.nextIds);
  };
  const onTailDragOver = (ev: DragEvent, sec: BotStripSection): void => {
    const dragId = guardDrag(ev, sec);
    if (dragId === null) return;
    const resolved = resolveContainerTailDrop(deps.getSectionIds(sec), dragId);
    if (!resolved) return rejectDrop(ev, () => deps.setDropIndicator(null));
    ev.preventDefault();
    if (ev.dataTransfer) ev.dataTransfer.dropEffect = 'move';
    deps.setDropIndicator({ section: sec, targetId: resolved.targetId, position: resolved.position });
  };
  const onTailDrop = (ev: DragEvent, sec: BotStripSection): void => {
    const curDragId = deps.getDraggingBotId();
    if (curDragId === null) {
      if (hasForeignBotDrag(ev.dataTransfer, deps.getProjId())) ev.stopPropagation();
      return;
    }
    ev.stopPropagation();
    const curSec = deps.getDraggingSection();
    clear();
    if (curSec !== sec) return;
    const resolved = resolveContainerTailDrop(deps.getSectionIds(sec), curDragId);
    if (!resolved) return;
    ev.preventDefault();
    deps.onCommitSectionOrder(sec, resolved.nextIds);
  };
  const onDragEnd = (ev: DragEvent): void => { ev.stopPropagation(); clear(); };
  return { onDragStart, onDragOver, onDrop, onTailDragOver, onTailDrop, onDragEnd };
}

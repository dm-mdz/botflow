<script lang="ts">
  import './home-bot-strip.css';
  import { untrack } from 'svelte';
  import { botStatusLabel, resolveBotStatusDisplay } from '../../lib/bot-status';
  import { t } from '../../lib/i18n/index.svelte';
  import {
    resolveContainerTailDrop,
    resolveEffectiveDrop,
    resolveElementDropRect,
    resolveRawPointerPosition,
    type ListDropPosition,
  } from '../../lib/list-dnd-helpers';
  import { chatStore } from '../../stores/chat.svelte';
  import { streamStore, type TurnStreamState } from '../../stores/stream.svelte';
  import { tasksStore, type TaskItem } from '../../stores/tasks.svelte';
  import { workspaceStore, type BotItem } from '../../stores/workspace.svelte';
  import BotAvatar from '../common/BotAvatar.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import {
    formatTurnPhaseSummary,
    stripMarkdownToPlainText,
  } from './home-task-board-helpers';
  import { applyBotOrder, shiftId } from './project-stages';

  interface Props {
    projId: number;
    projName: string;
    bots: readonly BotItem[];
    section?: 'all' | 'active' | 'idle';
    onOpenBotConv: (projId: number, bot: BotItem) => void;
    onCreateBot?: () => void;
  }

  let { projId, projName, bots, section = 'all', onOpenBotConv, onCreateBot }: Props = $props();

  type BotStripSection = 'working' | 'idle';
  const HOME_BOT_DND_MIME = 'application/x-botflow-home-bot';

  let localOrder = $state<number[]>([]);
  let draggingSection = $state<BotStripSection | null>(null);
  let draggingBotId = $state<number | null>(null);
  let dropIndicator = $state<{
    section: BotStripSection;
    targetId: number;
    position: ListDropPosition;
  } | null>(null);

  const orderedBots = $derived(applyBotOrder(bots, localOrder));
  const workingBots = $derived(
    orderedBots.filter((b) => {
      const st = resolveBotStatusDisplay(b).status;
      return st === 'busy' || st === 'thinking' || st === 'error';
    }),
  );
  const idleBots = $derived(
    orderedBots.filter((b) => {
      const st = resolveBotStatusDisplay(b).status;
      return st !== 'busy' && st !== 'thinking' && st !== 'error';
    }),
  );

  interface BotProgressDisplay {
    hasDenominator: boolean;
    indeterminate: boolean;
    pct: number;
    label: string;
  }

  const EMPTY_TASKS: readonly TaskItem[] = [];
  const tasksByBotId = $derived.by(() => {
    const map = new Map<number, TaskItem[]>();
    for (const tk of tasksStore.tasks) {
      if (tk.projId !== projId || !tk.assigneeBotId) continue;
      const list = map.get(tk.assigneeBotId);
      if (list) list.push(tk);
      else map.set(tk.assigneeBotId, [tk]);
    }
    return map;
  });

  function botTasksFor(botId: number): readonly TaskItem[] {
    return tasksByBotId.get(botId) ?? EMPTY_TASKS;
  }

  function pickPrimaryTask(mine: readonly TaskItem[]): TaskItem | null {
    return (
      mine.find((tk) => tk.status === 'IN_PROGRESS') ??
      mine.find((tk) => tk.status === 'BLOCKED' || tk.status === 'REVIEW') ??
      mine[0] ??
      null
    );
  }

  function activeStreamFor(botId: number): TurnStreamState | null {
    if (!streamStore.activeBotPhase[botId]) return null;
    const cid = streamStore.getActiveConvIdForBot(botId);
    if (cid <= 0) return null;
    const hot = untrack(() => streamStore.getHot(cid));
    return hot?.active ? hot : null;
  }

  function resolveBotProgress(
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

  function resolveBotWorkSummary(task: TaskItem | null, liveStream: TurnStreamState | null): string {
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

  function commitOrder(nextIds: number[]): void {
    localOrder = nextIds;
    void workspaceStore.reorderBots(nextIds).catch(() => undefined);
  }

  function sectionBotIds(sec: BotStripSection): number[] {
    return sec === 'working'
      ? workingBots.map((b) => b.id)
      : idleBots.map((b) => b.id);
  }

  function commitSectionOrder(sec: BotStripSection, nextSectionIds: number[]): void {
    const wIds = workingBots.map((b) => b.id);
    const iIds = idleBots.map((b) => b.id);
    commitOrder(sec === 'working' ? [...nextSectionIds, ...iIds] : [...wIds, ...nextSectionIds]);
  }

  function clearBotDrag(): void {
    draggingSection = null;
    draggingBotId = null;
    dropIndicator = null;
  }

  function hasForeignHomeBotDrag(dt: DataTransfer | null | undefined): boolean {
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

  function handleBotDragStart(ev: DragEvent, sec: BotStripSection, botId: number): void {
    ev.stopPropagation();
    draggingSection = sec;
    draggingBotId = botId;
    dropIndicator = null;
    if (ev.dataTransfer) {
      try {
        ev.dataTransfer.effectAllowed = 'move';
        ev.dataTransfer.setData(HOME_BOT_DND_MIME, JSON.stringify({ projId, botId, section: sec }));
      } catch {
        // Ignore synthetic DataTransfer restrictions.
      }
    }
  }

  function handleBotDragOver(ev: DragEvent, sec: BotStripSection, targetId: number): void {
    if (draggingBotId === null) {
      if (hasForeignHomeBotDrag(ev.dataTransfer)) {
        ev.stopPropagation();
        if (ev.dataTransfer) ev.dataTransfer.dropEffect = 'none';
      }
      return;
    }
    ev.stopPropagation();
    if (draggingSection !== sec) {
      if (ev.dataTransfer) ev.dataTransfer.dropEffect = 'none';
      dropIndicator = null;
      return;
    }
    const rawPosition = resolveRawPointerPosition(ev, resolveElementDropRect(ev.currentTarget), 'horizontal');
    const resolved = resolveEffectiveDrop({
      ids: sectionBotIds(sec),
      draggedId: draggingBotId,
      targetId,
      rawPosition,
    });
    if (!resolved) {
      if (ev.dataTransfer) ev.dataTransfer.dropEffect = 'none';
      dropIndicator = null;
      return;
    }
    ev.preventDefault();
    if (ev.dataTransfer) ev.dataTransfer.dropEffect = 'move';
    dropIndicator = { section: sec, targetId: resolved.targetId, position: resolved.position };
  }

  function handleBotDrop(ev: DragEvent, sec: BotStripSection, targetId: number): void {
    if (draggingBotId === null) {
      if (hasForeignHomeBotDrag(ev.dataTransfer)) ev.stopPropagation();
      return;
    }
    ev.stopPropagation();
    const curDragId = draggingBotId;
    const curSec = draggingSection;
    const rawPosition =
      dropIndicator?.section === sec && dropIndicator.targetId === targetId
        ? dropIndicator.position
        : resolveRawPointerPosition(ev, resolveElementDropRect(ev.currentTarget), 'horizontal');
    clearBotDrag();
    if (curSec !== sec) return;
    const resolved = resolveEffectiveDrop({
      ids: sectionBotIds(sec),
      draggedId: curDragId,
      targetId,
      rawPosition,
    });
    if (!resolved) return;
    ev.preventDefault();
    commitSectionOrder(sec, resolved.nextIds);
  }

  function handleSectionTailDragOver(ev: DragEvent, sec: BotStripSection): void {
    if (draggingBotId === null) {
      if (hasForeignHomeBotDrag(ev.dataTransfer)) {
        ev.stopPropagation();
        if (ev.dataTransfer) ev.dataTransfer.dropEffect = 'none';
      }
      return;
    }
    ev.stopPropagation();
    if (draggingSection !== sec) {
      if (ev.dataTransfer) ev.dataTransfer.dropEffect = 'none';
      dropIndicator = null;
      return;
    }
    const resolved = resolveContainerTailDrop(sectionBotIds(sec), draggingBotId);
    if (!resolved) {
      if (ev.dataTransfer) ev.dataTransfer.dropEffect = 'none';
      dropIndicator = null;
      return;
    }
    ev.preventDefault();
    if (ev.dataTransfer) ev.dataTransfer.dropEffect = 'move';
    dropIndicator = { section: sec, targetId: resolved.targetId, position: resolved.position };
  }

  function handleSectionTailDrop(ev: DragEvent, sec: BotStripSection): void {
    if (draggingBotId === null) {
      if (hasForeignHomeBotDrag(ev.dataTransfer)) ev.stopPropagation();
      return;
    }
    ev.stopPropagation();
    const curDragId = draggingBotId;
    const curSec = draggingSection;
    clearBotDrag();
    if (curSec !== sec) return;
    const resolved = resolveContainerTailDrop(sectionBotIds(sec), curDragId);
    if (!resolved) return;
    ev.preventDefault();
    commitSectionOrder(sec, resolved.nextIds);
  }

  function handleBotDragEnd(ev: DragEvent): void {
    ev.stopPropagation();
    clearBotDrag();
  }

  function handleKeydown(ev: KeyboardEvent, botId: number, isWorking: boolean): void {
    if (!ev.altKey) return;
    const dir = ev.key === 'ArrowLeft' ? -1 : ev.key === 'ArrowRight' ? 1 : 0;
    if (dir === 0) return;
    ev.preventDefault();
    const wIds = workingBots.map((b) => b.id);
    const iIds = idleBots.map((b) => b.id);
    commitOrder(
      isWorking ? [...shiftId(wIds, botId, dir), ...iIds] : [...wIds, ...shiftId(iIds, botId, dir)],
    );
  }
</script>

{#if (section === 'all' || section === 'active') && workingBots.length > 0}
  <div
    class="bf-hb-work-grid"
    role="group"
    aria-label="{projName} 正在工作的 Bot"
    data-testid="home-working-bots-{projId}"
    ondragover={(e) => handleSectionTailDragOver(e, 'working')}
    ondrop={(e) => handleSectionTailDrop(e, 'working')}
  >
    {#each workingBots as bot (bot.id)}
      {@const info = resolveBotStatusDisplay(bot)}
      {@const effStatus = info.status}
      {@const statusLabel = botStatusLabel(effStatus)}
      {@const mine = botTasksFor(bot.id)}
      {@const task = pickPrimaryTask(mine)}
      {@const liveStream = activeStreamFor(bot.id)}
      {@const prog = resolveBotProgress(effStatus, mine, liveStream)}
      {@const cardBadgeLabel =
        !prog.hasDenominator && liveStream && (effStatus === 'busy' || effStatus === 'thinking')
          ? formatTurnPhaseSummary(liveStream)
          : statusLabel}
      {@const summaryText = resolveBotWorkSummary(task, liveStream)}
      <button
        type="button"
        class="bf-hb-work-card"
        class:is-dragging={draggingSection === 'working' && draggingBotId === bot.id}
        class:is-drop-before={dropIndicator?.section === 'working' && dropIndicator.targetId === bot.id && dropIndicator.position === 'before'}
        class:is-drop-after={dropIndicator?.section === 'working' && dropIndicator.targetId === bot.id && dropIndicator.position === 'after'}
        draggable="true"
        data-testid="home-bot-work-{bot.id}"
        onclick={() => onOpenBotConv(projId, bot)}
        ondragstart={(e) => handleBotDragStart(e, 'working', bot.id)}
        ondragover={(e) => handleBotDragOver(e, 'working', bot.id)}
        ondrop={(e) => handleBotDrop(e, 'working', bot.id)}
        ondragend={handleBotDragEnd}
        onkeydown={(e) => handleKeydown(e, bot.id, true)}
      >
        <div class="bf-hb-work-head">
          <BotAvatar
            botId={bot.id}
            name={bot.name}
            vendor={bot.vendor}
            status={task?.status === 'BLOCKED' || task?.status === 'REVIEW' ? 'waiting' : effStatus}
            showStatus={true}
            size={34}
            showProps={true}
            interactive={true}
          />
          <div class="bf-hb-work-meta">
            <div class="bf-hb-work-name-row">
              <span class="bf-hb-work-name">{bot.name}</span>
              <span class="bf-hb-st is-{effStatus}">{t(cardBadgeLabel)}</span>
            </div>
            <div class="bf-hb-work-task" title={summaryText}>
              {summaryText}
            </div>
          </div>
          <span class="bf-hb-work-pct" data-testid="home-bot-work-progress-{bot.id}">{prog.label}</span>
        </div>
        <div class="bf-hb-work-track" class:is-indeterminate={prog.indeterminate}>
          {#if prog.hasDenominator}
            <div class="bf-hb-work-fill is-{effStatus}" style:width="{prog.pct}%"></div>
          {:else if prog.indeterminate}
            <div class="bf-hb-work-fill is-{effStatus} is-indeterminate"></div>
          {:else if effStatus === 'error'}
            <div class="bf-hb-work-fill is-error" style:width="100%"></div>
          {/if}
        </div>
      </button>
    {/each}
  </div>
{/if}

{#if section === 'all' || section === 'idle'}
  <div
    class="bf-hb-strip"
    role="group"
    aria-label="{projName} Bot 列表"
  >
    <div class="bf-hb-strip-head">
      <span class="bf-hb-lbl">{workingBots.length > 0 ? t('空闲 Bot') : t('团队成员')}</span>
      <span class="bf-hb-count">{idleBots.length}</span>
    </div>
    <div
      class="bf-hb-grid"
      role="group"
      data-testid="home-bot-grid-{projId}"
      ondragover={(e) => handleSectionTailDragOver(e, 'idle')}
      ondrop={(e) => handleSectionTailDrop(e, 'idle')}
    >
      {#each idleBots as bot (bot.id)}
        {@const info = resolveBotStatusDisplay(bot)}
        {@const effStatus = info.status}
        {@const statusLabel = botStatusLabel(effStatus)}
        <button
          type="button"
          class="bf-hb-tile is-{effStatus}"
          class:is-dragging={draggingSection === 'idle' && draggingBotId === bot.id}
          class:is-drop-before={dropIndicator?.section === 'idle' && dropIndicator.targetId === bot.id && dropIndicator.position === 'before'}
          class:is-drop-after={dropIndicator?.section === 'idle' && dropIndicator.targetId === bot.id && dropIndicator.position === 'after'}
          draggable="true"
          title="{bot.name} · {info.title}"
          data-testid="home-bot-pill-{bot.id}"
          data-status={effStatus}
          onclick={() => onOpenBotConv(projId, bot)}
          ondragstart={(e) => handleBotDragStart(e, 'idle', bot.id)}
          ondragover={(e) => handleBotDragOver(e, 'idle', bot.id)}
          ondrop={(e) => handleBotDrop(e, 'idle', bot.id)}
          ondragend={handleBotDragEnd}
          onkeydown={(e) => handleKeydown(e, bot.id, false)}
        >
          <span class="bf-hb-tile-dot is-{effStatus}" aria-label={t(statusLabel)}></span>
          <span class="bf-hb-tile-avatar">
            <BotAvatar
              botId={bot.id}
              name={bot.name}
              vendor={bot.vendor}
              status={effStatus}
              showStatus={true}
              size={38}
              interactive={true}
            />
          </span>
          <span class="bf-hb-tile-name">{bot.name}</span>
        </button>
      {/each}
      <button
        type="button"
        class="bf-hb-tile bf-hb-add"
        title={t('新增 Bot')}
        data-testid="home-add-bot-{projId}"
        ondragover={(e) => handleSectionTailDragOver(e, 'idle')}
        ondrop={(e) => handleSectionTailDrop(e, 'idle')}
        onclick={() => onCreateBot?.()}
      >
        <span class="bf-hb-add-icon" aria-hidden="true">
          <UiIcon name="plus" size={18} />
        </span>
        <span class="bf-hb-tile-name">{t('新增 Bot')}</span>
      </button>
    </div>
  </div>
{/if}

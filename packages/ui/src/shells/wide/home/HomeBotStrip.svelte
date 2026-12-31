<script lang="ts">
  import './home_bot_strip.css';
  import { untrack } from 'svelte';
  import { botStatusLabel, resolveBotStatusDisplay } from '../../../lib/bot_status';
  import { t } from '../../../lib/i18n/index.svelte';
  import { streamStore, type TurnStreamState } from '../../../bindings/stream.svelte';
  import { tasksStore, type TaskItem } from '../../../bindings/tasks.svelte';
  import { workspaceStore, type BotItem } from '../../../bindings/workspace.svelte';
  import { BotAvatar } from '../../../components/common';
  import { UiIcon } from '../../../components/common';
  import {
    createBotStripDnd,
    pickPrimaryBotTask,
    resolveBotProgress,
    resolveBotWorkSummary,
    type BotStripDropIndicator,
    type BotStripSection,
  } from './home_bot_strip_helpers';
  import { formatTurnPhaseSummary } from './home_task_board_helpers';
  import { applyBotOrder, shiftId } from './project_stages';

  interface Props {
    projId: number;
    projName: string;
    bots: readonly BotItem[];
    section?: 'all' | 'active' | 'idle';
    onOpenBotConv: (projId: number, bot: BotItem) => void;
    onCreateBot?: () => void;
  }

  let { projId, projName, bots, section = 'all', onOpenBotConv, onCreateBot }: Props = $props();

  let localOrder = $state<number[]>([]);
  let draggingSection = $state<BotStripSection | null>(null);
  let draggingBotId = $state<number | null>(null);
  let dropIndicator = $state<BotStripDropIndicator | null>(null);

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

  function activeStreamFor(botId: number): TurnStreamState | null {
    if (!streamStore.activeBotPhase[botId]) return null;
    const cid = streamStore.getActiveConvIdForBot(botId);
    if (cid <= 0) return null;
    const hot = untrack(() => streamStore.getHot(cid));
    return hot?.active ? hot : null;
  }

  function commitOrder(nextIds: number[]): void {
    localOrder = nextIds;
    void workspaceStore.reorderBots(nextIds).catch(() => undefined);
  }

  function sectionBotIds(sec: BotStripSection): number[] {
    return sec === 'working' ? workingBots.map((b) => b.id) : idleBots.map((b) => b.id);
  }

  function commitSectionOrder(sec: BotStripSection, nextSectionIds: number[]): void {
    const wIds = workingBots.map((b) => b.id);
    const iIds = idleBots.map((b) => b.id);
    commitOrder(sec === 'working' ? [...nextSectionIds, ...iIds] : [...wIds, ...nextSectionIds]);
  }

  const dnd = createBotStripDnd({
    getProjId: () => projId,
    getSectionIds: sectionBotIds,
    getDraggingSection: () => draggingSection,
    setDraggingSection: (v) => { draggingSection = v; },
    getDraggingBotId: () => draggingBotId,
    setDraggingBotId: (v) => { draggingBotId = v; },
    getDropIndicator: () => dropIndicator,
    setDropIndicator: (v) => { dropIndicator = v; },
    onCommitSectionOrder: commitSectionOrder,
  });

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
    ondragover={(e) => dnd.onTailDragOver(e, 'working')}
    ondrop={(e) => dnd.onTailDrop(e, 'working')}
  >
    {#each workingBots as bot (bot.id)}
      {@const info = resolveBotStatusDisplay(bot)}
      {@const effStatus = info.status}
      {@const statusLabel = botStatusLabel(effStatus)}
      {@const mine = botTasksFor(bot.id)}
      {@const task = pickPrimaryBotTask(mine)}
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
        ondragstart={(e) => dnd.onDragStart(e, 'working', bot.id)}
        ondragover={(e) => dnd.onDragOver(e, 'working', bot.id)}
        ondrop={(e) => dnd.onDrop(e, 'working', bot.id)}
        ondragend={dnd.onDragEnd}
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
            <div class="bf-hb-work-task" title={summaryText}>{summaryText}</div>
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
  <div class="bf-hb-strip" role="group" aria-label="{projName} Bot 列表">
    <div class="bf-hb-strip-head">
      <span class="bf-hb-lbl">{workingBots.length > 0 ? t('空闲 Bot') : t('团队成员')}</span>
      <span class="bf-hb-count">{idleBots.length}</span>
    </div>
    <div
      class="bf-hb-grid"
      role="group"
      data-testid="home-bot-grid-{projId}"
      ondragover={(e) => dnd.onTailDragOver(e, 'idle')}
      ondrop={(e) => dnd.onTailDrop(e, 'idle')}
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
          ondragstart={(e) => dnd.onDragStart(e, 'idle', bot.id)}
          ondragover={(e) => dnd.onDragOver(e, 'idle', bot.id)}
          ondrop={(e) => dnd.onDrop(e, 'idle', bot.id)}
          ondragend={dnd.onDragEnd}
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
        ondragover={(e) => dnd.onTailDragOver(e, 'idle')}
        ondrop={(e) => dnd.onTailDrop(e, 'idle')}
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

<script lang="ts">
  import './home_task_board.css';
  import { untrack } from 'svelte';
  import { SvelteSet } from 'svelte/reactivity';
  import { resolveBotStatusDisplay } from '../../../lib/bot_status';
  import { t } from '../../../lib/i18n/index.svelte';
  import { presenceStore } from '../../../bindings/presence.svelte';
  import { streamStore } from '../../../bindings/stream.svelte';
  import { tasksStore, type TaskDecision, type TaskItem } from '../../../bindings/tasks.svelte';
  import { workspaceStore, type BotItem } from '../../../bindings/workspace.svelte';
  import { BotAvatar } from '../../../components/common';
  import { UiIcon } from '../../../components/common';
  import { TaskModal } from '../../../components/workbench';
  import HomeTaskDoneLane from './HomeTaskDoneLane.svelte';
  import HomeTaskPendingLane from './HomeTaskPendingLane.svelte';
  import HomeTaskReviewLane from './HomeTaskReviewLane.svelte';
  import HomeTaskUtilizationBadge from './HomeTaskUtilizationBadge.svelte';
  import {
    buildHomeTaskBoardData,
    dispatchHomeDecisionAnswer,
    dispatchHomeTaskAction,
    type HomeTaskActionKind,
    type HomeTaskFilter,
  } from './home_task_board_helpers';

  interface Props {
    projId: number;
    onOpenBotConv: (projId: number, bot: BotItem) => void;
    onOpenTasks?: (projId: number) => void;
  }

  let { projId, onOpenBotConv, onOpenTasks: _onOpenTasks }: Props = $props();

  let filter = $state<HomeTaskFilter>('active');
  let showAllCompact = $state(false);
  let showAllExpanded = $state(false);
  let taskModalOpen = $state(false);
  let editingTask = $state<TaskItem | null>(null);
  const busyIds = new SvelteSet<string>();
  const expandedRollups = new SvelteSet<string>();
  let boardFeedback = $state<string | null>(null);

  const HOME_BOARD_RESUME_COOLDOWN_MS = 5_000;
  let lastResumeTriggeredAt = 0;

  // BF-674 P1-2: One-shot 5s-throttled 5929 on mount / projId switch ONLY (0 reactive presenceStore reads!).
  $effect(() => {
    const pid = projId;
    if (pid <= 0) return;
    untrack(() => {
      const now = Date.now();
      if (now - lastResumeTriggeredAt < HOME_BOARD_RESUME_COOLDOWN_MS) return;
      const projBots = workspaceStore.botsByProject(pid);
      const hasBusyMissingHot = projBots.some(
        (b) => presenceStore.isBusy(b.id) && !streamStore.activeBotPhase[b.id],
      );
      if (!hasBusyMissingHot) return;
      lastResumeTriggeredAt = now;
      void streamStore.resumeActiveStreams(undefined, { backgroundOnly: true }).catch(() => {});
    });
  });

  const board = $derived(buildHomeTaskBoardData(projId));
  const projSummary = $derived(tasksStore.getProjectSummary(projId));
  const doneTotal = $derived(projSummary?.doneTotalCount ?? board.done.length);
  const hasMoreDone = $derived(tasksStore.hasMoreDone(projId));
  const loadingMoreDone = $derived(tasksStore.isLoadingMoreDone(projId));
  const activeCount = $derived(board.running.length + board.review.length + board.pending.length);
  const totalCount = $derived(activeCount + doneTotal);
  const showRunning = $derived(showAllExpanded || filter === 'active' || filter === 'running');
  const showReview = $derived(showAllExpanded || filter === 'active' || filter === 'review');
  const showPending = $derived(showAllExpanded || filter === 'active' || filter === 'pending');
  const showDone = $derived(showAllExpanded || filter === 'done');
  const visiblePending = $derived(
    showAllExpanded || showAllCompact
      ? board.standalonePending
      : board.standalonePending.slice(0, 6),
  );
  const hasPendingContent = $derived(
    board.pendingRollups.length > 0 || visiblePending.length > 0,
  );
  const visibleDone = $derived(
    showAllExpanded || showAllCompact || filter === 'done'
      ? board.done
      : board.done.slice(0, 6),
  );
  const archivedCursorMs = $derived(projSummary?.archivedCursorMs ?? null);
  const isEmpty = $derived(
    showAllExpanded
      ? totalCount === 0 && !hasMoreDone && !loadingMoreDone
      : (filter === 'active' &&
          board.running.length + board.review.length + board.pending.length === 0) ||
          (filter === 'running' && board.running.length === 0) ||
          (filter === 'review' && board.review.length === 0) ||
          (filter === 'pending' && board.pending.length === 0) ||
          (filter === 'done' &&
            board.done.length === 0 &&
            doneTotal === 0 &&
            !hasMoreDone &&
            !loadingMoreDone),
  );

  function botOf(botId?: number | null): BotItem | null {
    return botId ? (workspaceStore.getBot(botId) ?? null) : null;
  }
  function maybeAutoLoadDone(): void {
    if (board.done.length === 0 && hasMoreDone && !loadingMoreDone) {
      void tasksStore.loadMoreDone(projId, 50, { statusGroup: 'archived' }).catch(() => undefined);
    }
  }
  function selectFilter(next: HomeTaskFilter): void {
    showAllExpanded = false;
    filter = next;
    if (next === 'done') maybeAutoLoadDone();
  }
  function openNewTask(): void {
    editingTask = null;
    taskModalOpen = true;
  }
  function openEditTask(task: TaskItem): void {
    editingTask = task;
    taskModalOpen = true;
  }
  function closeTaskModal(): void {
    taskModalOpen = false;
    editingTask = null;
  }
  function toggleExpandAll(): void {
    showAllExpanded = !showAllExpanded;
    if (showAllExpanded) {
      showAllCompact = true;
      maybeAutoLoadDone();
    }
  }
  function toggleRollup(groupKey: string): void {
    if (expandedRollups.has(groupKey)) expandedRollups.delete(groupKey);
    else expandedRollups.add(groupKey);
  }
  function handleCardKey(ev: KeyboardEvent, fn: () => void): void {
    if (ev.target !== ev.currentTarget) return;
    if (ev.key === 'Enter' || ev.key === ' ') {
      ev.preventDefault();
      fn();
    }
  }

  async function runAction(key: string, work: () => Promise<string>): Promise<void> {
    if (busyIds.has(key)) return;
    busyIds.add(key);
    boardFeedback = null;
    try {
      boardFeedback = await work();
    } catch (err) {
      boardFeedback = err instanceof Error ? err.message : t('操作失败');
    } finally {
      busyIds.delete(key);
    }
  }

  function onTaskAction(ev: MouseEvent, kind: HomeTaskActionKind, task: TaskItem): void {
    ev.stopPropagation();
    void runAction(`task:${task.id}`, () => dispatchHomeTaskAction(kind, task));
  }

  function onAnswerDecision(ev: MouseEvent, dec: TaskDecision, opt: string): void {
    ev.stopPropagation();
    void runAction(`dec:${dec.id}`, () => dispatchHomeDecisionAnswer(dec, opt));
  }
</script>

<section class="bf-htb" aria-label={t('任务进行看板')} data-testid="home-task-board-{projId}">
  <div class="bf-htb-head">
    <div class="bf-htb-left">
      <span class="bf-htb-title">
        <UiIcon name="activity" size={14} />
        <span>{t('任务进行看板')}</span>
      </span>
      <div class="bf-htb-filters" role="tablist" aria-label={t('任务状态筛选')}>
        {#each [
          ['active', t('活跃任务'), activeCount],
          ['running', t('进行中'), board.running.length],
          ['review', t('待验收'), board.review.length],
          ['pending', t('待开始'), board.pending.length],
          ['done', t('已归档'), doneTotal],
        ] as [id, label, count] (id)}
          <button
            type="button"
            class="bf-htb-pill"
            class:is-active={!showAllExpanded && filter === id}
            data-testid="htb-filter-{id}-{projId}"
            onclick={() => selectFilter(id as HomeTaskFilter)}
          >
            {label} {count}
          </button>
        {/each}
      </div>
    </div>

    <div class="bf-htb-acts">
      <HomeTaskUtilizationBadge {projId} />
      <button
        type="button"
        class="bf-htb-act is-pri"
        data-testid="htb-new-task-{projId}"
        onclick={openNewTask}
      >
        {t('+ 新建任务')}
      </button>
      <button
        type="button"
        class="bf-htb-act"
        class:is-pri={showAllExpanded}
        data-testid="htb-all-tasks-{projId}"
        onclick={toggleExpandAll}
      >
        {showAllExpanded ? t('收起全部') : t('全部任务 ({count})', { count: totalCount })}
      </button>
    </div>
  </div>

  {#if boardFeedback}
    <p class="bf-htb-fb" role="status" data-testid="htb-feedback-{projId}">{boardFeedback}</p>
  {/if}

  {#if isEmpty}
    <div class="bf-htb-empty" data-testid="htb-empty-{projId}">
      <span>{filter === 'active' || showAllExpanded ? t('当前暂无进行中的任务，可在对话中向管理 Bot 派发任务或点击「+ 新建任务」就地创建。') : t('当前筛选下暂无任务')}</span>
    </div>
  {:else}
    <div class="bf-htb-lanes" role="group" aria-label={t('任务分组')} data-testid="htb-lanes-{projId}">
      {#if showRunning && board.running.length > 0}
        <div class="bf-htb-lane" data-testid="htb-lane-running-{projId}">
          <div class="bf-htb-lane-h">{t('正在进行中 ({count})', { count: board.running.length })}</div>
          <div class="bf-htb-grid">
            {#each board.running as item (item.key)}
              {@const task = item.task}
              {@const paused = task ? tasksStore.isScopePaused('task', task.id) : false}
              {@const openRunning = () => {
                if (item.bot) onOpenBotConv(projId, item.bot);
                else if (task) openEditTask(task);
              }}
              <div
                role="button"
                tabindex="0"
                class="bf-htb-card"
                data-testid="htb-run-{item.key}"
                onclick={openRunning}
                onkeydown={(ev) => handleCardKey(ev, openRunning)}
              >
                <span class="bf-htb-pulse" aria-hidden="true"></span>
                {#if item.bot}
                  <BotAvatar
                    botId={item.bot.id}
                    name={item.bot.name}
                    vendor={item.bot.vendor}
                    status={resolveBotStatusDisplay(item.bot).status}
                    showStatus={true}
                    size={22}
                  />
                {/if}
                <div class="bf-htb-body">
                  <span class="bf-htb-name">{item.title}</span>
                  <span class="bf-htb-meta">
                    {item.bot ? `${item.bot.name} · ` : ''}{item.phaseLabel}
                  </span>
                </div>
                {#if task}
                  <div class="bf-htb-ops">
                    <button
                      type="button"
                      class="bf-htb-mini"
                      disabled={busyIds.has(`task:${task.id}`)}
                      data-testid="task-submit-{task.id}"
                      onclick={(ev) => onTaskAction(ev, 'submit', task)}>{t('提审')}</button
                    >
                    <button
                      type="button"
                      class="bf-htb-mini"
                      disabled={busyIds.has(`task:${task.id}`)}
                      data-testid="task-pause-{task.id}"
                      onclick={(ev) => onTaskAction(ev, 'toggle-pause', task)}
                      >{paused ? t('恢复') : t('暂停')}</button
                    >
                  </div>
                {/if}
              </div>
            {/each}
          </div>
        </div>
      {/if}

      {#if showReview && board.review.length > 0}
        <HomeTaskReviewLane
          {projId}
          items={board.review}
          {busyIds}
          onOpenEditTask={openEditTask}
          {onTaskAction}
          {onAnswerDecision}
          onCardKey={handleCardKey}
        />
      {/if}

      {#if showPending && hasPendingContent}
        <HomeTaskPendingLane
          {projId}
          pendingTotal={board.pending.length}
          pendingRollups={board.pendingRollups}
          {visiblePending}
          standalonePendingTotal={board.standalonePending.length}
          {showAllExpanded}
          {showAllCompact}
          {busyIds}
          {expandedRollups}
          {botOf}
          onToggleRollup={toggleRollup}
          onToggleCompact={() => (showAllCompact = !showAllCompact)}
          onOpenEditTask={openEditTask}
          {onTaskAction}
          onCardKey={handleCardKey}
        />
      {/if}

      {#if showDone && (visibleDone.length > 0 || hasMoreDone || loadingMoreDone)}
        <HomeTaskDoneLane
          {projId}
          {visibleDone}
          loadedDoneCount={board.done.length}
          {doneTotal}
          {archivedCursorMs}
          {hasMoreDone}
          {loadingMoreDone}
          {botOf}
          onOpenEditTask={openEditTask}
        />
      {/if}
    </div>
  {/if}
</section>

<TaskModal open={taskModalOpen} {projId} {editingTask} onClose={closeTaskModal} />

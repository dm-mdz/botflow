<script lang="ts">
  import './home-task-board.css';
  import { untrack } from 'svelte';
  import { SvelteSet } from 'svelte/reactivity';
  import { resolveBotStatusDisplay } from '../../lib/bot-status';
  import { isEn } from '../../lib/i18n/index.svelte';
  import { presenceStore } from '../../stores/presence.svelte';
  import { streamStore } from '../../stores/stream.svelte';
  import { tasksStore, type TaskDecision, type TaskItem } from '../../stores/tasks.svelte';
  import { workspaceStore, type BotItem } from '../../stores/workspace.svelte';
  import BotAvatar from '../common/BotAvatar.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import TaskModal from '../tasks/TaskModal.svelte';
  import {
    buildHomeTaskBoardData,
    dispatchHomeDecisionAnswer,
    dispatchHomeTaskAction,
    stripMarkdownToPlainText,
    type HomeTaskActionKind,
    type HomeTaskFilter,
  } from './home-task-board-helpers';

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
    showAllExpanded || showAllCompact ? board.pending : board.pending.slice(0, 6),
  );
  const visibleDone = $derived(
    showAllExpanded || showAllCompact || filter === 'done'
      ? board.done
      : board.done.slice(0, 6),
  );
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
      void tasksStore.loadMoreDone(projId).catch(() => undefined);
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
      boardFeedback = err instanceof Error ? err.message : '操作失败';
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

<section class="bf-htb" aria-label="任务进行看板" data-testid="home-task-board-{projId}">
  <div class="bf-htb-head">
    <div class="bf-htb-left">
      <span class="bf-htb-title">
        <UiIcon name="activity" size={14} />
        <span>任务进行看板</span>
      </span>
      <div class="bf-htb-filters" role="tablist" aria-label="任务状态筛选">
        {#each [
          ['active', '全部活跃', activeCount],
          ['running', '进行中', board.running.length],
          ['review', '待验收', board.review.length],
          ['pending', '待开始', board.pending.length],
          ['done', '已完成', doneTotal],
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
      <button
        type="button"
        class="bf-htb-act is-pri"
        data-testid="htb-new-task-{projId}"
        onclick={openNewTask}
      >
        + 新建任务
      </button>
      <button
        type="button"
        class="bf-htb-act"
        class:is-pri={showAllExpanded}
        data-testid="htb-all-tasks-{projId}"
        onclick={toggleExpandAll}
      >
        {showAllExpanded ? '收起全部' : `全部任务 (${totalCount})`}
      </button>
    </div>
  </div>

  {#if boardFeedback}
    <p class="bf-htb-fb" role="status" data-testid="htb-feedback-{projId}">{boardFeedback}</p>
  {/if}

  {#if isEmpty}
    <div class="bf-htb-empty" data-testid="htb-empty-{projId}">
      <span>当前暂无进行中的任务，可在对话中向管理 Bot 派发任务或点击「+ 新建任务」就地创建。</span>
      <button type="button" class="bf-htb-act is-pri" onclick={openNewTask}>+ 新建任务</button>
    </div>
  {:else}
    <div
      class="bf-htb-lanes"
      role="group"
      aria-label="任务分组"
      data-testid="htb-lanes-{projId}"
    >
      {#if showRunning && board.running.length > 0}
        <div class="bf-htb-lane" data-testid="htb-lane-running-{projId}">
          <div class="bf-htb-lane-h">正在进行中 ({board.running.length})</div>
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
                      onclick={(ev) => onTaskAction(ev, 'submit', task)}>提审</button
                    >
                    <button
                      type="button"
                      class="bf-htb-mini"
                      disabled={busyIds.has(`task:${task.id}`)}
                      data-testid="task-pause-{task.id}"
                      onclick={(ev) => onTaskAction(ev, 'toggle-pause', task)}
                      >{paused ? '恢复' : '暂停'}</button
                    >
                  </div>
                {/if}
              </div>
            {/each}
          </div>
        </div>
      {/if}

      {#if showReview && board.review.length > 0}
        <div class="bf-htb-lane" data-testid="htb-lane-review-{projId}">
          <div class="bf-htb-lane-h">待验收 / 待决策 ({board.review.length})</div>
          <div class="bf-htb-grid">
            {#each board.review as item (item.key)}
              {@const task = item.task}
              {@const dec = item.decision}
              <div
                role="button"
                tabindex="0"
                class="bf-htb-card is-review"
                data-testid="htb-rev-{item.key}"
                onclick={() => task && openEditTask(task)}
                onkeydown={(ev) => task && handleCardKey(ev, () => openEditTask(task))}
              >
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
                  <span class="bf-htb-meta">{item.bot?.name ?? '项目决策'}</span>
                  {#if dec && dec.options.length > 0}
                    <div class="bf-htb-ops">
                      {#each dec.options as opt, idx (opt)}
                        <button
                          type="button"
                          class="bf-htb-mini is-pri"
                          disabled={busyIds.has(`dec:${dec.id}`)}
                          data-testid="htb-dec-opt-{dec.id}-{idx}"
                          onclick={(ev) => onAnswerDecision(ev, dec, opt)}>{opt}</button
                        >
                      {/each}
                    </div>
                  {/if}
                </div>
                {#if task}
                  <div class="bf-htb-ops">
                    {#if task.status === 'REVIEW'}
                      <button
                        type="button"
                        class="bf-htb-mini is-pri"
                        disabled={busyIds.has(`task:${task.id}`)}
                        data-testid="task-accept-{task.id}"
                        onclick={(ev) => onTaskAction(ev, 'accept', task)}>通过</button
                      >
                      <button
                        type="button"
                        class="bf-htb-mini"
                        disabled={busyIds.has(`task:${task.id}`)}
                        data-testid="task-reject-{task.id}"
                        onclick={(ev) => onTaskAction(ev, 'reject', task)}>驳回</button
                      >
                    {:else}
                      <button
                        type="button"
                        class="bf-htb-mini"
                        disabled={busyIds.has(`task:${task.id}`)}
                        data-testid="task-pause-{task.id}"
                        onclick={(ev) => onTaskAction(ev, 'toggle-pause', task)}>恢复</button
                      >
                    {/if}
                  </div>
                {:else}
                  <span class="bf-htb-badge is-amber">{item.meta}</span>
                {/if}
              </div>
            {/each}
          </div>
        </div>
      {/if}

      {#if showPending && visiblePending.length > 0}
        <div class="bf-htb-lane" data-testid="htb-lane-pending-{projId}">
          <div class="bf-htb-lane-h">待开始 ({board.pending.length})</div>
          <div class="bf-htb-list">
            {#each visiblePending as task (task.id)}
              {@const bot = botOf(task.assigneeBotId)}
              <div
                role="button"
                tabindex="0"
                class="bf-htb-row"
                data-testid="htb-pending-{task.id}"
                onclick={() => openEditTask(task)}
                onkeydown={(ev) => handleCardKey(ev, () => openEditTask(task))}
              >
                {#if bot}
                  <BotAvatar
                    botId={bot.id}
                    name={bot.name}
                    vendor={bot.vendor}
                    status={resolveBotStatusDisplay(bot).status}
                    showStatus={true}
                    size={18}
                  />
                {/if}
                <span class="bf-htb-name">{stripMarkdownToPlainText(task.title) || task.title}</span>
                <div class="bf-htb-ops bf-htb-ops-end">
                  <button
                    type="button"
                    class="bf-htb-mini is-pri"
                    disabled={busyIds.has(`task:${task.id}`)}
                    data-testid="task-start-{task.id}"
                    onclick={(ev) => onTaskAction(ev, 'start', task)}>开始</button
                  >
                  <span class="bf-htb-badge">待开始</span>
                </div>
              </div>
            {/each}
          </div>
          {#if !showAllExpanded && board.pending.length > 6}
            <button
              type="button"
              class="bf-htb-more"
              onclick={() => (showAllCompact = !showAllCompact)}
            >
              {showAllCompact ? '收起' : `查看全部 (${board.pending.length})`}
            </button>
          {/if}
        </div>
      {/if}

      {#if showDone && (visibleDone.length > 0 || hasMoreDone || loadingMoreDone)}
        <div class="bf-htb-lane" data-testid="htb-lane-done-{projId}">
          <div class="bf-htb-lane-h">近期已完成 ({doneTotal})</div>
          {#if visibleDone.length > 0}
            <div class="bf-htb-list">
              {#each visibleDone as task (task.id)}
                {@const bot = botOf(task.assigneeBotId)}
                <button
                  type="button"
                  class="bf-htb-row"
                  data-testid="htb-done-{task.id}"
                  onclick={() => openEditTask(task)}
                >
                  {#if bot}
                    <BotAvatar
                      botId={bot.id}
                      name={bot.name}
                      vendor={bot.vendor}
                      status={resolveBotStatusDisplay(bot).status}
                      showStatus={true}
                      size={18}
                    />
                  {/if}
                  <span class="bf-htb-name">{stripMarkdownToPlainText(task.title) || task.title}</span>
                  <span class="bf-htb-badge is-done">已完成</span>
                </button>
              {/each}
            </div>
          {/if}
          {#if loadingMoreDone}
            <div class="bf-htb-more" data-testid="home-task-board-loading-done">
              {isEn() ? 'Loading completed tasks...' : '正在加载已完成任务…'}
            </div>
          {:else if hasMoreDone}
            <button
              type="button"
              class="bf-htb-more"
              data-testid="home-task-board-load-more-done"
              onclick={() => void tasksStore.loadMoreDone(projId).catch(() => undefined)}
            >
              {isEn()
                ? `Load more completed (${board.done.length}/${doneTotal})`
                : `加载更多已完成 (${board.done.length}/${doneTotal})`}
            </button>
          {/if}
        </div>
      {/if}
    </div>
  {/if}
</section>

<TaskModal open={taskModalOpen} {projId} {editingTask} onClose={closeTaskModal} />

<script lang="ts">
  import { t } from '../../../lib/i18n/index.svelte';
  import { UiIcon } from '../../common';
  import type { DynamicPlanStatus, DynamicPlanTask } from './bot_dynamic_model';

  interface Props {
    tasks: readonly DynamicPlanTask[];
    title?: string;
    emptyText?: string;
    variant?: 'formal' | 'live';
    showRatio?: boolean;
    summaryCounts?: {
      doneTotalCount: number;
      activeCount: number;
      totalCount: number;
    } | null;
    donePaginated?: boolean;
    loading?: boolean;
    onLoadMoreDone?: () => void;
    testId?: string;
  }

  let {
    tasks,
    title,
    emptyText,
    variant = 'formal',
    showRatio = true,
    summaryCounts = null,
    donePaginated = false,
    loading = false,
    onLoadMoreDone,
    testId = 'bot-task-plan-board',
  }: Props = $props();
  let filter = $state<'all' | 'todo' | 'done'>('all');

  const loadedDoneCount = $derived(tasks.filter((item) => item.status === 'done').length);
  const loadedTodoCount = $derived(tasks.length - loadedDoneCount);
  const doneCount = $derived(summaryCounts ? summaryCounts.doneTotalCount : loadedDoneCount);
  const todoCount = $derived(summaryCounts ? summaryCounts.activeCount : loadedTodoCount);
  const totalCount = $derived(summaryCounts ? summaryCounts.totalCount : tasks.length);
  const headingText = $derived(title ?? t('正式任务计划'));
  const emptyMessage = $derived(emptyText ?? t('暂无正式任务计划'));

  const ordered = $derived.by(() => {
    if (variant === 'live') return [...tasks];
    const rank: Record<DynamicPlanStatus, number> = {
      running: 0,
      blocked: 1,
      pending: 2,
      done: 3,
      cancelled: 4,
    };
    const list = [...tasks].sort((a, b) => rank[a.status] - rank[b.status]);
    if (filter === 'done') return list.filter((item) => item.status === 'done');
    if (filter === 'todo') return list.filter((item) => item.status !== 'done');
    return list;
  });

  const STATUS_TAG: Record<DynamicPlanStatus, string> = {
    running: '进行中',
    blocked: '待确认',
    pending: '待做',
    done: '已完成',
    cancelled: '已取消',
  };
</script>

<section class="bf-tp" class:is-live={variant === 'live'} data-testid={testId}>
  <div class="bf-tp-head">
    <h4 class="bf-tp-h">
      {#if variant === 'live'}
        <span class="bf-tp-live-dot" aria-hidden="true"></span>
      {/if}
      <span>{headingText}</span>
      {#if showRatio && !donePaginated}
        <span class="bf-tp-count" data-testid="bot-task-plan-count">({doneCount}/{totalCount})</span>
      {:else if variant === 'formal' && donePaginated}
        <span class="bf-tp-count" data-testid="bot-task-plan-count">{t('待做')} {todoCount}</span>
      {:else if doneCount > 0}
        <span class="bf-tp-count" data-testid="bot-task-plan-count">{t('已完成 {count} 步', { count: doneCount })}</span>
      {/if}
    </h4>
    {#if variant === 'formal'}
      <div class="bf-tp-tabs" role="tablist" aria-label={headingText}>
        <button
          type="button"
          role="tab"
          class="bf-tp-tab"
          class:is-active={filter === 'all'}
          aria-selected={filter === 'all'}
          onclick={() => (filter = 'all')}
        >
          {t('全部')}
        </button>
        <button
          type="button"
          role="tab"
          class="bf-tp-tab"
          class:is-active={filter === 'todo'}
          aria-selected={filter === 'todo'}
          onclick={() => (filter = 'todo')}
        >
          {t('待做')}
          {todoCount}
        </button>
        <button
          type="button"
          role="tab"
          class="bf-tp-tab"
          class:is-active={filter === 'done'}
          aria-selected={filter === 'done'}
          onclick={() => (filter = 'done')}
        >
          {#if donePaginated}
            {t('近期已完成')}
          {:else}
            {t('已完成')}
            {doneCount}
          {/if}
        </button>
      </div>
    {/if}
  </div>

  <div
    class="bf-tp-box"
    class:is-live={variant === 'live'}
    data-testid={variant === 'live' ? 'bot-turn-steps-scroll' : 'bot-task-plan-scroll'}
  >
    {#if ordered.length === 0}
      {#if totalCount > 0 && loading}
        <div class="bf-tp-empty" data-testid="bot-task-plan-loading">{t('正在加载已完成任务…')}</div>
      {:else if totalCount > 0 && filter === 'todo' && todoCount === 0}
        <div class="bf-tp-empty" data-testid="bot-task-plan-filter-empty">{t('当前无待做任务，全部 {count} 项已完成', { count: doneCount })}</div>
      {:else if totalCount > 0 && filter === 'done' && doneCount === 0}
        <div class="bf-tp-empty" data-testid="bot-task-plan-filter-empty">{t('暂无已完成任务')}</div>
      {:else if totalCount > 0}
        <div class="bf-tp-empty bf-tp-empty-act" data-testid="bot-task-plan-unhydrated">
          <span>{t('共 {count} 项已完成任务尚未加载', { count: doneCount || totalCount })}</span>
          {#if onLoadMoreDone}
            <button type="button" class="bf-tp-load-btn" data-testid="bot-task-plan-load-more" onclick={onLoadMoreDone}>{t('加载已完成任务')}</button>
          {/if}
        </div>
      {:else}
        <div class="bf-tp-empty">{emptyMessage}</div>
      {/if}
    {:else}
      {#each ordered as task (task.id)}
        <div class="bf-tp-row" class:is-done={task.status === 'done'}>
          <span class="bf-tp-ico is-{task.status}" aria-hidden="true">
            {#if task.status === 'done'}
              <UiIcon name="check" size={11} strokeWidth={2.2} />
            {:else}
              <span class="bf-tp-dot"></span>
            {/if}
          </span>
          <div class="bf-tp-meta">
            <div class="bf-tp-title" title={task.title}>{task.title}</div>
            <div class="bf-tp-sub">
              <span>{t(task.stage)}</span>
              <span>·</span>
              <span class="bf-tp-st is-{task.status}">{t(STATUS_TAG[task.status])}</span>
            </div>
          </div>
        </div>
      {/each}
    {/if}
  </div>
</section>

<style>
  .bf-tp {
    display: flex;
    flex-direction: column;
    flex-shrink: 0;
    min-width: 0;
    gap: 6px;
  }
  .bf-tp-head {
    display: flex;
    align-items: center;
    justify-content: space-between;
    gap: 6px;
  }
  .bf-tp-h {
    margin: 0 0 0 4px;
    font-size: 0.74rem;
    font-weight: 500;
    color: var(--color-text-muted);
    display: inline-flex;
    align-items: center;
    gap: 5px;
    min-width: 0;
  }
  .bf-tp-live-dot {
    width: 6px;
    height: 6px;
    border-radius: var(--radius-pill);
    background: var(--color-accent);
    flex-shrink: 0;
  }
  .bf-tp-count {
    font-family: var(--font-mono);
    font-size: 0.7rem;
    color: var(--color-text-secondary);
  }
  .bf-tp-tabs {
    display: inline-flex;
    gap: 2px;
    padding: 2px;
    border-radius: var(--radius-pill);
    background: var(--color-surface-elevated);
  }
  .bf-tp-tab {
    border: none;
    border-radius: var(--radius-pill);
    background: transparent;
    color: var(--color-text-muted);
    padding: 2px 7px;
    font-size: 0.68rem;
    cursor: pointer;
    white-space: nowrap;
  }
  .bf-tp-tab.is-active {
    background: var(--color-surface-active);
    color: var(--color-text-primary);
    font-weight: 600;
  }
  .bf-tp-box {
    max-height: 168px;
    overflow-y: auto;
    overscroll-behavior: contain;
    padding: 8px 10px;
    border-radius: var(--radius-lg);
    background: var(--color-surface-elevated);
    border: 1px solid var(--color-border-subtle);
    display: flex;
    flex-direction: column;
    gap: 6px;
  }
  .bf-tp-box.is-live {
    max-height: 148px;
    background: var(--color-surface-card);
    border-color: color-mix(in srgb, var(--color-accent) 28%, var(--color-border-subtle));
  }
  .bf-tp-empty {
    font-size: 0.76rem;
    color: var(--color-text-muted);
    text-align: center;
    padding: 18px 0;
  }
  .bf-tp-empty-act {
    display: flex;
    flex-direction: column;
    align-items: center;
    gap: 8px;
  }
  .bf-tp-load-btn {
    padding: 4px 10px;
    border-radius: var(--radius-pill);
    border: 1px solid var(--color-border-strong);
    background: var(--color-surface-card);
    color: var(--color-text-primary);
    font-size: 0.72rem;
    cursor: pointer;
  }
  .bf-tp-row {
    display: flex;
    align-items: flex-start;
    flex-shrink: 0;
    min-width: 0;
    gap: 8px;
    padding: 6px 8px;
    border-radius: var(--radius-sm);
    background: var(--color-surface-card);
    border: 1px solid var(--color-border-subtle);
  }
  .bf-tp-box.is-live .bf-tp-row {
    background: var(--color-surface-elevated);
  }
  .bf-tp-row.is-done {
    opacity: 0.68;
  }
  .bf-tp-ico {
    width: 16px;
    height: 16px;
    margin-top: 2px;
    border-radius: var(--radius-pill);
    border: 1.5px solid var(--color-border-strong);
    display: inline-flex;
    align-items: center;
    justify-content: center;
    flex-shrink: 0;
    color: var(--color-text-inverse);
  }
  .bf-tp-ico.is-done {
    border-color: var(--stage-accepted);
    background: var(--stage-accepted);
  }
  .bf-tp-ico.is-running {
    border-color: var(--stage-running);
  }
  .bf-tp-ico.is-blocked {
    border-color: var(--stage-review);
  }
  .bf-tp-dot {
    width: 6px;
    height: 6px;
    border-radius: var(--radius-pill);
    background: transparent;
  }
  .bf-tp-ico.is-running .bf-tp-dot {
    background: var(--stage-running);
  }
  .bf-tp-ico.is-blocked .bf-tp-dot {
    background: var(--stage-review);
  }
  .bf-tp-meta {
    flex: 1;
    min-width: 0;
    display: flex;
    flex-direction: column;
    gap: 2px;
  }
  .bf-tp-title {
    font-size: 0.78rem;
    font-weight: 500;
    color: var(--color-text-primary);
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
  }
  .bf-tp-row.is-done .bf-tp-title {
    text-decoration: line-through;
    color: var(--color-text-secondary);
  }
  .bf-tp-sub {
    display: flex;
    align-items: center;
    gap: 5px;
    font-size: 0.68rem;
    color: var(--color-text-muted);
  }
  .bf-tp-st.is-running {
    color: var(--color-accent);
  }
  .bf-tp-st.is-blocked {
    color: var(--color-warning);
  }
  .bf-tp-st.is-done {
    color: var(--stage-accepted);
  }
</style>

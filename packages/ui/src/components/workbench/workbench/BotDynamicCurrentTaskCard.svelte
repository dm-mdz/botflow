<script lang="ts">
  import { t } from '../../../lib/i18n/index.svelte';
  import type { buildDynamicTaskState, DynamicPlanStatus } from './bot_dynamic_model';

  type DynamicCurrentTask = NonNullable<ReturnType<typeof buildDynamicTaskState>['currentTask']>;

  interface Props {
    currentTask: DynamicCurrentTask | null;
    isBotRunning: boolean;
  }

  let { currentTask, isBotRunning }: Props = $props();

  const INDETERMINATE_SEGMENTS = [0, 1, 2, 3, 4] as const;
  const TASK_STATUS_LABEL: Record<DynamicPlanStatus, string> = {
    running: '进行中',
    blocked: '待确认',
    pending: '待开始',
    done: '已完成',
    cancelled: '已取消',
  };

  const indeterminateTone = $derived<'running' | 'blocked' | 'idle'>(
    currentTask?.status === 'blocked' ? 'blocked' : isBotRunning ? 'running' : 'idle',
  );
  const indeterminateLitCount = $derived(indeterminateTone === 'running' ? 3 : 2);
</script>

<section class="bf-dyn-sec" data-testid="bot-current-task-card">
  <h4 class="bf-dyn-h">{t('当前任务')}</h4>
  <div class="bf-dyn-card">
    {#if currentTask}
      <div class="bf-dyn-task-top">
        <span class="bf-dyn-task-badge is-{currentTask.status}">
          {t(TASK_STATUS_LABEL[currentTask.status])}
        </span>
        <span class="bf-dyn-task-stage" title={t(currentTask.stage)}>{t(currentTask.stage)}</span>
        {#if currentTask.progress}
          <span class="bf-dyn-task-pct" data-testid="dyn-task-progress-ratio">
            {currentTask.progress.done}/{currentTask.progress.total}
          </span>
        {:else}
          <span class="bf-dyn-task-status-txt" data-testid="dyn-task-status-summary">
            {currentTask.completedSteps > 0
              ? t('执行中 · 已完成 {count} 步', { count: currentTask.completedSteps })
              : t(currentTask.statusSummary)}
          </span>
        {/if}
      </div>
      <div class="bf-dyn-task-title" title={currentTask.title}>{currentTask.title}</div>
      {#if currentTask.detail}
        <div class="bf-dyn-task-detail" title={currentTask.detail}>{currentTask.detail}</div>
      {/if}
      {#if currentTask.progress}
        <div
          class="bf-dyn-track"
          role="progressbar"
          aria-valuemin={0}
          aria-valuemax={currentTask.progress.total}
          aria-valuenow={currentTask.progress.done}
          aria-label={t('任务进度 {done}/{total}', {
            done: currentTask.progress.done,
            total: currentTask.progress.total,
          })}
          data-testid="dyn-task-progress-real"
        >
          <div class="bf-dyn-fill is-{currentTask.status}" style:width="{currentTask.progress.pct}%"></div>
        </div>
      {:else if currentTask.isLive || currentTask.status === 'running'}
        <div
          class="bf-dyn-seg-track"
          role="progressbar"
          aria-label={t('执行中')}
          data-testid="dyn-task-progress-indeterminate"
        >
          {#each INDETERMINATE_SEGMENTS as segIdx (segIdx)}
            <span class="bf-dyn-seg is-{indeterminateTone}" class:is-lit={segIdx < indeterminateLitCount}></span>
          {/each}
        </div>
      {/if}
    {:else}
      <div class="bf-dyn-empty">{t('当前空闲，暂无运行中的任务')}</div>
    {/if}
  </div>
</section>

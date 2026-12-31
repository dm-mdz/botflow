<script lang="ts">
  import './tasks_pane.css';
  import { t } from '../../../lib/i18n/index.svelte';
  import { routerStore } from '../../../bindings/router.svelte';
  import { tasksStore } from '../../../bindings/tasks.svelte';
  import { workspaceStore } from '../../../bindings/workspace.svelte';
  import {
    attachTouchPullRefresh,
    PullRefreshIndicator,
    UiIcon,
    type PullRefreshPhase,
  } from '../../common';
  import ApprovalsCenterPane from './ApprovalsCenterPane.svelte';
  import SchedulesTab from './SchedulesTab.svelte';

  interface Props {
    projId?: number | null;
    paneVisible?: boolean;
    showApprovalsCenter?: boolean;
    enablePtr?: boolean;
    onSelectBot?: (botId: number) => void;
    onBack?: () => void;
  }

  let {
    projId,
    paneVisible = true,
    showApprovalsCenter,
    enablePtr,
    onSelectBot: _onSelectBot,
    onBack: _onBack,
  }: Props = $props();

  const effectiveShowApprovals = $derived(
    showApprovalsCenter !== undefined
      ? showApprovalsCenter
      : routerStore.tasksViewMode === 'approvals',
  );

  const resolvedProjId = $derived<number>(
    projId !== undefined && projId !== null
      ? projId
      : routerStore.projId > 0
        ? routerStore.projId
        : (workspaceStore.projects.find((p) => !p.archived)?.id ??
            workspaceStore.projects[0]?.id ??
            0),
  );

  let refreshSeq = $state(0);
  let focusFormSeq = $state(0);
  let formOpen = $state(false);
  let refreshError = $state<string | null>(null);
  let paneEl: HTMLElement | undefined = $state();
  let ptrPhase = $state<PullRefreshPhase>('idle');
  let ptrPullPx = $state(0);

  $effect(() => {
    if (paneVisible && resolvedProjId > 0) {
      tasksStore.flushDirtyProjectIfNeeded(resolvedProjId);
    }
  });

  $effect(() => {
    const el = paneEl;
    if (!el || effectiveShowApprovals) return;
    return attachTouchPullRefresh(el, {
      onRefresh: refreshAll,
      onStateChange: (phase, px) => {
        ptrPhase = phase;
        ptrPullPx = px;
      },
      ...(enablePtr !== undefined ? { enabled: () => enablePtr } : {}),
    });
  });

  async function refreshAll(): Promise<void> {
    refreshSeq += 1;
    refreshError = null;
    try {
      await tasksStore.refresh(resolvedProjId);
    } catch (err) {
      refreshError = err instanceof Error ? err.message : t('刷新失败');
    }
  }

  function handleToggleScheduleForm(): void {
    if (formOpen) {
      formOpen = false;
      return;
    }
    formOpen = true;
    focusFormSeq += 1;
  }
</script>

{#if effectiveShowApprovals}
  <ApprovalsCenterPane projId={resolvedProjId} {paneVisible} {enablePtr} />
{:else}
<section bind:this={paneEl} class="bf-tasks" aria-label={t('定时任务')} data-testid="tasks-pane">
  <PullRefreshIndicator phase={ptrPhase} pullPx={ptrPullPx} />
  <header class="bf-tk-top">
    <div class="bf-tk-tabs">
      <h1 class="bf-tk-heading" data-testid="tasks-schedules-heading">
        <UiIcon name="clock" size={16} />
        <span>{t('定时任务')}</span>
      </h1>
    </div>
    <div class="bf-tk-tools">
      <button
        type="button"
        class="bf-tasks-btn"
        onclick={() => void refreshAll()}
        data-testid="tasks-refresh-btn"
      >
        {t('刷新')}
      </button>
      <button
        type="button"
        class="bf-tasks-btn"
        class:bf-tk-primary={!formOpen}
        aria-expanded={formOpen}
        onclick={handleToggleScheduleForm}
        data-testid="tasks-new-schedule-btn"
      >
        {formOpen ? t('收起') : `+ ${t('定时任务')}`}
      </button>
    </div>
  </header>

  {#if refreshError}
    <p class="bf-tk-fb is-err" role="alert" data-testid="tasks-refresh-error">{refreshError}</p>
  {/if}

  <SchedulesTab
    projId={resolvedProjId}
    {paneVisible}
    {refreshSeq}
    {focusFormSeq}
    {formOpen}
    onFormOpenChange={(open) => (formOpen = open)}
  />
</section>
{/if}

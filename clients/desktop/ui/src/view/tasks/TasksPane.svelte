<script lang="ts">
  import './tasks-pane.css';
  import { t } from '../../lib/i18n/index.svelte';
  import { routerStore } from '../../stores/router.svelte';
  import { tasksStore } from '../../stores/tasks.svelte';
  import { workspaceStore } from '../../stores/workspace.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import SchedulesTab from './SchedulesTab.svelte';

  interface Props {
    projId?: number | null;
    paneVisible?: boolean;
    onSelectBot?: (botId: number) => void;
    onBack?: () => void;
  }

  let { projId, paneVisible = true, onSelectBot: _onSelectBot, onBack: _onBack }: Props = $props();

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

  $effect(() => {
    if (paneVisible && resolvedProjId > 0) {
      tasksStore.flushDirtyProjectIfNeeded(resolvedProjId);
    }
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

<section class="bf-tasks" aria-label={t('定时任务')} data-testid="tasks-pane">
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
        class="bf-tk-btn"
        onclick={() => void refreshAll()}
        data-testid="tasks-refresh-btn"
      >
        {t('刷新')}
      </button>
      <button
        type="button"
        class="bf-tk-btn"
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

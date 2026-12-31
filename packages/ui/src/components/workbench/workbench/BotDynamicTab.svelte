<script lang="ts">
  // Static 5-segment progress block classes (.bf-dyn-seg-track, .bf-dyn-seg.is-lit.is-running,
  // .bf-dyn-seg.is-lit.is-blocked, .bf-dyn-seg.is-lit.is-idle) live in bot_dynamic_tab.css.
  import './bot_dynamic_tab.css';
  import { untrack } from 'svelte';
  import { formatCronSummary } from '../../../lib/cron_format';
  import { isBotBusy } from '../../../lib/bot_status';
  import { isEn, t } from '../../../lib/i18n/index.svelte';
  import { filterBotPendingItems } from '../../../lib/pending_items';
  import { callWorkspaceRpc } from '../../../bindings/actions/workspace_rpc_actions';
  import { hostBridge, isControlOnlyHost } from '../../../app/host_platform_adapter';
  import { botTaskPlanStore } from '../../../bindings/bot_task_plan_cache.svelte';
  import { chatStore } from '../../../bindings/chat.svelte';
  import { clusterStore, formatDeviceLabel } from '../../../bindings/cluster.svelte';
  import { isProjectDirectorBot } from '../../../bindings/org_role_policy';
  import { presenceStore } from '../../../bindings/presence.svelte';
  import { routerStore } from '../../../bindings/router.svelte';
  import { streamStore, type TurnStreamState } from '../../../bindings/stream.svelte';
  import { tasksStore, type TaskSchedule } from '../../../bindings/tasks.svelte';
  import { todosStore } from '../../../bindings/todos.svelte';
  import { workspaceStore, type BotItem } from '../../../bindings/workspace.svelte';
  import { UiIcon } from '../../common';
  import BotDynamicCurrentTaskCard from './BotDynamicCurrentTaskCard.svelte';
  import BotDynamicMemorySection from './BotDynamicMemorySection.svelte';
  import BotTaskPlanCard from './BotTaskPlanCard.svelte';
  import { buildDynamicTaskState } from './bot_dynamic_model';

  interface Props {
    projId?: number | null;
    bot?: BotItem | null;
    botId?: number | null;
    onOpenComputer?: (tab?: 'home' | 'terminal' | 'browser' | 'diff' | 'devices') => void;
  }

  let { projId = null, bot = null, botId = null, onOpenComputer }: Props = $props();
  let scheduleStatus = $state<string | null>(null);
  let scheduleError = $state<string | null>(null);
  let runStateById = $state<Record<number, 'triggering' | 'triggered'>>({});
  let statusTimer: ReturnType<typeof setTimeout> | null = null;
  const cooldownTimers = new Map<number, ReturnType<typeof setTimeout>>();
  const RUN_NOW_COOLDOWN_MS = 3000;
  let loadingMoreDone = $state(false);
  let autoHydratedDoneKey = '';

  function isScheduleBotRunning(targetBotId: number): boolean {
    if (targetBotId <= 0) return false;
    if (presenceStore.isBusy(targetBotId) || Boolean(streamStore.activeBotPhase[targetBotId])) return true;
    const target = workspaceStore.getBot(targetBotId);
    if (!target) return false;
    if (isBotBusy(target)) return true;
    const raw = String(target.effectiveStatus ?? (target as { status?: string }).status ?? '').toLowerCase();
    return raw === 'busy' || raw === 'running' || raw === 'thinking' || raw === 'streaming' || raw === 'tool_calling';
  }

  $effect(() => () => {
    if (statusTimer) clearTimeout(statusTimer);
    for (const tm of cooldownTimers.values()) clearTimeout(tm);
    cooldownTimers.clear();
  });

  const resolvedBot = $derived<BotItem | null>(
    bot ?? (botId ? (workspaceStore.getBot(botId) ?? null) : null),
  );
  const resolvedProjId = $derived<number | null>(projId ?? resolvedBot?.projId ?? null);
  const resolvedProj = $derived(resolvedProjId ? (workspaceStore.getProject(resolvedProjId) ?? null) : null);
  const isDirector = $derived(
    Boolean(resolvedBot && (resolvedBot.isManager || isProjectDirectorBot(resolvedProj, resolvedBot))),
  );
  const taskMutationRev = $derived(resolvedProjId ? tasksStore.getTaskMutationRev(resolvedProjId) : 0);
  const botPlanEntry = $derived(
    resolvedProjId && resolvedBot && !isDirector
      ? botTaskPlanStore.get(resolvedProjId, resolvedBot.id)
      : null,
  );
  const schedules = $derived.by<TaskSchedule[]>(() =>
    resolvedProjId ? tasksStore.schedules.filter((s) => s.projId === resolvedProjId) : tasksStore.schedules,
  );

  const assignedExecNode = $derived.by(() => {
    const devId = resolvedBot?.execDeviceId;
    if (devId) return clusterStore.nodes.find((n) => n.deviceId === devId) ?? null;
    return clusterStore.nodes.find((n) => n.isPrimary) ?? clusterStore.nodes.find((n) => n.isLocal) ?? null;
  });

  const assignedDeviceNames = $derived.by(() => {
    const controlOnly = isControlOnlyHost();
    const devId = resolvedBot?.execDeviceId;
    const node = assignedExecNode;
    if (node?.name) return [node.name === '当前连接电脑' || node.name === '本机电脑' ? t(node.name) : node.name];
    if (devId) {
      const lbl = formatDeviceLabel(devId);
      return [lbl === '当前连接电脑' || lbl === '本机电脑' ? t(lbl) : lbl];
    }
    return [controlOnly ? t('当前连接电脑') : t('本机电脑')];
  });

  const botConvIds = $derived.by(() => {
    const ids = new Set<number>();
    if (!resolvedBot) return ids;
    if (resolvedBot.dmConvId && resolvedBot.dmConvId > 0) ids.add(resolvedBot.dmConvId);
    for (const c of chatStore.conversations) {
      if (!c.isGroup && c.memberBotIds.includes(resolvedBot.id)) ids.add(c.id);
    }
    return ids;
  });

  const botPendingState = $derived(
    filterBotPendingItems(todosStore.items, tasksStore.decisions, {
      botId: resolvedBot?.id ?? null,
      projId: resolvedProjId,
      botConvIds,
    }),
  );
  const pendingTodos = $derived(botPendingState.deduped.todos);
  const pendingConfirmEntries = $derived(botPendingState.entries);

  const botPresenceState = $derived(resolvedBot ? presenceStore.get(resolvedBot.id).state : 'IDLE');
  const isBotRunning = $derived(botPresenceState === 'STARTING' || botPresenceState === 'STREAMING');
  const isBusy = $derived(resolvedBot ? presenceStore.isBusy(resolvedBot.id) : false);
  const computerStatusLabel = $derived(
    isBusy ? t('运行中') : assignedExecNode?.online === false ? t('已离线') : t('在线待命'),
  );

  const dynamicTaskState = $derived.by(() => {
    const activeStreams: TurnStreamState[] = [];
    if (resolvedBot) {
      if (streamStore.activeBotPhase[resolvedBot.id]) {
        const cid = streamStore.getActiveConvIdForBot(resolvedBot.id);
        const hot = cid > 0 ? untrack(() => streamStore.getHot(cid)) : null;
        if (hot?.active) activeStreams.push(hot);
      }
    } else {
      for (const rawBotId of Object.keys(streamStore.activeBotPhase)) {
        const cid = streamStore.getActiveConvIdForBot(Number(rawBotId));
        const hot = cid > 0 ? untrack(() => streamStore.getHot(cid)) : null;
        if (hot?.active) activeStreams.push(hot);
      }
    }
    return buildDynamicTaskState({
      projId: resolvedProjId,
      bot: resolvedBot,
      isDirector,
      isBusy,
      formalTasks: tasksStore.tasks,
      botFormalTasks: botPlanEntry?.summary ? botPlanEntry.tasks : null,
      botFormalTotalCount: botPlanEntry?.summary ? botPlanEntry.summary.totalCount : null,
      activeStreams,
      pendingTodos,
      conversations: chatStore.conversations,
      listMsgsByConv: (cid) => chatStore.getMessages(cid),
    });
  });

  const currentTask = $derived(dynamicTaskState.currentTask);
  const turnSteps = $derived(dynamicTaskState.turnSteps);
  const hasRealPlanDenominator = $derived(dynamicTaskState.hasRealPlanDenominator);
  const formalTasks = $derived(dynamicTaskState.formalTasks);
  const formalScope = $derived(dynamicTaskState.formalScope);
  const projSummary = $derived(resolvedProjId ? (tasksStore.getProjectSummary(resolvedProjId) ?? null) : null);
  const formalSummaryCounts = $derived.by(() => {
    const src = formalScope === 'project' ? projSummary : (botPlanEntry?.summary ?? null);
    return src ? { doneTotalCount: src.doneTotalCount, activeCount: src.activeCount, totalCount: src.totalCount } : null;
  });
  const formalDonePaginated = $derived(
    formalScope === 'bot' && !botPlanEntry?.summary && Boolean(projSummary?.hasMoreDone),
  );

  $effect(() => {
    const pid = resolvedProjId;
    const curBot = resolvedBot;
    const rev = taskMutationRev;
    if (!pid || pid <= 0 || !curBot || isDirector) return;
    void botTaskPlanStore.ensure(pid, curBot.id, rev);
  });

  // BF-1002: Auto-hydrate paginated done tasks once per (projId, rev) when summary has done items but list is empty
  $effect(() => {
    const pid = resolvedProjId;
    const rev = taskMutationRev;
    if (!pid || pid <= 0 || formalScope !== 'project') return;
    if (formalTasks.length > 0 || !(formalSummaryCounts && formalSummaryCounts.doneTotalCount > 0)) return;
    const key = `${pid}:${rev}`;
    if (autoHydratedDoneKey === key) return;
    autoHydratedDoneKey = key;
    untrack(() => { loadingMoreDone = true; });
    void tasksStore.loadMoreDone(pid).finally(() => { loadingMoreDone = false; });
  });

  function handleLoadMoreDone(): void {
    const pid = resolvedProjId;
    if (!pid || pid <= 0 || loadingMoreDone) return;
    loadingMoreDone = true;
    void tasksStore.loadMoreDone(pid).finally(() => { loadingMoreDone = false; });
  }

  async function toggleSchedule(item: TaskSchedule): Promise<void> {
    scheduleStatus = null;
    scheduleError = null;
    try {
      await tasksStore.upsertSchedule({ ...item, enabled: !item.enabled });
    } catch (err) {
      scheduleError = err instanceof Error ? err.message : '更新定时任务状态失败';
    }
  }

  async function runScheduleNow(item: TaskSchedule): Promise<void> {
    if (runStateById[item.id]) return;
    void hostBridge.triggerHaptic?.('medium')?.catch(() => undefined);
    runStateById = { ...runStateById, [item.id]: 'triggering' };
    if (statusTimer) {
      clearTimeout(statusTimer);
      statusTimer = null;
    }
    scheduleStatus = null;
    scheduleError = null;
    const targetBotId = item.targetBotId || resolvedBot?.id || 0;
    try {
      await callWorkspaceRpc('task.schedule.upsert', {
        id: item.id, schedule_id: item.id, proj_id: item.projId, bot_id: targetBotId,
        expr: item.cronExpr, cron_or_sec: item.cronExpr, timezone: item.timezone ?? '',
        prompt: item.prompt || item.name, prompt_text: item.prompt || item.name,
        enabled: item.enabled, run_now: true,
      });
      const nowMs = Date.now();
      tasksStore.schedules = tasksStore.schedules.map((s) =>
        s.id === item.id ? { ...s, lastRunMs: nowMs, runCount: (s.runCount ?? 0) + 1, lastStatus: 'ok' } : s,
      );
      runStateById = { ...runStateById, [item.id]: 'triggered' };
      const prevTimer = cooldownTimers.get(item.id);
      if (prevTimer) clearTimeout(prevTimer);
      cooldownTimers.set(item.id, setTimeout(() => {
        cooldownTimers.delete(item.id);
        const { [item.id]: _drop, ...rest } = runStateById;
        runStateById = rest;
      }, RUN_NOW_COOLDOWN_MS));
      const botName = workspaceStore.getBot(targetBotId)?.name ?? resolvedBot?.name ?? (item.name || item.prompt);
      scheduleStatus = t('已触发「{name}」立即运行，定时规则仍保留按计划巡航', { name: botName });
      statusTimer = setTimeout(() => {
        scheduleStatus = null;
        statusTimer = null;
      }, 4500);
      if (item.projId > 0) void tasksStore.refresh(item.projId, { force: true, skipDecisions: true }).catch(() => undefined);
    } catch (err) {
      const { [item.id]: _drop, ...rest } = runStateById;
      runStateById = rest;
      scheduleError = err instanceof Error ? err.message : t('操作失败');
    }
  }

  function handleOpenComputer(): void {
    if (onOpenComputer) onOpenComputer('home');
    else routerStore.openWorkbenchTab('computer');
  }
</script>

<div class="bf-dyn" data-testid="bot-dynamic-tab">
  <BotDynamicCurrentTaskCard {currentTask} {isBotRunning} />

  {#if turnSteps.length > 0}
    <BotTaskPlanCard
      tasks={turnSteps}
      title={t('本轮执行步骤')}
      emptyText={t('本轮暂无执行步骤')}
      variant="live"
      showRatio={hasRealPlanDenominator}
      testId="bot-turn-steps-board"
    />
  {/if}

  <BotTaskPlanCard
    tasks={formalTasks}
    title={t('正式任务计划')}
    emptyText={t('暂无正式任务计划')}
    variant="formal"
    showRatio={!formalDonePaginated}
    summaryCounts={formalSummaryCounts}
    donePaginated={formalDonePaginated}
    loading={loadingMoreDone}
    onLoadMoreDone={formalScope === 'project' && resolvedProjId && formalSummaryCounts && formalSummaryCounts.doneTotalCount > 0 ? handleLoadMoreDone : undefined}
    testId="bot-task-plan-board"
  />

  <section class="bf-dyn-sec">
    <h4 class="bf-dyn-h">{t('定时任务')}</h4>
    <div class="bf-dyn-card">
      {#if schedules.length === 0}
        <div class="bf-dyn-empty">{t('暂无定时任务')}</div>
      {:else}
        {#each schedules as sch (sch.id)}
          {@const schBotId = sch.targetBotId || resolvedBot?.id || 0}
          {@const schRunning = isScheduleBotRunning(schBotId)}
          {@const schRunState = runStateById[sch.id]}
          <div class="bf-dyn-sch-row">
            <UiIcon name="clock" size={15} />
            <div class="bf-dyn-sch-meta">
              <div class="bf-dyn-sch-head">
                <div class="bf-dyn-sch-name" title={sch.name || sch.prompt}>{sch.name || sch.prompt}</div>
                {#if schRunning}
                  <span class="bf-dyn-running-badge" data-testid="dyn-schedule-bot-running-{sch.id}">
                    <span class="bf-dyn-running-dot" aria-hidden="true"></span>
                    {t('执行中')}
                  </span>
                {/if}
              </div>
              <div class="bf-dyn-sch-sub" title={sch.cronExpr}>
                <span>{formatCronSummary(sch.cronExpr)}</span>
                {#if (sch.runCount ?? 0) > 0}
                  <span data-testid="dyn-schedule-counts-{sch.id}"> · {t('累计运行')} {sch.runCount}</span>
                {/if}
              </div>
            </div>
            <button type="button" class="bf-dyn-save bf-dyn-run-btn" class:is-triggering={schRunState === 'triggering'} class:is-triggered={schRunState === 'triggered'} disabled={Boolean(schRunState)} data-testid="dyn-schedule-run-now-{sch.id}" onclick={() => void runScheduleNow(sch)}>
              {schRunState === 'triggering' ? t('触发中…') : schRunState === 'triggered' ? t('已触发') : t('立即运行')}
            </button>
            <button
              type="button"
              role="switch"
              aria-checked={sch.enabled}
              aria-label="切换 {sch.name || sch.prompt}"
              class="bf-dyn-switch"
              class:is-on={sch.enabled}
              onclick={() => void toggleSchedule(sch)}
            >
              <span class="bf-dyn-switch-knob"></span>
            </button>
          </div>
        {/each}
      {/if}
      {#if scheduleError}
        <div class="bf-dyn-fb is-err" role="alert" data-testid="dyn-schedule-feedback">{scheduleError}</div>
      {:else if scheduleStatus}
        <div class="bf-dyn-fb bf-dyn-toast" role="status" data-testid="dyn-schedule-feedback">{scheduleStatus}</div>
      {/if}
    </div>
  </section>

  <section class="bf-dyn-sec">
    <h4 class="bf-dyn-h">{t('电脑')}</h4>
    <button type="button" class="bf-dyn-card bf-dyn-pc-card" data-testid="bot-computer-card" onclick={handleOpenComputer}>
      <div class="bf-dyn-pc-meta">
        <div class="bf-dyn-pc-title">
          {resolvedBot ? (isEn() ? `${resolvedBot.name}'s Computer` : `${resolvedBot.name} 的电脑`) : t('电脑')}
        </div>
        <div class="bf-dyn-pc-sub" data-testid="bot-computer-status">
          {computerStatusLabel} · {assignedDeviceNames.join(' / ')}
        </div>
      </div>
      <div class="bf-dyn-pc-screen" class:is-busy={isBusy}>
        <UiIcon name="terminal" size={18} />
        <span class="bf-dyn-pc-dot"></span>
      </div>
    </button>
  </section>

  {#if pendingConfirmEntries.length > 0}
    <section class="bf-dyn-sec" data-testid="bot-pending-confirm-section">
      <h4 class="bf-dyn-h">{t('待你确认')} ({pendingConfirmEntries.length})</h4>
      <div class="bf-dyn-card">
        {#each pendingConfirmEntries.slice(0, 3) as entry (entry.id)}
          <div class="bf-dyn-todo-row" data-testid="bot-pending-item-{entry.id}">
            <UiIcon name="shield" size={14} />
            <span class="bf-dyn-todo-title">{entry.title}</span>
          </div>
        {/each}
      </div>
    </section>
  {/if}

  <BotDynamicMemorySection {resolvedBot} />
</div>

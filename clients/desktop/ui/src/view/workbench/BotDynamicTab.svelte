<script lang="ts">
  import './bot-dynamic-tab.css';
  import { untrack } from 'svelte';
  import { formatCronSummary } from '../../lib/cron-format';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { filterBotPendingItems } from '../../lib/pending-items';
  import { rpcClient } from '../../rpc/client';
  import { isControlOnlyHost } from '../../rpc/host_bridge';
  import { botTaskPlanStore } from '../../stores/bot_task_plan_cache.svelte';
  import { chatStore } from '../../stores/chat.svelte';
  import { clusterStore, formatDeviceLabel } from '../../stores/cluster.svelte';
  import { isProjectDirectorBot } from '../../stores/org-role-policy';
  import { presenceStore } from '../../stores/presence.svelte';
  import { routerStore } from '../../stores/router.svelte';
  import { streamStore, type TurnStreamState } from '../../stores/stream.svelte';
  import { tasksStore, type TaskSchedule } from '../../stores/tasks.svelte';
  import { todosStore } from '../../stores/todos.svelte';
  import { workspaceStore, type BotItem } from '../../stores/workspace.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import { buildDynamicTaskState, type DynamicPlanStatus } from './bot-dynamic-model';
  import BotTaskPlanCard from './BotTaskPlanCard.svelte';

  const BOT_MEM_MAX_CHARS = 4000;

  interface Props {
    projId?: number | null;
    bot?: BotItem | null;
    botId?: number | null;
    onOpenComputer?: (tab?: 'home' | 'terminal' | 'browser' | 'diff' | 'devices') => void;
  }

  let { projId = null, bot = null, botId = null, onOpenComputer }: Props = $props();
  let memoryDraft = $state('');
  let memorySaved = $state<string | null>(null);
  let memoryError = $state<string | null>(null);
  let scheduleStatus = $state<string | null>(null);
  let scheduleError = $state<string | null>(null);
  let lastBotKey = '';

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
    resolvedProjId
      ? tasksStore.schedules.filter((s) => s.projId === resolvedProjId)
      : tasksStore.schedules,
  );

  const assignedExecNode = $derived.by(() => {
    const devId = resolvedBot?.execDeviceId;
    if (devId) return clusterStore.nodes.find((n) => n.deviceId === devId) ?? null;
    return (
      clusterStore.nodes.find((n) => n.isPrimary) ??
      clusterStore.nodes.find((n) => n.isLocal) ??
      null
    );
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
      if (!c.isGroup && c.memberBotIds.includes(resolvedBot.id)) {
        ids.add(c.id);
      }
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

  const botPresenceState = $derived(
    resolvedBot ? presenceStore.get(resolvedBot.id).state : 'IDLE',
  );
  const isBotRunning = $derived(
    botPresenceState === 'STARTING' || botPresenceState === 'STREAMING',
  );
  const isBusy = $derived(resolvedBot ? presenceStore.isBusy(resolvedBot.id) : false);
  const computerStatusLabel = $derived(
    isBusy
      ? t('运行中')
      : assignedExecNode?.online === false
        ? t('已离线')
        : t('在线待命'),
  );
  const memCodePoints = $derived(Array.from(memoryDraft).length);
  const memOverLimit = $derived(memCodePoints > BOT_MEM_MAX_CHARS);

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

  const INDETERMINATE_SEGMENTS = [0, 1, 2, 3, 4] as const;

  const currentTask = $derived(dynamicTaskState.currentTask);
  const indeterminateTone = $derived<'running' | 'blocked' | 'idle'>(
    currentTask?.status === 'blocked' ? 'blocked' : isBotRunning ? 'running' : 'idle',
  );
  const indeterminateLitCount = $derived(indeterminateTone === 'running' ? 3 : 2);
  const turnSteps = $derived(dynamicTaskState.turnSteps);
  const hasRealPlanDenominator = $derived(dynamicTaskState.hasRealPlanDenominator);
  const formalTasks = $derived(dynamicTaskState.formalTasks);
  const formalScope = $derived(dynamicTaskState.formalScope);
  const projSummary = $derived(resolvedProjId ? (tasksStore.getProjectSummary(resolvedProjId) ?? null) : null);
  const formalSummaryCounts = $derived.by(() => {
    const src = formalScope === 'project' ? projSummary : (botPlanEntry?.summary ?? null);
    return src
      ? { doneTotalCount: src.doneTotalCount, activeCount: src.activeCount, totalCount: src.totalCount }
      : null;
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

  const TASK_STATUS_LABEL: Record<DynamicPlanStatus, string> = {
    running: '进行中',
    blocked: '待确认',
    pending: '待开始',
    done: '已完成',
    cancelled: '已取消',
  };

  $effect(() => {
    const curBot = resolvedBot;
    const key = curBot ? String(curBot.id) : 'none';
    if (key === lastBotKey) return;
    lastBotKey = key;
    memorySaved = null;
    memoryError = null;
    memoryDraft = '';
    if (!curBot) return;
    void rpcClient
      .call<{ content?: string }>('chat.mem.get', {
        scope: 'bot',
        bot_id: curBot.id,
      })
      .then((res) => {
        if (lastBotKey === key && typeof res?.content === 'string') {
          memoryDraft = res.content;
        }
      })
      .catch(() => undefined);
  });

  async function toggleSchedule(item: TaskSchedule): Promise<void> {
    const nextEnabled = !item.enabled;
    scheduleStatus = null;
    scheduleError = null;
    try {
      await tasksStore.upsertSchedule({
        ...item,
        enabled: nextEnabled,
      });
    } catch (err) {
      scheduleError = err instanceof Error ? err.message : '更新定时任务状态失败';
    }
  }

  async function runScheduleNow(item: TaskSchedule): Promise<void> {
    scheduleStatus = null;
    scheduleError = null;
    try {
      await rpcClient.call('task.schedule.upsert', {
        id: item.id,
        schedule_id: item.id,
        proj_id: item.projId,
        bot_id: item.targetBotId || resolvedBot?.id || 0,
        expr: item.cronExpr,
        cron_or_sec: item.cronExpr,
        prompt: item.prompt || item.name,
        prompt_text: item.prompt || item.name,
        enabled: item.enabled,
        run_now: true,
      });
      scheduleStatus = `已触发「${item.name || item.prompt}」立即运行`;
    } catch (err) {
      scheduleError = err instanceof Error ? err.message : '立即运行定时任务失败';
    }
  }

  async function saveBotMemory(): Promise<void> {
    memorySaved = null;
    memoryError = null;
    if (!resolvedBot) {
      memoryError = '当前未选中 Bot';
      return;
    }
    if (memOverLimit) {
      memoryError = `私有记忆超出 ${BOT_MEM_MAX_CHARS} 字上限`;
      return;
    }
    try {
      await rpcClient.call('chat.mem.set', {
        scope: 'bot',
        bot_id: resolvedBot.id,
        content: memoryDraft,
      });
      memorySaved = '已保存该 Bot 私有记忆';
    } catch (err) {
      memoryError = err instanceof Error ? err.message : '保存 Bot 私有记忆失败';
    }
  }

  function handleOpenComputer(): void {
    if (onOpenComputer) onOpenComputer('home');
    else routerStore.openWorkbenchTab('computer');
  }
</script>

<div class="bf-dyn" data-testid="bot-dynamic-tab">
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
            <div
              class="bf-dyn-fill is-{currentTask.status}"
              style:width="{currentTask.progress.pct}%"
            ></div>
          </div>
        {:else if currentTask.isLive || currentTask.status === 'running'}
          <div
            class="bf-dyn-seg-track"
            role="progressbar"
            aria-label={t('执行中')}
            data-testid="dyn-task-progress-indeterminate"
          >
            {#each INDETERMINATE_SEGMENTS as segIdx (segIdx)}
              <span
                class="bf-dyn-seg is-{indeterminateTone}"
                class:is-lit={segIdx < indeterminateLitCount}
              ></span>
            {/each}
          </div>
        {/if}
      {:else}
        <div class="bf-dyn-empty">{t('当前空闲，暂无运行中的任务')}</div>
      {/if}
    </div>
  </section>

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
    testId="bot-task-plan-board"
  />

  <section class="bf-dyn-sec">
    <h4 class="bf-dyn-h">{t('定时任务')}</h4>
    <div class="bf-dyn-card">
      {#if schedules.length === 0}
        <div class="bf-dyn-empty">{t('暂无定时任务')}</div>
      {:else}
        {#each schedules as sch (sch.id)}
          <div class="bf-dyn-sch-row">
            <UiIcon name="clock" size={15} />
            <div class="bf-dyn-sch-meta">
              <div class="bf-dyn-sch-name" title={sch.name || sch.prompt}>{sch.name || sch.prompt}</div>
              <div class="bf-dyn-sch-sub" title={sch.cronExpr}>{formatCronSummary(sch.cronExpr)}</div>
            </div>
            <button
              type="button"
              class="bf-dyn-save"
              data-testid="dyn-schedule-run-now-{sch.id}"
              onclick={() => void runScheduleNow(sch)}
            >
              {t('立即运行')}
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
        <div class="bf-dyn-fb is-err" role="alert">{scheduleError}</div>
      {:else if scheduleStatus}
        <div class="bf-dyn-fb" role="status">{scheduleStatus}</div>
      {/if}
    </div>
  </section>

  <section class="bf-dyn-sec">
    <h4 class="bf-dyn-h">{t('电脑')}</h4>
    <button
      type="button"
      class="bf-dyn-card bf-dyn-pc-card"
      data-testid="bot-computer-card"
      onclick={handleOpenComputer}
    >
      <div class="bf-dyn-pc-meta">
        <div class="bf-dyn-pc-title">
          {resolvedBot
            ? isEn()
              ? `${resolvedBot.name}'s Computer`
              : `${resolvedBot.name} 的电脑`
            : t('电脑')}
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

  <section class="bf-dyn-sec" data-testid="memory-tab">
    <div class="bf-dyn-row-h">
      <h4 class="bf-dyn-h">{t('私有记忆')}</h4>
      <button
        type="button"
        class="bf-dyn-save"
        disabled={memOverLimit}
        data-testid="bot-memory-save-btn"
        onclick={() => void saveBotMemory()}>{t('保存')}</button
      >
    </div>
    <div class="bf-dyn-card">
      <textarea
        class="bf-dyn-mem-in"
        rows="3"
        placeholder={t('记录仅属于该 Bot 的专属习惯、口径或上下文记忆…')}
        data-testid="bot-memory-textarea"
        bind:value={memoryDraft}
      ></textarea>
      {#if memOverLimit}
        <div class="bf-dyn-fb is-err" role="alert">
          已超出 {BOT_MEM_MAX_CHARS} 字上限（当前 {memCodePoints} 字）
        </div>
      {:else if memoryError}
        <div class="bf-dyn-fb is-err" role="alert">{memoryError}</div>
      {:else if memorySaved}
        <div class="bf-dyn-fb" role="status">{t(memorySaved)}</div>
      {/if}
    </div>
  </section>
</div>

<style>
  .bf-dyn-task-status-txt {
    margin-left: auto;
    flex-shrink: 0;
    font-size: 0.7rem;
    font-weight: 500;
    color: var(--color-text-secondary);
    white-space: nowrap;
  }
  .bf-dyn-seg-track {
    display: grid;
    grid-template-columns: repeat(5, 1fr);
    gap: 4px;
    height: 4px;
  }
  .bf-dyn-seg {
    height: 100%;
    border-radius: var(--radius-pill);
    background: var(--color-surface-card);
  }
  .bf-dyn-seg.is-lit.is-running {
    background: var(--color-accent);
  }
  .bf-dyn-seg.is-lit.is-blocked {
    background: var(--stage-review);
  }
  .bf-dyn-seg.is-lit.is-idle {
    background: var(--color-accent);
    opacity: 0.45;
  }
</style>

<script lang="ts">
  import { botStatusLabel, isBotBusy, resolveBotStatusDisplay } from '../../../lib/bot_status';
  import { isEn, t } from '../../../lib/i18n/index.svelte';
  import { chatStore } from '../../../bindings/chat.svelte';
  import {
    formatCompletedRelative,
    formatExactTimestamp,
    minuteClock,
    resolveBotLastCompleted,
  } from '../../../bindings/minute_clock.svelte';
  import { streamStore } from '../../../bindings/stream.svelte';
  import { tasksStore, type TaskItem } from '../../../bindings/tasks.svelte';
  import { workspaceStore, type BotItem, type ProjectItem } from '../../../bindings/workspace.svelte';
  import { BotAvatar } from '../../../components/common';
  import { UiIcon } from '../../../components/common';
  import { stripMarkdownToPlainText } from './home_task_board_helpers';
  import { resolveProjectStages, summarizeStages } from './project_stages';

  interface Props {
    proj: ProjectItem;
    leadBot: BotItem | null;
    subBots: readonly BotItem[];
    onOpenBotConv: (projId: number, bot: BotItem) => void;
    onCreateBot?: (projId: number) => void;
  }

  let { proj, leadBot, subBots, onOpenBotConv, onCreateBot }: Props = $props();

  const MAX_GRID_SLOTS = 5;

  const liveProj = $derived(workspaceStore.getProject(proj.id) ?? proj);
  const stageRows = $derived(resolveProjectStages(liveProj));
  const projTasks = $derived(tasksStore.tasks.filter((tk) => tk.projId === proj.id));
  const projSummary = $derived(tasksStore.getProjectSummary(proj.id));
  const taskCounts = $derived.by(() => {
    if (projSummary) {
      const cbs = projSummary.countsByStatus;
      if (Object.keys(cbs).length > 0) {
        const running = cbs.doing ?? ((cbs.DOING ?? 0) + (cbs.IN_PROGRESS ?? 0) + (cbs.RUNNING ?? 0));
        const done = projSummary.doneTotalCount;
        const todo = Math.max(0, projSummary.activeCount - running);
        return { running, todo, done, total: projSummary.totalCount };
      }
    }
    let running = 0;
    let todo = 0;
    let done = 0;
    for (const tk of projTasks) {
      if (tk.status === 'DONE') done += 1;
      else if (tk.status === 'IN_PROGRESS') running += 1;
      else todo += 1;
    }
    if (projSummary) {
      return {
        running,
        todo,
        done: projSummary.doneTotalCount,
        total: projSummary.totalCount,
      };
    }
    return { running, todo, done, total: projTasks.length };
  });

  const leadStatusInfo = $derived(leadBot ? resolveBotStatusDisplay(leadBot) : null);
  const leadStatus = $derived(leadStatusInfo?.status ?? 'idle');
  const leadStatusText = $derived(leadStatusInfo ? botStatusLabel(leadStatusInfo.status) : t('待配置'));

  const activeTask = $derived.by<TaskItem | null>(() => {
    const byLead = leadBot
      ? projTasks.filter((tk) => tk.assigneeBotId === leadBot.id)
      : [];
    const pickFrom = (list: readonly TaskItem[]): TaskItem | null =>
      list.find((tk) => tk.status === 'IN_PROGRESS') ??
      list.find((tk) => tk.status === 'BLOCKED' || tk.status === 'REVIEW') ??
      list.find((tk) => tk.status === 'OPEN') ??
      null;
    return pickFrom(byLead) ?? pickFrom(projTasks);
  });

  const taskSummaryText = $derived.by(() => {
    if (activeTask) {
      const title = stripMarkdownToPlainText(activeTask.title) || activeTask.title.trim();
      if (title) return title;
    }
    if (stageRows.length > 0) {
      return summarizeStages(stageRows, liveProj.stage);
    }
    const desc = stripMarkdownToPlainText(liveProj.description) || liveProj.description.trim();
    if (desc) {
      return desc;
    }
    const plainStage = liveProj.stage?.trim();
    if (plainStage) {
      return `${t('阶段')}：${plainStage}`;
    }
    if (leadBot && isBotBusy(leadBot)) {
      return t('正在推进当前会话任务');
    }
    if (!leadBot) {
      return t('尚未配置项目主控，点击新增 Bot');
    }
    return t('当前暂无进行中的任务');
  });

  const anyBusy = $derived(
    Boolean(leadBot && isBotBusy(leadBot)) || subBots.some((b) => isBotBusy(b)),
  );
  const leadCompleted = $derived(
    leadBot && !anyBusy && leadStatus === 'idle'
      ? resolveBotLastCompleted(
          leadBot,
          chatStore.conversations,
          (cid) => chatStore.getMessages(cid),
          (cid) => streamStore.get(cid),
        )
      : null,
  );
  const leadCompletedText = $derived(
    leadCompleted
      ? formatCompletedRelative(leadCompleted.finishedAtMs, minuteClock.nowMs, {
          pendingReview: leadCompleted.pendingReview,
        })
      : '',
  );

  const progressModel = $derived.by(() => {
    const stageTotal = stageRows.reduce((sum, r) => sum + Math.max(0, r.total), 0);
    const stageDone = stageRows.reduce((sum, r) => sum + Math.min(r.done, r.total), 0);
    if (stageTotal > 0) {
      const pct = Math.min(100, Math.round((stageDone / stageTotal) * 100));
      return {
        hasDenominator: true,
        indeterminate: false,
        pct,
        label: `${stageDone}/${stageTotal}`,
        pctText: `${pct}%`,
      };
    }
    if (taskCounts.total > 0) {
      const pct = Math.min(100, Math.round((taskCounts.done / taskCounts.total) * 100));
      return {
        hasDenominator: true,
        indeterminate: false,
        pct,
        label: `${taskCounts.done}/${taskCounts.total}`,
        pctText: `${pct}%`,
      };
    }
    return {
      hasDenominator: false,
      indeterminate: anyBusy,
      pct: 0,
      label: anyBusy ? t('进行中') : t('暂无任务进度'),
      pctText: '',
    };
  });

  let rosterExpanded = $state(false);
  const hasOverflow = $derived(subBots.length > MAX_GRID_SLOTS);
  const visibleSubBots = $derived(
    rosterExpanded || !hasOverflow ? subBots : subBots.slice(0, MAX_GRID_SLOTS - 1),
  );
  const extraSubCount = $derived(
    hasOverflow && !rosterExpanded ? subBots.length - (MAX_GRID_SLOTS - 1) : 0,
  );
  const hiddenSubTitle = $derived(
    hasOverflow
      ? subBots
          .slice(MAX_GRID_SLOTS - 1)
          .map((b) => b.name)
          .join('、')
      : '',
  );

  function handleCardClick(): void {
    if (leadBot) {
      onOpenBotConv(proj.id, leadBot);
    } else {
      onCreateBot?.(proj.id);
    }
  }
</script>

<article
  class="bf-hc-card"
  class:is-busy={anyBusy}
  data-testid={leadBot ? `home-compact-card-${leadBot.id}` : `home-compact-empty-${proj.id}`}
>
  <button
    type="button"
    class="bf-hc-main-hit"
    data-testid="home-compact-lead-btn-{proj.id}"
    onclick={handleCardClick}
  >
    <div class="bf-hc-head">
    <div class="bf-hc-avatar">
      {#if leadBot}
        <BotAvatar
          botId={leadBot.id}
          name={leadBot.name}
          vendor={leadBot.vendor}
          status={leadStatus}
          showStatus={true}
          size={34}
        />
      {:else}
        <span class="bf-hc-avatar-fallback" aria-hidden="true">
          <UiIcon name="bot" size={18} />
        </span>
      {/if}
    </div>
    <div class="bf-hc-ident">
      <div class="bf-hc-name-row">
        <span class="bf-hc-name">{leadBot ? leadBot.name : liveProj.name}</span>
        <span class="bf-hc-status is-{leadStatus}">{leadStatusText}</span>
      </div>
      <div class="bf-hc-sub-row">
        <span class="bf-hc-proj-badge" title={liveProj.name}>{liveProj.name}</span>
        {#if taskCounts.total > 0}
          <span class="bf-hc-counts">
            {t('进行中 {running} · 待做 {todo} · 已完成 {done}', taskCounts)}
          </span>
        {/if}
        {#if leadBot && leadCompleted && leadCompletedText}
          <span
            class="bf-hc-completed"
            data-testid="home-compact-completed-{leadBot.id}"
            title={formatExactTimestamp(leadCompleted.finishedAtMs)}
          >
            {leadCompletedText}
          </span>
        {/if}
      </div>
    </div>
  </div>

  <div class="bf-hc-mid">
    <p class="bf-hc-task" title={taskSummaryText}>{taskSummaryText}</p>
    <div class="bf-hc-prog-bar-row">
      <div
        class="bf-hc-track"
        class:is-indeterminate={progressModel.indeterminate}
        role="progressbar"
        aria-label={t('{name} 任务进度', { name: liveProj.name })}
        aria-valuemin={0}
        aria-valuemax={100}
        aria-valuenow={progressModel.hasDenominator ? progressModel.pct : undefined}
      >
        {#if progressModel.hasDenominator}
          <span
            class="bf-hc-fill"
            class:is-done={progressModel.pct >= 100}
            style:width="{progressModel.pct}%"
          ></span>
        {:else if progressModel.indeterminate}
          <span class="bf-hc-fill is-indeterminate"></span>
        {/if}
      </div>
      <span class="bf-hc-prog-val">
        {#if progressModel.hasDenominator}
          <span class="bf-hc-prog-frac">{progressModel.label}</span>
          <span class="bf-hc-prog-pct">{progressModel.pctText}</span>
        {:else}
          <span class="bf-hc-prog-lbl">{progressModel.label}</span>
        {/if}
      </span>
    </div>
  </div>
  </button>

  <div class="bf-hc-foot">
    {#if visibleSubBots.length > 0}
      <div class="bf-hc-roster" aria-label={t('下挂岗位成员')}>
        {#each visibleSubBots as sub (sub.id)}
          {@const subInfo = resolveBotStatusDisplay(sub)}
          {@const subStatusText = botStatusLabel(subInfo.status)}
          <button
            type="button"
            class="bf-hc-sub-bot is-{subInfo.status}"
            data-testid="home-compact-sub-{sub.id}"
            aria-label="{sub.name} · {subStatusText}"
            onclick={() => onOpenBotConv(proj.id, sub)}
          >
            <span class="bf-hc-sub-dot is-{subInfo.status}" aria-hidden="true"></span>
            <BotAvatar
              botId={sub.id}
              name={sub.name}
              vendor={sub.vendor}
              status={subInfo.status}
              showStatus={false}
              size={20}
            />
            <span class="bf-hc-sub-name">{sub.name}</span>
            <span class="bf-hc-sub-status is-{subInfo.status}">{subStatusText}</span>
          </button>
        {/each}
        {#if hasOverflow}
          <button
            type="button"
            class="bf-hc-sub-more"
            data-testid="home-compact-more-{proj.id}"
            aria-expanded={rosterExpanded}
            aria-label={rosterExpanded
              ? (isEn() ? 'Collapse sub-bots' : '收起下挂岗位成员')
              : (isEn()
                ? `Expand ${extraSubCount} more bots: ${hiddenSubTitle}`
                : `展开其余 ${extraSubCount} 位岗位成员：${hiddenSubTitle}`)}
            onclick={() => (rosterExpanded = !rosterExpanded)}
          >
            {rosterExpanded ? t('收起') : `+${extraSubCount}`}
          </button>
        {/if}
      </div>
    {:else}
      <div class="bf-hc-foot-empty">
        {leadBot ? t('暂无下挂岗位 Bot') : t('点击新增 Bot')}
      </div>
    {/if}
  </div>
</article>

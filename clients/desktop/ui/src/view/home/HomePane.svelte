<script lang="ts">
  import './home-pane.css';
  import { runManualBotListRefresh } from '../../app-lifecycle';
  import appIconUrl from '../../assets/app-icon.png';
  import { isBotBusy } from '../../lib/bot-status';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { getCoreEndpoints, isControlOnlyHost } from '../../rpc/host_bridge';
  import { acctUsageStore } from '../../stores/acct_usage.svelte';
  import { chatStore } from '../../stores/chat.svelte';
  import { connStore } from '../../stores/conn.svelte';
  import { prefsStore } from '../../stores/prefs.svelte';
  import { routerStore } from '../../stores/router.svelte';
  import { tasksStore } from '../../stores/tasks.svelte';
  import { todosStore } from '../../stores/todos.svelte';
  import {
    isForemanBot,
    isProjectDirectorBot,
    workspaceStore,
    type BotItem,
    type ProjectItem,
  } from '../../stores/workspace.svelte';
  import PullRefreshIndicator from '../common/PullRefreshIndicator.svelte';
  import { attachTouchPullRefresh, type PullRefreshPhase } from '../common/touch-pull-refresh';
  import UiIcon from '../common/UiIcon.svelte';
  import HomeCompactCard from './HomeCompactCard.svelte';
  import HomeProjectCard from './HomeProjectCard.svelte';

  type HomeViewMode = 'compact' | 'detailed';
  const HOME_MODE_PREFIX = 'mode:';

  interface CompactCardEntry {
    key: string;
    proj: ProjectItem;
    leadBot: BotItem | null;
    subBots: BotItem[];
  }

  interface Props {
    scopeProjId?: number | null;
    onOpenBotConv?: (projId: number, bot: BotItem) => void;
    onOpenProject?: (projId: number) => void;
    onViewAllProjects?: () => void;
    onCreateProject?: () => void;
    onEditProject?: (projId: number) => void;
    onCreateBot?: (projId?: number) => void;
    onOpenImport?: () => void;
    onOpenPairGuide?: () => void;
  }

  let {
    scopeProjId,
    onOpenBotConv,
    onOpenProject,
    onViewAllProjects,
    onCreateProject,
    onEditProject,
    onCreateBot,
    onOpenImport,
    onOpenPairGuide,
  }: Props = $props();

  let homeScrollEl = $state<HTMLElement | null>(null);
  let pullPhase = $state<PullRefreshPhase>('idle');
  let pullPx = $state(0);

  $effect(() => {
    const el = homeScrollEl;
    if (!el) return;
    return attachTouchPullRefresh(el, {
      onRefresh: () => runManualBotListRefresh(),
      onStateChange: (phase, px) => {
        pullPhase = phase;
        pullPx = px;
      },
    });
  });

  const controlOnly = $derived(isControlOnlyHost());
  const unpairedControlOnly = $derived(
    controlOnly && (!getCoreEndpoints().authToken || connStore.status !== 'connected'),
  );

  const homeViewMode = $derived.by<HomeViewMode>(() => {
    const tag = prefsStore.homeCardOrder.find((k) => k.startsWith(HOME_MODE_PREFIX));
    return tag === 'mode:compact' ? 'compact' : 'detailed';
  });

  function setHomeViewMode(next: HomeViewMode): void {
    const base = prefsStore.homeCardOrder.filter((k) => !k.startsWith(HOME_MODE_PREFIX));
    prefsStore.setHomeCardOrder([...base, `${HOME_MODE_PREFIX}${next}`]);
  }

  const resolvedScopeId = $derived<number | null>(
    scopeProjId !== undefined
      ? scopeProjId
      : routerStore.homeScopeAll
        ? null
        : routerStore.projId || null,
  );

  const allProjects = $derived(workspaceStore.projects);
  const activeProjects = $derived(allProjects.filter((p) => !p.archived));
  const archivedCount = $derived(allProjects.length - activeProjects.length);
  const focusedProject = $derived(
    resolvedScopeId ? (activeProjects.find((p) => p.id === resolvedScopeId) ?? null) : null,
  );
  const visibleProjects = $derived(focusedProject ? [focusedProject] : activeProjects);
  const scopedBots = $derived.by(() => {
    if (focusedProject) return workspaceStore.botsByProject(focusedProject.id);
    const visibleProjIds = new Set(visibleProjects.map((p) => p.id));
    return workspaceStore.bots.filter((b) => !b.hidden && visibleProjIds.has(b.projId));
  });
  const busyBotCount = $derived(scopedBots.filter((b) => isBotBusy(b)).length);
  const pendingTodoCount = $derived(todosStore.items.length);
  const activeProjIdsKey = $derived(activeProjects.map((p) => p.id).join(','));

  $effect(() => {
    if (resolvedScopeId !== null) {
      if (resolvedScopeId > 0) {
        tasksStore.flushDirtyProjectIfNeeded(resolvedScopeId);
      }
      return;
    }
    const key = activeProjIdsKey;
    if (!key) return;
    const ids = key.split(',').map(Number).filter((n) => n > 0);
    if (ids.length > 0) {
      void tasksStore.refreshAll(ids).catch(() => undefined);
    }
  });

  const compactCards = $derived.by<CompactCardEntry[]>(() => {
    const out: CompactCardEntry[] = [];
    for (const proj of visibleProjects) {
      const bots = workspaceStore.botsByProject(proj.id, false);
      if (bots.length === 0) {
        out.push({ key: `proj-${proj.id}-empty`, proj, leadBot: null, subBots: [] });
        continue;
      }
      const directors = bots
        .filter((b) => isProjectDirectorBot(proj, b))
        .sort(
          (a, b) =>
            (proj.managerBotId === a.id ? 0 : 1) - (proj.managerBotId === b.id ? 0 : 1) ||
            a.sortOrder - b.sortOrder ||
            a.id - b.id,
        );
      const foremen = bots
        .filter((b) => isForemanBot(proj, b))
        .sort((a, b) => a.sortOrder - b.sortOrder || a.id - b.id);
      const primaryLead = directors[0] ?? foremen[0] ?? bots[0]!;
      const tierOf = (b: BotItem): number =>
        isProjectDirectorBot(proj, b) ? 0 : isForemanBot(proj, b) ? 1 : 2;
      const subBots = bots
        .filter((b) => b.id !== primaryLead.id)
        .sort((a, b) => tierOf(a) - tierOf(b) || a.sortOrder - b.sortOrder || a.id - b.id);
      out.push({
        key: `proj-${proj.id}-lead-${primaryLead.id}`,
        proj,
        leadBot: primaryLead,
        subBots,
      });
    }
    return out;
  });

  const todayTokens = $derived.by(() => {
    let total = 0;
    for (const rec of acctUsageStore.usageRecords) {
      total += (rec.inputTokens ?? 0) + (rec.outputTokens ?? 0);
    }
    return total;
  });

  const greetingText = $derived.by(() => {
    if (focusedProject) {
      return isEn() ? `${focusedProject.name} · Progress` : `${focusedProject.name} · 项目进展`;
    }
    const hour = new Date().getHours();
    if (isEn()) {
      const prefix = hour < 12 ? 'Good morning' : hour < 18 ? 'Good afternoon' : 'Good evening';
      return pendingTodoCount > 0
        ? `${prefix}, ${pendingTodoCount} item${pendingTodoCount > 1 ? 's' : ''} waiting`
        : `${prefix}, all caught up`;
    }
    const prefix = hour < 12 ? '早上好' : hour < 18 ? '下午好' : '晚上好';
    return pendingTodoCount > 0
      ? `${prefix}，有 ${pendingTodoCount} 件事等你处理`
      : `${prefix}，现在没有等你的事`;
  });

  const dateLabel = $derived.by(() => {
    const d = new Date();
    if (isEn()) {
      return d.toLocaleDateString('en-US', { month: 'short', day: 'numeric', weekday: 'long' });
    }
    const weekdays = ['星期日', '星期一', '星期二', '星期三', '星期四', '星期五', '星期六'];
    return `${d.getMonth() + 1}月${d.getDate()}日 ${weekdays[d.getDay()] ?? ''}`;
  });

  function handleOpenBotConv(projId: number, bot: BotItem): void {
    if (onOpenBotConv) {
      onOpenBotConv(projId, bot);
      return;
    }
    const convId = chatStore.resolveDirectConvId(bot.id, projId, bot.dmConvId, bot.name);
    routerStore.projId = projId;
    routerStore.selectedBotId = bot.id;
    routerStore.convId = convId;
    routerStore.navigate('chat');
    void chatStore.loadHistory(convId).catch(() => undefined);
  }

  function handleOpenProject(projId: number): void {
    if (onOpenProject) {
      onOpenProject(projId);
      return;
    }
    routerStore.projId = projId;
    routerStore.homeScopeAll = false;
    routerStore.navigate('home');
  }

  function handleCreateProject(): void {
    if (onCreateProject) onCreateProject();
    else routerStore.projectModalMode = 'create';
  }

  function handleCreateBot(pid?: number): void {
    if (onCreateBot) onCreateBot(pid);
    else {
      if (pid) routerStore.projId = pid;
      routerStore.botModalMode = 'create';
      routerStore.botModalTargetId = null;
    }
  }
</script>

<section bind:this={homeScrollEl} class="bf-home" aria-label={t('全部项目总览')} data-testid="home-pane">
  <PullRefreshIndicator phase={pullPhase} pullPx={pullPx} testId="home-pull-refresh-indicator" />
  <header class="bf-home-hero">
    <div>
      <div class="bf-date-caption">{dateLabel}</div>
      <h1 class="bf-greeting-title">{greetingText}</h1>
    </div>

    <div class="bf-kpi-row">
      <div class="bf-kpi-card">
        <div class="bf-kpi-top">
          <UiIcon name="folder" size={14} />
          <span>{focusedProject ? t('当前项目') : t('项目在做')}</span>
        </div>
        <div class="bf-kpi-value">{visibleProjects.length}</div>
      </div>
      <div class="bf-kpi-card">
        <div class="bf-kpi-top">
          <UiIcon name="bot" size={14} />
          <span>{t('Bot 在忙')}</span>
        </div>
        <div class="bf-kpi-value">
          {busyBotCount}<span class="bf-kpi-sub">/{scopedBots.length}</span>
        </div>
      </div>
      <div class="bf-kpi-card">
        <div class="bf-kpi-top">
          <UiIcon name="activity" size={14} />
          <span>{t('今天 Token')}</span>
        </div>
        <div class="bf-kpi-value">{todayTokens > 0 ? todayTokens.toLocaleString() : '0'}</div>
      </div>
    </div>
  </header>

  <div class="bf-section-header">
    <div class="bf-sec-left">
      <span class="bf-section-title">{focusedProject ? t('本项目状态') : t('项目总进展')}</span>
      <span class="bf-section-subtitle">
        {#if focusedProject}
          · {t('当前项目进度与成员')}
        {:else}
          · {isEn()
            ? `${activeProjects.length} active${archivedCount > 0 ? ` · ${archivedCount} archived` : ''}`
            : `${activeProjects.length} 个进行中${archivedCount > 0 ? ` · ${archivedCount} 个已归档` : ''}`}
        {/if}
      </span>
    </div>
    <div class="bf-head-actions">
      <div
        class="bf-mode-seg"
        role="tablist"
        aria-label={t('主页视图模式')}
        data-testid="home-view-mode-toggle"
      >
        <button
          type="button"
          role="tab"
          class="bf-mode-seg-btn"
          class:is-active={homeViewMode === 'compact'}
          aria-selected={homeViewMode === 'compact'}
          data-testid="home-mode-compact-btn"
          onclick={() => setHomeViewMode('compact')}
        >
          <UiIcon name="grid" size={13} />
          <span>{t('精简模式')}</span>
        </button>
        <button
          type="button"
          role="tab"
          class="bf-mode-seg-btn"
          class:is-active={homeViewMode === 'detailed'}
          aria-selected={homeViewMode === 'detailed'}
          data-testid="home-mode-detailed-btn"
          onclick={() => setHomeViewMode('detailed')}
        >
          <UiIcon name="list" size={13} />
          <span>{t('详细模式')}</span>
        </button>
      </div>

      {#if focusedProject && onViewAllProjects}
        <button
          type="button"
          class="bf-new-proj-btn"
          data-testid="home-view-all-btn"
          onclick={onViewAllProjects}
        >
          <UiIcon name="home" size={14} />
          <span>{t('查看全部项目')} ({activeProjects.length})</span>
        </button>
      {/if}
      {#if !unpairedControlOnly}
        <button
          type="button"
          class="bf-new-proj-btn"
          data-testid="home-new-project-btn"
          onclick={handleCreateProject}
        >
          <UiIcon name="plus" size={14} />
          <span>{t('新建项目')}</span>
        </button>
      {/if}
    </div>
  </div>

  {#if visibleProjects.length === 0}
    {#if unpairedControlOnly}
      <div class="bf-empty-card bf-empty-card-control" data-testid="home-control-only-empty">
        <img src={appIconUrl} alt="BotFlow" class="bf-empty-mascot" />
        <div class="bf-empty-title">
          {isEn() ? 'Not connected to your primary computer yet' : '尚未连接主电脑'}
        </div>
        <div class="bf-empty-sub">
          {isEn()
            ? 'Connect to BotFlow on your primary desktop computer to sync your projects, Bot teams, and live chats.'
            : '连接同一局域网下的 BotFlow 主电脑后，您的项目、Bot 团队与会话将自动同步到这里。'}
        </div>
        {#if onOpenPairGuide}
          <div class="bf-empty-actions">
            <button
              type="button"
              class="bf-primary-btn"
              data-testid="home-control-only-connect-btn"
              onclick={() => onOpenPairGuide?.()}
            >
              {isEn() ? 'Connect Primary Computer' : '连接主电脑'}
            </button>
          </div>
        {/if}
      </div>
    {:else}
      <div class="bf-empty-card" data-testid="home-empty-card">
        <div class="bf-empty-title">
          {controlOnly
            ? isEn()
              ? 'No projects yet — create your first project'
              : '还没有项目，先创建一个项目'
            : t('还没有项目，先创建一个项目或导入旧版 BotFlow 数据')}
        </div>
        <div class="bf-empty-sub">
          {controlOnly
            ? isEn()
              ? 'Create a project to add Bot teams, assign tasks, and collaborate with your primary computer.'
              : '创建项目后即可添加专属 Bot 团队、分配任务并与主电脑实时协作。'
            : t('创建项目后即可添加专属 Bot 团队、分配任务、开启内嵌终端与浏览器。')}
        </div>
        <div class="bf-empty-actions">
          <button
            type="button"
            class="bf-primary-btn"
            data-testid="home-create-first-project-btn"
            onclick={handleCreateProject}
          >
            {t('+ 新建第一个项目')}
          </button>
          {#if !controlOnly}
            <button
              type="button"
              class="bf-ghost-btn"
              data-testid="home-import-legacy-btn"
              onclick={() => (onOpenImport ? onOpenImport() : routerStore.openSettings('data'))}
            >
              {t('导入旧版数据')}
            </button>
          {/if}
        </div>
      </div>
    {/if}
  {:else if homeViewMode === 'compact'}
    <div class="bf-compact-grid" data-testid="home-compact-grid">
      {#each compactCards as entry (entry.key)}
        <HomeCompactCard
          proj={entry.proj}
          leadBot={entry.leadBot}
          subBots={entry.subBots}
          onOpenBotConv={handleOpenBotConv}
          onCreateBot={(pid) => handleCreateBot(pid)}
        />
      {/each}
    </div>
  {:else}
    <div class="bf-projects-stack">
      {#each visibleProjects as proj (proj.id)}
        <HomeProjectCard
          {proj}
          onOpenProject={handleOpenProject}
          onOpenBotConv={handleOpenBotConv}
          onEditProject={() =>
            onEditProject
              ? onEditProject(proj.id)
              : ((routerStore.projId = proj.id), (routerStore.projectModalMode = 'edit'))}
          onCreateBot={() => handleCreateBot(proj.id)}
        />
      {/each}
    </div>
  {/if}
</section>

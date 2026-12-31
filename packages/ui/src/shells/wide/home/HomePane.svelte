<script lang="ts">
  import './home_pane.css';
  import { runManualBotListRefresh } from '../../../app/app_lifecycle';
  import { isBotBusy } from '../../../lib/bot_status';
  import { isEn, t } from '../../../lib/i18n/index.svelte';
  import { getCoreEndpoints, isControlOnlyHost } from '../../../app/host_platform_adapter';
  import { chatStore } from '../../../bindings/chat.svelte';
  import { connStore } from '../../../bindings/conn.svelte';
  import { prefsStore } from '../../../bindings/prefs.svelte';
  import { projectGroupsStore, type ProjectGroupLeadEntry } from '../../../bindings/project_groups.svelte';
  import { routerStore } from '../../../bindings/router.svelte';
  import { tasksStore } from '../../../bindings/tasks.svelte';
  import { todosStore } from '../../../bindings/todos.svelte';
  import { workspaceStore, type BotItem, type ProjectItem } from '../../../bindings/workspace.svelte';
  import {
    attachTouchPullRefresh,
    ProjectGroupBar,
    ProjectGroupManagerSheet,
    PullRefreshIndicator,
    UiIcon,
    type PullRefreshPhase,
  } from '../../../components/common';
  import HomeCompactCard from './HomeCompactCard.svelte';
  import HomeEmptyState from './HomeEmptyState.svelte';
  import HomeProjectCard from './HomeProjectCard.svelte';
  import {
    buildCompactCardEntries,
    computeTodayTokens,
    formatHomeDateLabel,
    formatHomeGreeting,
    HOME_MODE_PREFIX,
    type HomeViewMode,
  } from './home_pane_helpers';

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

  let { scopeProjId, onOpenBotConv, onOpenProject, onViewAllProjects, onCreateProject, onEditProject, onCreateBot, onOpenImport, onOpenPairGuide }: Props = $props();
  let homeScrollEl = $state<HTMLElement | null>(null);
  let pullPhase = $state<PullRefreshPhase>('idle');
  let pullPx = $state(0);
  let groupMgrOpen = $state(false);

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
      if (resolvedScopeId > 0) tasksStore.flushDirtyProjectIfNeeded(resolvedScopeId);
      return;
    }
    const key = activeProjIdsKey;
    if (!key) return;
    const ids = key.split(',').map(Number).filter((n) => n > 0);
    if (ids.length > 0) void tasksStore.refreshAll(ids).catch(() => undefined);
  });

  const compactCards = $derived(buildCompactCardEntries(visibleProjects));
  const compactByProjId = $derived(new Map(compactCards.map((c) => [c.proj.id, c])));
  const compactPartition = $derived(
    focusedProject ? { grouped: [], ungrouped: compactCards } : projectGroupsStore.partition(compactCards, (e) => e.proj.id),
  );
  const detailedPartition = $derived(
    focusedProject ? { grouped: [], ungrouped: visibleProjects } : projectGroupsStore.partition(visibleProjects, (p) => p.id),
  );
  const todayTokens = $derived(computeTodayTokens());
  const greetingText = $derived(formatHomeGreeting(focusedProject, pendingTodoCount));
  const dateLabel = $derived(formatHomeDateLabel());

  function toLeadEntries(projects: readonly ProjectItem[]): ProjectGroupLeadEntry[] {
    return projects.map((proj) => {
      const leadBot = compactByProjId.get(proj.id)?.leadBot ?? null;
      return { proj, leadBot, busy: Boolean(leadBot && isBotBusy(leadBot)) };
    });
  }

  function openGroupManager(): void {
    groupMgrOpen = true;
  }

  function handleOpenBotConv(projId: number, bot: BotItem): void {
    if (onOpenBotConv) return void onOpenBotConv(projId, bot);
    const convId = chatStore.resolveDirectConvId(bot.id, projId, bot.dmConvId, bot.name);
    routerStore.projId = projId;
    routerStore.selectedBotId = bot.id;
    routerStore.convId = convId;
    routerStore.navigate('chat');
    void chatStore.loadHistory(convId).catch(() => undefined);
  }

  function handleOpenProject(projId: number): void {
    if (onOpenProject) return void onOpenProject(projId);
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

{#snippet compactGrid(list: readonly (typeof compactCards)[number][])}
  <div class="bf-compact-grid" data-testid="home-compact-grid">
    {#each list as entry (entry.key)}
      <HomeCompactCard proj={entry.proj} leadBot={entry.leadBot} subBots={entry.subBots} onOpenBotConv={handleOpenBotConv} onCreateBot={(pid) => handleCreateBot(pid)} />
    {/each}
  </div>
{/snippet}

{#snippet detailedStack(list: readonly ProjectItem[])}
  <div class="bf-projects-stack">
    {#each list as proj (proj.id)}
      <HomeProjectCard {proj} onOpenProject={handleOpenProject} onOpenBotConv={handleOpenBotConv} onEditProject={() => (onEditProject ? onEditProject(proj.id) : ((routerStore.projId = proj.id), (routerStore.projectModalMode = 'edit')))} onCreateBot={() => handleCreateBot(proj.id)} />
    {/each}
  </div>
{/snippet}

<section bind:this={homeScrollEl} class="bf-home" aria-label={t('全部项目总览')} data-testid="home-pane">
  <PullRefreshIndicator phase={pullPhase} pullPx={pullPx} testId="home-pull-refresh-indicator" />
  <header class="bf-home-hero">
    <div>
      <div class="bf-date-caption">{dateLabel}</div>
      <h1 class="bf-greeting-title">{greetingText}</h1>
    </div>

    <div class="bf-kpi-row" data-testid="home-kpi-strip">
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
      <div class="bf-mode-seg" role="tablist" aria-label={t('主页视图模式')} data-testid="home-view-mode-toggle">
        <button type="button" role="tab" class="bf-mode-seg-btn" class:is-active={homeViewMode === 'compact'} aria-selected={homeViewMode === 'compact'} data-testid="home-mode-compact-btn" onclick={() => setHomeViewMode('compact')}>
          <UiIcon name="grid" size={13} /><span>{t('精简模式')}</span>
        </button>
        <button type="button" role="tab" class="bf-mode-seg-btn" class:is-active={homeViewMode === 'detailed'} aria-selected={homeViewMode === 'detailed'} data-testid="home-mode-detailed-btn" onclick={() => setHomeViewMode('detailed')}>
          <UiIcon name="list" size={13} /><span>{t('详细模式')}</span>
        </button>
      </div>
      {#if focusedProject && onViewAllProjects}
        <button type="button" class="bf-new-proj-btn" data-testid="home-view-all-btn" onclick={onViewAllProjects}>
          <UiIcon name="home" size={14} /><span>{t('查看全部项目')} ({activeProjects.length})</span>
        </button>
      {/if}
      {#if !focusedProject && visibleProjects.length > 0}
        <button type="button" class="bf-new-proj-btn" data-testid="home-groups-btn" onclick={openGroupManager}>
          <UiIcon name="folder" size={14} /><span>{t('分组')}</span>
        </button>
      {/if}
      {#if !unpairedControlOnly}
        <button type="button" class="bf-new-proj-btn" data-testid="home-new-project-btn" onclick={handleCreateProject}>
          <UiIcon name="plus" size={14} /><span>{t('新建项目')}</span>
        </button>
      {/if}
    </div>
  </div>

  {#if visibleProjects.length === 0}
    <HomeEmptyState {controlOnly} {unpairedControlOnly} onCreateProject={handleCreateProject} onOpenImport={() => (onOpenImport ? onOpenImport() : routerStore.openSettings('data'))} {onOpenPairGuide} />
  {:else if homeViewMode === 'compact'}
    {#if compactPartition.grouped.length === 0}
      {@render compactGrid(compactCards)}
    {:else}
      <div class="bf-home-groups-stack" data-testid="home-groups-stack">
        {#each compactPartition.grouped as grpEntry (grpEntry.group.id)}
          <ProjectGroupBar group={grpEntry.group} entries={grpEntry.items.map((e) => ({ proj: e.proj, leadBot: e.leadBot, busy: Boolean(e.leadBot && isBotBusy(e.leadBot)) }))} onToggle={(id) => projectGroupsStore.toggleCollapsed(id)} onClickLeadBot={(p, b) => (b ? handleOpenBotConv(p.id, b) : handleOpenProject(p.id))}>
            {@render compactGrid(grpEntry.items)}
          </ProjectGroupBar>
        {/each}
        {#if compactPartition.ungrouped.length > 0}{@render compactGrid(compactPartition.ungrouped)}{/if}
      </div>
    {/if}
  {:else if detailedPartition.grouped.length === 0}
    {@render detailedStack(visibleProjects)}
  {:else}
    <div class="bf-home-groups-stack" data-testid="home-groups-stack">
      {#each detailedPartition.grouped as grpEntry (grpEntry.group.id)}
        <ProjectGroupBar group={grpEntry.group} entries={toLeadEntries(grpEntry.items)} onToggle={(id) => projectGroupsStore.toggleCollapsed(id)} onClickLeadBot={(p, b) => (b ? handleOpenBotConv(p.id, b) : handleOpenProject(p.id))}>
          {@render detailedStack(grpEntry.items)}
        </ProjectGroupBar>
      {/each}
      {#if detailedPartition.ungrouped.length > 0}{@render detailedStack(detailedPartition.ungrouped)}{/if}
    </div>
  {/if}
</section>

<ProjectGroupManagerSheet open={groupMgrOpen} projects={activeProjects} onClose={() => (groupMgrOpen = false)} />

<style>
  .bf-mode-seg-btn { min-height: 26px; }
</style>

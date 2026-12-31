<script module lang="ts">
  export const SECONDARY_PANE_IDLE_UNMOUNT_MS = 45_000;
  export const MAX_WARM_SECONDARY_PANES = 1;
</script>

<script lang="ts">
  import { untrack } from 'svelte';
  import { SvelteSet } from 'svelte/reactivity';
  import { t } from '../../lib/i18n/index.svelte';
  import { hostBridge } from '../../app/host_platform_adapter';
  import { prefsStore, type RailSide } from '../../bindings/prefs.svelte';
  import { routerStore, type SettingsTab, type WorkbenchTab } from '../../bindings/router.svelte';
  import type { AppShellState } from '../../app/app_viewport_hooks';
  import { ChatPane } from '../../components/chat';
  import { ErrorFallback } from '../../components/common';
  import { TitleBar } from '../../components/common';
  import { FilesPane } from '../../components/workbench';
  import { TasksPane } from '../../components/workbench';
  import { ToolsPluginsPane } from '../../components/workbench';
  import { WorkbenchPane } from '../../components/workbench';
  import { PluginFramePane } from '../../components/settings';
  import { UsagePane } from '../../components/settings';
  import HomePane from './home/HomePane.svelte';
  import ActivityRail from './sidebar/ActivityRail.svelte';
  import BotSidebar from './sidebar/BotSidebar.svelte';

  interface Props {
    shell: AppShellState;
    railSide?: RailSide;
    onToggleSidebar: () => void;
    onToggleWorkbench: () => void;
    onOpenWorkbenchTab: (tab: WorkbenchTab) => void;
    onCreateDirect: () => void;
    onOpenSettings: (tab?: SettingsTab) => void;
  }

  let {
    shell,
    railSide = prefsStore.railSide,
    onToggleSidebar,
    onToggleWorkbench,
    onOpenWorkbenchTab,
    onCreateDirect,
    onOpenSettings,
  }: Props = $props();

  const SECONDARY_PANES = new Set<string>(['tasks', 'tools', 'usage', 'files']);
  const seenPrimaryPanes = new Set<string>(
    routerStore.activePane === 'home' || routerStore.activePane === 'chat' ? [routerStore.activePane] : [],
  );
  const visitedPrimary = $derived.by(() => {
    const p = routerStore.activePane;
    if (p === 'home' || p === 'chat') seenPrimaryPanes.add(p);
    return new Set(seenPrimaryPanes);
  });
  const warmSecondary = new SvelteSet<string>(
    SECONDARY_PANES.has(routerStore.activePane) ? [routerStore.activePane] : [],
  );
  const lastHiddenAt = new Map<string, number>();
  const idleUnmountTimers = new Map<string, ReturnType<typeof setTimeout>>();
  let prevSecondaryPane: string | null = SECONDARY_PANES.has(routerStore.activePane) ? routerStore.activePane : null;

  function clearSecondaryTimer(pane: string): void {
    const timer = idleUnmountTimers.get(pane);
    if (timer !== undefined) {
      clearTimeout(timer);
      idleUnmountTimers.delete(pane);
    }
  }

  function evictSecondaryPane(pane: string): void {
    clearSecondaryTimer(pane);
    lastHiddenAt.delete(pane);
    warmSecondary.delete(pane);
  }

  function enforceWarmSecondaryCap(activePane: string): void {
    const hidden = Array.from(warmSecondary).filter((p) => p !== activePane);
    if (hidden.length <= MAX_WARM_SECONDARY_PANES) return;
    hidden.sort((a, b) => (lastHiddenAt.get(a) ?? 0) - (lastHiddenAt.get(b) ?? 0));
    const overflow = hidden.length - MAX_WARM_SECONDARY_PANES;
    for (let i = 0; i < overflow; i += 1) {
      const victim = hidden[i];
      if (victim) evictSecondaryPane(victim);
    }
  }

  function scheduleSecondaryIdleUnmount(pane: string): void {
    clearSecondaryTimer(pane);
    idleUnmountTimers.set(
      pane,
      setTimeout(() => {
        idleUnmountTimers.delete(pane);
        if (routerStore.activePane !== pane) evictSecondaryPane(pane);
      }, SECONDARY_PANE_IDLE_UNMOUNT_MS),
    );
  }

  $effect(() => {
    const cur = routerStore.activePane;
    untrack(() => {
      if (prevSecondaryPane && prevSecondaryPane !== cur) {
        lastHiddenAt.set(prevSecondaryPane, Date.now());
        warmSecondary.add(prevSecondaryPane);
        scheduleSecondaryIdleUnmount(prevSecondaryPane);
      }
      if (SECONDARY_PANES.has(cur)) {
        clearSecondaryTimer(cur);
        lastHiddenAt.delete(cur);
        warmSecondary.add(cur);
        prevSecondaryPane = cur;
      } else {
        prevSecondaryPane = null;
      }
      enforceWarmSecondaryCap(cur);
    });
  });

  $effect(() => () => {
    for (const timer of idleUnmountTimers.values()) clearTimeout(timer);
    idleUnmountTimers.clear();
  });

  const homeVisited = $derived(visitedPrimary.has('home'));
  const chatVisited = $derived(visitedPrimary.has('chat'));
  const filesVisited = $derived(routerStore.activePane === 'files' || warmSecondary.has('files'));
  const tasksVisited = $derived(routerStore.activePane === 'tasks' || warmSecondary.has('tasks'));
  const toolsVisited = $derived(routerStore.activePane === 'tools' || warmSecondary.has('tools'));
  const usageVisited = $derived(routerStore.activePane === 'usage' || warmSecondary.has('usage'));

  function handleQuit(): void {
    void Promise.resolve(hostBridge.windowChromeAction('quit')).catch(() =>
      void hostBridge.windowChromeAction('close'),
    );
  }
</script>

<TitleBar
  title={routerStore.activePane === 'home' && routerStore.homeScopeAll ? t('全部项目') : undefined}
  sidebarOpen={routerStore.activePane === 'chat' && shell.sidebarOpen}
  showSidebarToggle={routerStore.activePane === 'chat'}
  workbenchOpen={routerStore.workbenchOpen}
  showWorkbenchToggle={routerStore.activePane !== 'home' && routerStore.activePane !== 'plugin'}
  {onToggleSidebar}
  {onToggleWorkbench}
  {onOpenWorkbenchTab}
  onOpenPairGuide={() => routerStore.openPairGuide()}
/>

<div class="bf-workspace" data-rail-side={railSide}>
  <ActivityRail
    activeSection={routerStore.activePane}
    activeProjId={shell.activeProjId}
    homeProjScope={routerStore.homeScopeAll ? null : shell.activeProjId}
    activePluginId={routerStore.activePluginId}
    {railSide}
    companionEnabled={prefsStore.showCompanion}
    onSelectHome={shell.selectAllProjects}
    onSelectProjectHome={(pid) => shell.selectProject(pid)}
    onSelectSection={(sec) => {
      if (sec === 'tasks') routerStore.openSchedules();
      else routerStore.navigate(sec);
    }}
    onSelectPlugin={(pid) => {
      routerStore.activePluginId = pid;
      routerStore.navigate('plugin');
    }}
    onOpenAccount={shell.openAccountModal}
    {onOpenSettings}
    onToggleCompanion={(next) => prefsStore.setShowCompanion(next)}
    onQuit={handleQuit}
  />

  {#if chatVisited}
    <div
      class="bf-pane-slot-side"
      class:bf-pane-hidden={routerStore.activePane !== 'chat' || !shell.sidebarOpen}
      aria-hidden={routerStore.activePane !== 'chat' || !shell.sidebarOpen ? 'true' : undefined}
    >
      <svelte:boundary>
        <BotSidebar
          activeProjId={shell.activeProjId}
          activeConvId={shell.activeConvId}
          isAllProjects={false}
          onSelectProject={shell.selectProject}
          onSelectAllProjects={shell.selectAllProjects}
          onSelectBotConv={shell.selectBotConv}
          onSelectConv={shell.selectConv}
          onCreateProject={shell.openCreateProj}
          onEditProject={shell.openEditProj}
          onCreateBot={shell.openCreateBot}
          onEditBot={shell.openEditBot}
          onCreateGroup={shell.openCreateGroup}
          onToggleNotifications={() => shell.setNotifOpen(!shell.notifOpen)}
        />
        {#snippet failed(err, reset)}
          <div class="bf-side-fallback">
            <ErrorFallback panelName="侧边栏" error={err} onReset={reset} />
          </div>
        {/snippet}
      </svelte:boundary>
    </div>
  {/if}

  <main class="bf-main">
    <svelte:boundary>
      {#if chatVisited}
        <div
          class="bf-pane-slot"
          class:bf-pane-hidden={routerStore.activePane !== 'chat'}
          aria-hidden={routerStore.activePane !== 'chat' ? 'true' : undefined}
        >
          <ChatPane
            paneVisible={routerStore.activePane === 'chat'}
            {onCreateDirect}
            onCreateGroup={() => shell.openCreateGroup()}
            onOpenAccountSettings={() => shell.openSettings('accounts')}
            {onToggleWorkbench}
            {onOpenWorkbenchTab}
          />
        </div>
      {/if}
      {#if homeVisited}
        <div
          class="bf-pane-slot"
          class:bf-pane-hidden={routerStore.activePane !== 'home'}
          aria-hidden={routerStore.activePane !== 'home' ? 'true' : undefined}
        >
          <HomePane
            scopeProjId={routerStore.homeScopeAll ? null : shell.activeProjId}
            onOpenBotConv={shell.selectBotConv}
            onOpenProject={shell.selectProject}
            onViewAllProjects={shell.selectAllProjects}
            onCreateProject={shell.openCreateProj}
            onEditProject={shell.openEditProjById}
            onCreateBot={shell.openCreateBot}
            onOpenImport={() => shell.openSettings('data')}
            onOpenPairGuide={() => routerStore.openPairGuide()}
          />
        </div>
      {/if}
      {#if tasksVisited}
        <div
          class="bf-pane-slot"
          class:bf-pane-hidden={routerStore.activePane !== 'tasks'}
          aria-hidden={routerStore.activePane !== 'tasks' ? 'true' : undefined}
        >
          <TasksPane
            paneVisible={routerStore.activePane === 'tasks'}
            showApprovalsCenter={routerStore.tasksViewMode === 'approvals'}
          />
        </div>
      {/if}
      {#if toolsVisited}
        <div
          class="bf-pane-slot"
          class:bf-pane-hidden={routerStore.activePane !== 'tools'}
          aria-hidden={routerStore.activePane !== 'tools' ? 'true' : undefined}
        >
          <ToolsPluginsPane />
        </div>
      {/if}
      {#if usageVisited}
        <div
          class="bf-pane-slot"
          class:bf-pane-hidden={routerStore.activePane !== 'usage'}
          aria-hidden={routerStore.activePane !== 'usage' ? 'true' : undefined}
        >
          <UsagePane paneVisible={routerStore.activePane === 'usage'} />
        </div>
      {/if}
      {#if filesVisited}
        <div
          class="bf-pane-slot"
          class:bf-pane-hidden={routerStore.activePane !== 'files'}
          aria-hidden={routerStore.activePane !== 'files' ? 'true' : undefined}
        >
          <FilesPane paneVisible={routerStore.activePane === 'files'} />
        </div>
      {/if}
      {#if routerStore.activePane === 'plugin'}
        <PluginFramePane />
      {/if}
      {#snippet failed(err, reset)}
        <ErrorFallback panelName="主工作区" error={err} onReset={reset} />
      {/snippet}
    </svelte:boundary>
  </main>

  {#if routerStore.activePane !== 'plugin' && routerStore.workbenchOpen}
    <div
      class="bf-pane-slot-side"
      class:bf-pane-hidden={routerStore.activePane === 'home'}
      aria-hidden={routerStore.activePane === 'home' ? 'true' : undefined}
    >
      <svelte:boundary>
        <WorkbenchPane />
        {#snippet failed(err, reset)}
          <div class="bf-wb-fallback">
            <ErrorFallback panelName="右侧工作台" error={err} onReset={reset} />
          </div>
        {/snippet}
      </svelte:boundary>
    </div>
  {/if}
</div>

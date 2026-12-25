<script lang="ts">
  import { onMount } from 'svelte';
  import {
    createAppCoreCoordinator,
    initDesktopStores,
    mountAppLifecycle,
  } from './app-lifecycle';
  import { dismissBootSplash } from './lib/boot-splash';
  import { t } from './lib/i18n/index.svelte';
  import { startMemWatchdog } from './lib/mem-watchdog';
  import {
    getViewportWidth,
    openWorkbenchWithMutualYield,
    resolveResponsivePaneState,
    toggleSidebarWithMutualYield,
    toggleWorkbenchWithMutualYield,
  } from './lib/layout-responsive';
  import {
    getCoreEndpoints,
    hostBridge,
    isControlOnlyHost,
    type NativePairResult,
  } from './rpc/host_bridge';
  import { catalogStore } from './stores/catalog.svelte';
  import { chatStore } from './stores/chat.svelte';
  import { controlPrimaryRedirector } from './stores/control_primary_redirector.svelte';
  import { prefsStore } from './stores/prefs.svelte';
  import { routerStore, type WorkbenchTab } from './stores/router.svelte';
  import { workspaceStore } from './stores/workspace.svelte';
  import AppModals from './view/AppModals.svelte';
  import ControlOnlyPairModal from './view/modals/ControlOnlyPairModal.svelte';
  import { answerPendingTodo, openOrCreateBotConv } from './view/app-actions';
  import { createAppShellState } from './view/app-state.svelte';
  import ChatPane from './view/chat/ChatPane.svelte';
  import ErrorFallback from './view/common/ErrorFallback.svelte';
  import FontSizeShortcuts from './view/common/FontSizeShortcuts.svelte';
  import TitleBar from './view/common/TitleBar.svelte';
  import VirtualCompanion from './view/common/VirtualCompanion.svelte';
  import FilesPane from './view/files/FilesPane.svelte';
  import HomePane from './view/home/HomePane.svelte';
  import PluginFramePane from './view/plugins/PluginFramePane.svelte';
  import ActivityRail from './view/sidebar/ActivityRail.svelte';
  import BotSidebar from './view/sidebar/BotSidebar.svelte';
  import TasksPane from './view/tasks/TasksPane.svelte';
  import ToolsPluginsPane from './view/tools/ToolsPluginsPane.svelte';
  import UsagePane from './view/usage/UsagePane.svelte';
  import WorkbenchPane from './view/workbench/WorkbenchPane.svelte';

  const shell = createAppShellState();

  let appEl: HTMLDivElement | undefined = $state();
  let lastSyncedProjId = 0;
  let liveCatalogRetryCount = $state(0);
  let windowHidden = $state(typeof document !== 'undefined' ? document.hidden : false);
  let homeVisited = $state(routerStore.activePane === 'home');
  let chatVisited = $state(routerStore.activePane === 'chat');
  let filesVisited = $state(routerStore.activePane === 'files');
  let tasksVisited = $state(routerStore.activePane === 'tasks');
  let toolsVisited = $state(routerStore.activePane === 'tools');
  let usageVisited = $state(routerStore.activePane === 'usage');

  const coordinator = createAppCoreCoordinator({
    onSyncedProject: (projId) => {
      lastSyncedProjId = projId;
    },
  });

  $effect(() => {
    const pane = routerStore.activePane;
    if (pane === 'home') homeVisited = true;
    else if (pane === 'chat') chatVisited = true;
    else if (pane === 'files') filesVisited = true;
    else if (pane === 'tasks') tasksVisited = true;
    else if (pane === 'tools') toolsVisited = true;
    else if (pane === 'usage') usageVisited = true;
  });

  function handlePairSuccess(res: NativePairResult): void {
    routerStore.closePairGuide();
    if (res?.apiBaseUrl && res?.authToken) {
      const wsUrl =
        res.wsUrl ||
        `${res.apiBaseUrl.replace(/^http/i, 'ws').replace(/\/+$/, '')}/ws`;
      void controlPrimaryRedirector.switchControlHostEndpoint(
        {
          apiBaseUrl: res.apiBaseUrl,
          wsUrl,
          authToken: res.authToken,
          primaryDeviceId: res.primaryDeviceId,
          primaryDeviceName: res.primaryDeviceName,
          spkiFingerprint: res.spkiFingerprint,
        },
        { source: 'manual_pair' },
      );
      return;
    }
    coordinator.startCoreConnections();
  }

  $effect(() => {
    dismissBootSplash();
  });

  function applyPaneState(next: { sidebarOpen: boolean; workbenchOpen: boolean }): void {
    if (next.workbenchOpen !== routerStore.workbenchOpen) {
      routerStore.workbenchOpen = next.workbenchOpen;
    }
    if (next.sidebarOpen !== prefsStore.sidebarOpen) {
      prefsStore.setSidebarOpen(next.sidebarOpen);
    }
  }

  function applyResponsiveWidth(width: number): void {
    applyPaneState(
      resolveResponsivePaneState(width, {
        sidebarOpen: prefsStore.sidebarOpen,
        workbenchOpen: routerStore.workbenchOpen,
      }),
    );
  }

  function handleToggleSidebar(): void {
    applyPaneState(
      toggleSidebarWithMutualYield(getViewportWidth(appEl), {
        sidebarOpen: prefsStore.sidebarOpen,
        workbenchOpen: routerStore.workbenchOpen,
      }),
    );
  }

  function handleToggleWorkbench(): void {
    applyPaneState(
      toggleWorkbenchWithMutualYield(getViewportWidth(appEl), {
        sidebarOpen: prefsStore.sidebarOpen,
        workbenchOpen: routerStore.workbenchOpen,
      }),
    );
  }

  function handleOpenWorkbenchTab(tab: WorkbenchTab): void {
    applyPaneState(
      openWorkbenchWithMutualYield(getViewportWidth(appEl), {
        sidebarOpen: prefsStore.sidebarOpen,
        workbenchOpen: routerStore.workbenchOpen,
      }),
    );
    routerStore.openWorkbenchTab(tab);
  }

  function handleCreateDirect(): void {
    const pid = shell.activeProjId;
    if (!pid) {
      shell.openCreateProj();
      return;
    }
    const proj = workspaceStore.getProject(pid);
    const bots = workspaceStore.botsByProject(pid, true);
    const primaryBot =
      (proj?.managerBotId ? bots.find((b) => b.id === proj.managerBotId) : undefined) ?? bots[0];
    if (!primaryBot) {
      shell.openCreateBot(pid);
      return;
    }
    void openOrCreateBotConv(pid, primaryBot).then((convId) => {
      routerStore.projId = pid;
      routerStore.selectedBotId = primaryBot.id;
      routerStore.homeScopeAll = false;
      routerStore.convId = convId;
      routerStore.navigate('chat');
      void chatStore.loadHistory(convId).catch(() => undefined);
    });
  }

  $effect(() => {
    const pid = routerStore.projId;
    if (pid > 0 && pid !== lastSyncedProjId && workspaceStore.projects.length > 0) {
      lastSyncedProjId = pid;
      void coordinator.syncProjectData(pid);
    }
  });

  $effect(() => {
    const projects = workspaceStore.projects;
    if (projects.length === 0) return;
    const currentValid =
      routerStore.projId > 0 && Boolean(workspaceStore.getProject(routerStore.projId));
    if (!currentValid) {
      const fallbackProj = projects.find((p) => !p.archived) ?? projects[0];
      if (fallbackProj && fallbackProj.id > 0) {
        routerStore.projId = fallbackProj.id;
        lastSyncedProjId = fallbackProj.id;
        void coordinator.syncProjectData(fallbackProj.id);
      }
    }
  });

  $effect(() => {
    const refreshedAt = catalogStore.lastRefreshedAt;
    const hasAnyLive = Object.keys(catalogStore.liveModelsByVendor).length > 0;
    if (windowHidden || refreshedAt === 0 || hasAnyLive || catalogStore.loading || liveCatalogRetryCount >= 4) {
      return;
    }
    const timer = setTimeout(() => {
      if (windowHidden) return;
      liveCatalogRetryCount += 1;
      void catalogStore.refreshCatalog().catch(() => undefined);
    }, 2500);
    return () => clearTimeout(timer);
  });

  $effect(() => {
    // Keep document.documentElement.dataset.theme synchronized with prefsStore.resolvedTheme
    void prefsStore.resolvedTheme;
    prefsStore.applyDomTheme();
  });

  onMount(() => {
    const controlOnly = isControlOnlyHost();
    prefsStore.applyDomTheme();
    void hostBridge.setZoomFactor(prefsStore.zoomFactor);
    if (!controlOnly) {
      void hostBridge.setMinimizeToTray(prefsStore.minimizeToTray);
    }
    initDesktopStores();
    const needsInitialPair = controlOnly && !getCoreEndpoints().authToken;
    if (needsInitialPair) {
      routerStore.openPairGuide();
    }
    const stopMemWatchdog = startMemWatchdog();
    const stopLifecycle = mountAppLifecycle({
      coordinator,
      needsInitialPair,
      getAppEl: () => appEl,
      getActiveProjId: () => shell.activeProjId ?? routerStore.projId ?? 0,
      onToggleSidebar: handleToggleSidebar,
      onOpenWorkbenchTab: handleOpenWorkbenchTab,
      onApplyResponsiveWidth: applyResponsiveWidth,
      onWindowHiddenChange: (hidden) => {
        windowHidden = hidden;
      },
    });
    return () => {
      stopMemWatchdog();
      stopLifecycle();
    };
  });
</script>

<div
  bind:this={appEl}
  class="bf-app"
  class:bf-window-hidden={windowHidden}
  data-theme={prefsStore.resolvedTheme}
  aria-label="BotFlow"
>
  <TitleBar
    title={routerStore.activePane === 'home' && routerStore.homeScopeAll ? t('全部项目') : undefined}
    sidebarOpen={routerStore.activePane === 'chat' && shell.sidebarOpen}
    showSidebarToggle={routerStore.activePane === 'chat'}
    workbenchOpen={routerStore.workbenchOpen}
    showWorkbenchToggle={routerStore.activePane !== 'home' && routerStore.activePane !== 'plugin'}
    onToggleSidebar={handleToggleSidebar}
    onToggleWorkbench={handleToggleWorkbench}
    onOpenWorkbenchTab={handleOpenWorkbenchTab}
    onOpenPairGuide={() => routerStore.openPairGuide()}
  />

  <div class="bf-workspace">
    <ActivityRail
      activeSection={routerStore.activePane}
      activeProjId={shell.activeProjId}
      homeProjScope={routerStore.homeScopeAll ? null : shell.activeProjId}
      activePluginId={routerStore.activePluginId}
      companionEnabled={prefsStore.showCompanion}
      onSelectHome={shell.selectAllProjects}
      onSelectProjectHome={(pid) => shell.selectProject(pid)}
      onSelectSection={(sec) => routerStore.navigate(sec)}
      onSelectPlugin={(pid) => {
        routerStore.activePluginId = pid;
        routerStore.navigate('plugin');
      }}
      onOpenAccount={shell.openAccountModal}
      onOpenSettings={() => shell.openSettings('prefs')}
      onToggleCompanion={(next) => prefsStore.setShowCompanion(next)}
      onQuit={() =>
        void Promise.resolve(hostBridge.windowChromeAction('quit')).catch(() =>
          void hostBridge.windowChromeAction('close'),
        )}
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
              onCreateDirect={handleCreateDirect}
              onCreateGroup={() => shell.openCreateGroup()}
              onOpenAccountSettings={() => shell.openSettings('accounts')}
              onToggleWorkbench={handleToggleWorkbench}
              onOpenWorkbenchTab={handleOpenWorkbenchTab}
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
            <TasksPane paneVisible={routerStore.activePane === 'tasks'} />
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

  <AppModals
    notifOpen={shell.notifOpen}
    onCloseNotif={() => shell.setNotifOpen(false)}
    onJumpTodo={shell.jumpTodo}
    onAnswerTodo={answerPendingTodo}
  />

  <VirtualCompanion
    enabled={prefsStore.showCompanion}
    projId={shell.activeProjId}
    onOpenChat={shell.selectBotConv}
    onClose={() => prefsStore.setShowCompanion(false)}
  />
  <FontSizeShortcuts />

  <ControlOnlyPairModal
    open={routerStore.pairGuideOpen}
    prefill={routerStore.pairGuidePrefill}
    canDismiss={Boolean(getCoreEndpoints().authToken)}
    onClose={() => routerStore.closePairGuide()}
    onPaired={handlePairSuccess}
  />
</div>

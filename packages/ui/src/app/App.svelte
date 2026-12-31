<script lang="ts">
  import { onMount } from 'svelte';
  import {
    deriveResponsiveShellMode,
    resolveDeviceProfile,
    resolveSafeAreaInsetsPx,
  } from '@botflow/core/viewmodels';
  import {
    BOOT_SPLASH_FALLBACK_MS,
    claimBootSplashReadinessGate,
    dismissBootSplash,
    evaluateBootSplashReadiness,
  } from '../lib/boot_splash';
  import { startMemWatchdog } from '../lib/mem_watchdog';
  import { getCoreEndpoints, getHostPlatform, hostBridge, isControlOnlyHost } from '../rpc/host_bridge';
  import { catalogStore } from '../bindings/catalog.svelte';
  import { connStore } from '../bindings/conn.svelte';
  import { cuaSidecarStore } from '../bindings/cua_sidecar.svelte';
  import { prefsStore } from '../bindings/prefs.svelte';
  import { routerStore } from '../bindings/router.svelte';
  import { workspaceStore } from '../bindings/workspace.svelte';
  import { CrossDeviceToast, FontSizeShortcuts, PrimaryUnreachableBanner, VirtualCompanion } from '../components/common';
  import { ControlOnlyPairModal } from '../components/modals';
  import { AfarRemoteHost, ApprovalsCenterPane } from '../components/workbench';
  import CompactShell from '../shells/compact/CompactShell.svelte';
  import WideShell from '../shells/wide/WideShell.svelte';
  import BotSidebar from '../shells/wide/sidebar/BotSidebar.svelte';
  import AppCuaToast from './AppCuaToast.svelte';
  import AppModals from './AppModals.svelte';
  import { answerPendingTodo, openOrCreateBotConv } from './app_actions';
  import { createAppCoreCoordinator, initDesktopStores, mountAppLifecycle } from './app_lifecycle';
  import { createAppShellState } from './app_state.svelte';
  import {
    attachViewportMetricsListeners,
    createDirectBotConversation,
    createInitialViewportMetrics,
    createResponsivePaneHandlers,
    handleAppPairSuccess,
  } from './app_viewport_hooks';

  const shell = createAppShellState();

  let appEl: HTMLDivElement | undefined = $state();
  let lastSyncedProjId = 0;
  let liveCatalogRetryCount = $state(0);
  let bootSplashMounted = $state(false);
  let bootSplashFallbackElapsed = $state(false);
  let bootSplashDismissed = false;
  let bootSplashFallbackTimer: ReturnType<typeof setTimeout> | null = null;
  let windowHidden = $state(typeof document !== 'undefined' ? document.hidden : false);
  const releaseBootSplashGate = claimBootSplashReadinessGate();
  let viewportMetrics = $state(createInitialViewportMetrics());
  const effectiveHostPlatform = $derived.by(() => {
    const p = getHostPlatform();
    return isControlOnlyHost() && p === 'desktop' ? undefined : p;
  });
  const deviceProfile = $derived.by(() =>
    resolveDeviceProfile({
      hostPlatform: effectiveHostPlatform,
      formFactor: viewportMetrics.formFactor,
      width: viewportMetrics.width,
      height: viewportMetrics.height,
      posture: viewportMetrics.posture,
      folded: viewportMetrics.folded,
      isControlOnly: isControlOnlyHost(),
      userRailSide: prefsStore.railSideOverride ?? undefined,
    }),
  );
  const safeAreaInsets = $derived.by(() =>
    resolveSafeAreaInsetsPx(deviceProfile.spec.safeAreaPolicy, {
      top: viewportMetrics.safeAreaTop,
      bottom: viewportMetrics.safeAreaBottom,
      left: viewportMetrics.safeAreaLeft,
      right: viewportMetrics.safeAreaRight,
    }),
  );
  const shellMode = $derived.by(() =>
    deriveResponsiveShellMode(viewportMetrics, isControlOnlyHost(), effectiveHostPlatform),
  );
  let prevShellMode: string | null = null;
  $effect(() => {
    if (typeof document === 'undefined') return;
    let cancelled = false;
    const nextMode = shellMode;
    document.documentElement.dataset.shellMode = nextMode;
    if (prevShellMode !== null && prevShellMode !== nextMode) {
      const ae = document.activeElement;
      if (ae instanceof HTMLElement && ae !== document.body && ae !== document.documentElement) {
        try { ae.blur(); } catch (err) { void err; }
      }
      if (typeof window !== 'undefined' && typeof window.scrollTo === 'function') window.scrollTo(0, 0);
      document.documentElement.scrollTop = 0;
      if (document.body) document.body.scrollTop = 0;
      if (document.documentElement.dataset.kbOpen !== 'true' && viewportMetrics.keyboardHeight > 0) {
        queueMicrotask(() => {
          if (!cancelled && document.documentElement.dataset.kbOpen !== 'true' && viewportMetrics.keyboardHeight > 0) {
            viewportMetrics = { ...viewportMetrics, keyboardHeight: 0 };
          }
        });
      }
    }
    prevShellMode = nextMode;
    return () => {
      cancelled = true;
      delete document.documentElement.dataset.shellMode;
    };
  });
  const hasPairedAuth = $derived.by(() => {
    void connStore.credentialsRevision;
    void connStore.status;
    return Boolean(getCoreEndpoints().authToken) || connStore.status === 'connected';
  });

  const coordinator = createAppCoreCoordinator({
    onSyncedProject: (projId) => { lastSyncedProjId = projId; },
  });
  const paneHandlers = createResponsivePaneHandlers(() => appEl);
  const handleCreateDirect = () => createDirectBotConversation(shell, openOrCreateBotConv);

  const bootSplashReady = $derived.by(() =>
    evaluateBootSplashReadiness({
      mounted: bootSplashMounted,
      controlOnly: isControlOnlyHost(),
      hasAuthToken: hasPairedAuth,
      pairGuideOpen: routerStore.pairGuideOpen,
      hasWorkspaceData:
        workspaceStore.projects.length > 0 ||
        workspaceStore.bots.length > 0 ||
        workspaceStore.bootId.length > 0 ||
        workspaceStore.lastPushSeq > 0,
      coreState: connStore.coreState,
      fallbackElapsed: bootSplashFallbackElapsed,
    }),
  );

  $effect(() => {
    if (!bootSplashReady || bootSplashDismissed) return;
    bootSplashDismissed = true;
    if (bootSplashFallbackTimer !== null) {
      clearTimeout(bootSplashFallbackTimer);
      bootSplashFallbackTimer = null;
    }
    releaseBootSplashGate();
    dismissBootSplash(typeof document !== 'undefined' ? document : null);
  });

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
    void prefsStore.resolvedTheme;
    prefsStore.applyDomTheme();
  });

  onMount(() => {
    const controlOnly = isControlOnlyHost();
    prefsStore.applyDomTheme();
    void hostBridge.setZoomFactor(prefsStore.zoomFactor);
    if (!controlOnly) void hostBridge.setMinimizeToTray(prefsStore.minimizeToTray);
    initDesktopStores();
    cuaSidecarStore.ensureSubscribed();
    const needsInitialPair = controlOnly && !getCoreEndpoints().authToken;
    if (needsInitialPair) routerStore.openPairGuide();
    bootSplashMounted = true;
    if (!bootSplashDismissed && bootSplashFallbackTimer === null) {
      bootSplashFallbackTimer = setTimeout(() => {
        bootSplashFallbackTimer = null;
        bootSplashFallbackElapsed = true;
      }, BOOT_SPLASH_FALLBACK_MS);
    }
    const stopMemWatchdog = startMemWatchdog();
    const stopViewport = attachViewportMetricsListeners(
      () => viewportMetrics,
      (next) => { viewportMetrics = next; },
    );
    const onOrientationSettled = (ev: Event): void => {
      const detail = (ev as CustomEvent<{ width?: number; height?: number; orientation?: 'portrait' | 'landscape'; resetKeyboard?: boolean }> | null)?.detail;
      if (typeof window.scrollTo === 'function') window.scrollTo(0, 0);
      if (typeof document !== 'undefined') {
        document.documentElement.scrollTop = 0;
        if (document.body) document.body.scrollTop = 0;
      }
      if (!detail) return;
      const nextW = typeof detail.width === 'number' && detail.width > 0 ? Math.round(detail.width) : viewportMetrics.width;
      const nextH = typeof detail.height === 'number' && detail.height > 0 ? Math.round(detail.height) : viewportMetrics.height;
      const nextOri = detail.orientation === 'landscape' || detail.orientation === 'portrait'
        ? detail.orientation
        : (nextH > nextW ? 'portrait' : 'landscape');
      viewportMetrics = {
        ...viewportMetrics,
        width: nextW,
        height: nextH,
        orientation: nextOri,
        ...(detail.resetKeyboard ? { keyboardHeight: 0 } : {}),
      };
    };
    window.addEventListener('bf-orientation-settled', onOrientationSettled);
    const stopLifecycle = mountAppLifecycle({
      coordinator,
      needsInitialPair,
      getAppEl: () => appEl,
      getActiveProjId: () => shell.activeProjId ?? routerStore.projId ?? 0,
      onToggleSidebar: paneHandlers.handleToggleSidebar,
      onOpenWorkbenchTab: paneHandlers.handleOpenWorkbenchTab,
      onApplyResponsiveWidth: paneHandlers.applyResponsiveWidth,
      onWindowHiddenChange: (hidden) => { windowHidden = hidden; },
    });
    return () => {
      if (bootSplashFallbackTimer !== null) {
        clearTimeout(bootSplashFallbackTimer);
        bootSplashFallbackTimer = null;
      }
      window.removeEventListener('bf-orientation-settled', onOrientationSettled);
      releaseBootSplashGate();
      stopViewport();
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
  data-shell-mode={shellMode}
  data-device-profile={deviceProfile.id}
  data-rail-side={deviceProfile.railSide}
  data-safe-area-policy={deviceProfile.spec.safeAreaPolicy}
  data-cutout-edge={deviceProfile.spec.cutoutEdge}
  style:--bf-safe-top="{safeAreaInsets.top}px"
  style:--bf-safe-bottom="{safeAreaInsets.bottom}px"
  style:--bf-safe-left="{safeAreaInsets.left}px"
  style:--bf-safe-right="{safeAreaInsets.right}px"
  style:--bf-kb-height="{viewportMetrics.keyboardHeight}px"
  aria-label="BotFlow"
>
  {#if shellMode !== 'phone_portrait'}
    <PrimaryUnreachableBanner
      onInspectDevices={() => shell.openSettings('storage')}
      onOpenPairGuide={() => routerStore.openPairGuide()}
    />
  {/if}
  {#if shellMode === 'phone_portrait'}
    <CompactShell
      metrics={viewportMetrics}
      onOpenPairGuide={() => routerStore.openPairGuide()}
      onCreateProject={shell.openCreateProj}
    >
      {#snippet botsSlot({
        activeProjId,
        onOpenDrawer,
        onSelectProject,
        onSelectBotConv,
        onSelectConv,
        onToggleNotifications,
      })}
        <BotSidebar
          portraitMode={true}
          {activeProjId}
          activeConvId={shell.activeConvId}
          {onOpenDrawer}
          {onSelectProject}
          {onSelectBotConv}
          {onSelectConv}
          onCreateProject={shell.openCreateProj}
          onEditProject={shell.openEditProj}
          onCreateBot={shell.openCreateBot}
          onEditBot={shell.openEditBot}
          onCreateGroup={shell.openCreateGroup}
          {onToggleNotifications}
        />
      {/snippet}
      {#snippet approvalsSlot({ onOpenTakeover })}
        <ApprovalsCenterPane
          portraitMode={true}
          projId={shell.activeProjId}
          enablePtr={true}
          onOpenTakeover={(todo) =>
            onOpenTakeover(String(todo.id), todo.projId || (shell.activeProjId ?? 0))
          }
        />
      {/snippet}
    </CompactShell>
  {:else}
    <WideShell
      {shell}
      railSide={deviceProfile.railSide}
      onToggleSidebar={paneHandlers.handleToggleSidebar}
      onToggleWorkbench={paneHandlers.handleToggleWorkbench}
      onOpenWorkbenchTab={paneHandlers.handleOpenWorkbenchTab}
      onCreateDirect={handleCreateDirect}
      onOpenSettings={(tab) => shell.openSettings(tab ?? 'prefs')}
    />
  {/if}

  <AppModals
    notifOpen={shellMode !== 'phone_portrait' && shell.notifOpen}
    lightboxLayout={shellMode === 'phone_portrait' ? 'compact' : 'desktop'}
    onCloseNotif={() => shell.setNotifOpen(false)}
    onJumpTodo={shell.jumpTodo}
    onAnswerTodo={answerPendingTodo}
    onOpenApprovals={() => {
      shell.setNotifOpen(false);
      routerStore.openApprovalsCenter();
    }}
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
    canDismiss={hasPairedAuth}
    onClose={() => routerStore.closePairGuide()}
    onPaired={(res) => handleAppPairSuccess(res, coordinator)}
  />
  <AfarRemoteHost />
  <AppCuaToast />
  <CrossDeviceToast />
</div>

<style>
  /* BF-1183: Reclaim TitleBar height in short phone landscape while IME is open so ComposerBar never clips behind keyboard */
  @media (max-height: 500px) and (orientation: landscape) {
    :global(html[data-kb-open='true']) .bf-app[data-shell-mode='three_pane']:not([data-device-profile='desktop']):not([data-device-profile='ipad']) :global(.bf-tb) {
      display: none;
    }
  }
</style>

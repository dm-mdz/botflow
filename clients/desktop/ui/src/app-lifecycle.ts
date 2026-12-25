import { startFrameJankObserver } from './lib/frame-jank-observer';
import { getViewportWidth } from './lib/layout-responsive';
import { installShortcutBus } from './lib/shortcuts';
import {
  matchVoiceHotkeyEvent,
  toElectronAccelerator,
  voiceHotkeyBus,
} from './lib/voice-hotkey';
import { rpcClient } from './rpc/client';
import { hostBridge, isControlOnlyHost, isTouchTabletHost } from './rpc/host_bridge';
import { pushRouter, TOPICS } from './rpc/push_router';
import { accountStore } from './stores/account.svelte';
import { acctUsageStore } from './stores/acct_usage.svelte';
import { catalogStore } from './stores/catalog.svelte';
import { chatStore } from './stores/chat.svelte';
import { clusterStore } from './stores/cluster.svelte';
import { connStore } from './stores/conn.svelte';
import { controlPrimaryRedirector } from './stores/control_primary_redirector.svelte';
import { pluginsStore } from './stores/plugins.svelte';
import { prefsStore } from './stores/prefs.svelte';
import { presenceStore } from './stores/presence.svelte';
import { startReconnectReconcile } from './stores/reconnect_reconcile';
import { routerStore, type WorkbenchTab } from './stores/router.svelte';
import { secondClock } from './stores/second_clock.svelte';
import { streamStore } from './stores/stream.svelte';
import { setCrossNodeUidLookup } from './stores/stream_lifecycle_ops';
import { SyncRefreshScheduler } from './stores/sync_refresh_coordinator';
import { tasksStore } from './stores/tasks.svelte';
import { todosStore } from './stores/todos.svelte';
import { voiceAsrConfigStore } from './stores/voice_asr_config.svelte';
import { workspaceStore } from './stores/workspace.svelte';
import { attachBrowserCdpAutoOpen } from './view/workbench/browser-cdp-sync.svelte';

export function initDesktopStores(): void {
  setCrossNodeUidLookup({
    hasConvId: (cid) => Boolean(chatStore.getConversation(cid)),
    resolveConvIdByUid: (uid) => chatStore.conversations.find((c) => c.convUid === uid)?.id ?? 0,
    getConvUid: (cid) => chatStore.getConversation(cid)?.convUid ?? '',
    hasBotId: (bid) => Boolean(workspaceStore.getBot(bid)),
    resolveBotIdByUid: (uid) => workspaceStore.bots.find((b) => b.botUid === uid)?.id ?? 0,
    getBotUid: (bid) => workspaceStore.getBot(bid)?.botUid ?? '',
    getConvPrimaryBotId: (cid) => chatStore.getConversation(cid)?.memberBotIds[0] ?? 0,
    isBotBusy: (bid) => presenceStore.isBusy(bid),
  });
  connStore.init();
  workspaceStore.init();
  presenceStore.init();
  chatStore.init();
  streamStore.init();
  todosStore.init();
  tasksStore.init();
  clusterStore.init();
  acctUsageStore.init();
  catalogStore.init();
  voiceAsrConfigStore.init();
}

export async function syncProjectConversations(
  projId: number,
  opts?: { includeTasks?: boolean; skipDecisions?: boolean },
): Promise<void> {
  if (projId <= 0) return;
  const convRes = await chatStore.loadConversations(projId).catch(() => []);
  const shouldRefreshTasks =
    opts?.includeTasks === true ||
    routerStore.activePane === 'home' ||
    routerStore.activePane === 'tasks';
  if (shouldRefreshTasks) {
    void tasksStore.refresh(projId, { skipDecisions: opts?.skipDecisions }).catch(() => {});
  } else {
    tasksStore.markProjectDirty(projId);
  }
  const curConvId = routerStore.convId;
  const matchedInRes = curConvId > 0 ? convRes.find((c) => c.id === curConvId) : undefined;
  // BF-643-N3: Never overwrite a valid non-dissolved routerStore.convId when convRes is empty/transient.
  const explicitlyDissolved = matchedInRes?.dissolved === true;
  const keepCurrent = curConvId > 0 && !explicitlyDissolved;
  const targetConvId = keepCurrent
    ? curConvId
    : (convRes.find((c) => !c.dissolved)?.id ?? 0);
  if (targetConvId > 0) {
    if (routerStore.convId !== targetConvId) routerStore.convId = targetConvId;
    if (routerStore.activePane === 'chat') {
      void chatStore.loadHistory(targetConvId).catch(() => {});
    }
  }
}

function resolveActiveProjectAndBot(): { projId: number; activeBotId: number } {
  const currentValid =
    routerStore.projId > 0 && Boolean(workspaceStore.getProject(routerStore.projId));
  const fallbackProj =
    workspaceStore.projects.find((p) => !p.archived) ?? workspaceStore.projects[0];
  const projId = currentValid ? routerStore.projId : (fallbackProj?.id ?? 0);
  if (projId > 0 && routerStore.projId !== projId) {
    routerStore.projId = projId;
  }
  const activeBotId =
    routerStore.selectedBotId || workspaceStore.botsByProject(projId)[0]?.id || 0;
  return { projId, activeBotId };
}

let manualBotRefreshInFlight: Promise<void> | null = null;

export function runManualBotListRefresh(): Promise<void> {
  if (manualBotRefreshInFlight) return manualBotRefreshInFlight;
  const run = (async () => {
    try {
      await workspaceStore.loadSnapshot().catch(() => {});
      const activeProjIds = workspaceStore.projects
        .filter((p) => !p.archived)
        .map((p) => p.id);
      const activeProjId =
        routerStore.projId > 0 ? routerStore.projId : (activeProjIds[0] ?? 0);
      await Promise.allSettled([
        ...activeProjIds.map((pid) =>
          chatStore.loadConversations(
            pid,
            chatStore.conversations.some((c) => c.projId === pid && c.dissolved),
          ),
        ),
        todosStore.refresh(),
        routerStore.activePane === 'home' && activeProjId > 0
          ? tasksStore.refresh(activeProjId)
          : Promise.resolve(),
        streamStore.resumeActiveStreams(undefined, {
          backgroundOnly: routerStore.activePane !== 'chat',
        }),
      ]);
    } catch {
      // Non-fatal: retain cached store state and settle indicator cleanly.
    } finally {
      manualBotRefreshInFlight = null;
    }
  })();
  manualBotRefreshInFlight = run;
  return run;
}

export interface AppCoreCoordinator {
  syncProjectData(projId: number): Promise<void>;
  bootstrapCoreData(): Promise<void>;
  scheduleSyncAppliedRefresh(): void;
  setWindowHidden?(hidden: boolean): void;
  startCoreConnections(): void;
  markPushStarted(): void;
  dispose(): void;
}

export function createAppCoreCoordinator(opts: {
  onSyncedProject: (projId: number) => void;
}): AppCoreCoordinator {
  let bootstrapInFlight = false;
  let pushStarted = false;

  const listActiveProjIds = (): number[] =>
    workspaceStore.projects.filter((p) => !p.archived).map((p) => p.id);

  async function bootstrapCoreData(): Promise<void> {
    if (bootstrapInFlight) return;
    bootstrapInFlight = true;
    try {
      await workspaceStore.loadSnapshot().catch(() => {});
      const { projId, activeBotId } = resolveActiveProjectAndBot();
      const activeProjIds = listActiveProjIds();
      opts.onSyncedProject(projId);
      await Promise.allSettled([
        accountStore.refresh(),
        catalogStore.refreshCatalog(),
        todosStore.refresh(),
        activeProjIds.length > 0 ? tasksStore.refreshDecisions(activeProjIds) : Promise.resolve(),
        voiceAsrConfigStore.preheat(),
        acctUsageStore.refreshAll(),
        clusterStore.refreshCluster(activeBotId || undefined),
        activeBotId > 0 ? clusterStore.loadBotManagedDevices(activeBotId) : Promise.resolve(),
        projId > 0 ? syncProjectConversations(projId) : Promise.resolve(),
        streamStore.resumeActiveStreams(undefined, { backgroundOnly: routerStore.activePane !== 'chat' }),
      ]);
    } finally {
      bootstrapInFlight = false;
    }
  }

  const SYNC_DECISIONS_COOLDOWN_MS = 30_000;
  let lastSyncDecisionsRefreshAt = 0;

  const syncScheduler = new SyncRefreshScheduler({
    initialDebounceMs: 500,
    minCooldownMs: 8000,
    run: async () => {
      const preProjId =
        routerStore.projId > 0 ? routerStore.projId : (workspaceStore.activeProject?.id ?? 0);
      const tasksPaneVisible =
        routerStore.activePane === 'home' || routerStore.activePane === 'tasks';
      workspaceStore.clearPendingSyncReload();
      chatStore.clearPendingSyncReload();
      todosStore.clearPendingSyncReload();
      tasksStore.clearPendingSyncReload(tasksPaneVisible && preProjId > 0 ? preProjId : undefined);
      await workspaceStore.loadSnapshot().catch(() => {});
      const { projId } = resolveActiveProjectAndBot();
      if (tasksPaneVisible && projId > 0 && projId !== preProjId) {
        tasksStore.clearPendingSyncReload(projId);
      }
      const now = Date.now();
      const shouldRefreshSyncDecisions =
        lastSyncDecisionsRefreshAt === 0 ||
        now - lastSyncDecisionsRefreshAt >= SYNC_DECISIONS_COOLDOWN_MS;
      if (shouldRefreshSyncDecisions) lastSyncDecisionsRefreshAt = now;
      const hasOfflineRemote = clusterStore.nodes.some((n) => !n.isLocal && !n.online);
      opts.onSyncedProject(projId);
      // RC4 #40312: Do NOT fan out task.decision.list across all background projects on sync_applied;
      // active projId refreshes decisions inside syncProjectConversations (gated by 30s cooldown).
      await Promise.allSettled([
        projId > 0
          ? syncProjectConversations(projId, { skipDecisions: !shouldRefreshSyncDecisions })
          : Promise.resolve(),
        todosStore.refresh(),
        hasOfflineRemote ? clusterStore.refreshNodes() : Promise.resolve(),
      ]);
    },
  });

  function scheduleSyncAppliedRefresh(): void {
    const preProjId =
      routerStore.projId > 0 ? routerStore.projId : (workspaceStore.activeProject?.id ?? 0);
    const tasksPaneVisible =
      routerStore.activePane === 'home' || routerStore.activePane === 'tasks';
    // Synchronously cancel standalone store sync timers so 500ms coordinator coalesces cleanly without double-fetch.
    workspaceStore.clearPendingSyncReload();
    chatStore.clearPendingSyncReload();
    todosStore.clearPendingSyncReload();
    tasksStore.clearPendingSyncReload(tasksPaneVisible && preProjId > 0 ? preProjId : undefined);
    syncScheduler.schedule();
  }

  function setWindowHidden(hidden: boolean): void {
    syncScheduler.setHidden(hidden);
  }

  function startCoreConnections(): void {
    if (!pushStarted) {
      pushStarted = true;
      pushRouter.start();
    }
    void accountStore.refresh();
    void pluginsStore.refresh();
    rpcClient.connectPush();
    void bootstrapCoreData();
  }

  function markPushStarted(): void {
    pushStarted = true;
  }

  function dispose(): void {
    syncScheduler.dispose();
  }

  return {
    syncProjectData: syncProjectConversations,
    bootstrapCoreData,
    scheduleSyncAppliedRefresh,
    setWindowHidden,
    startCoreConnections,
    markPushStarted,
    dispose,
  };
}

export interface MountAppLifecycleOptions {
  coordinator: AppCoreCoordinator;
  needsInitialPair: boolean;
  getAppEl: () => HTMLDivElement | undefined;
  getActiveProjId: () => number;
  onToggleSidebar: () => void;
  onOpenWorkbenchTab: (tab: WorkbenchTab) => void;
  onApplyResponsiveWidth: (width: number) => void;
  onWindowHiddenChange: (hidden: boolean) => void;
}

export function mountAppLifecycle(opts: MountAppLifecycleOptions): () => void {
  const { coordinator } = opts;
  controlPrimaryRedirector.attachCoordinator(coordinator);
  controlPrimaryRedirector.start();

  if (!opts.needsInitialPair) {
    void accountStore.refresh();
    void pluginsStore.refresh();
    coordinator.markPushStarted();
    pushRouter.start();
  }

  const unsubSnap = pushRouter.onSnapshot((snap) => {
    workspaceStore.applySnapshot(snap);
  });

  const unsubSyncDev = pushRouter.onTopic(TOPICS.TOPIC_DEV, (payload) => {
    if (payload.event === 'sync_applied' || payload.action === 'sync_applied') {
      coordinator.scheduleSyncAppliedRefresh();
    }
  });

  const unsubBrowserCdp = attachBrowserCdpAutoOpen(
    () => opts.getActiveProjId(),
    () => opts.onOpenWorkbenchTab('browser'),
  );

  let windowHidden = false;
  let pendingBootstrapOnResume = false;

  const unsubConn = rpcClient.onConnState((state) => {
    if (state === 'connected') {
      if (windowHidden) {
        pendingBootstrapOnResume = true;
        return;
      }
      void coordinator.bootstrapCoreData();
    }
  });
  const stopJankObserver = startFrameJankObserver();

  const unsubShortcuts = installShortcutBus({
    'zoom.in': () => prefsStore.zoomIn(),
    'zoom.out': () => prefsStore.zoomOut(),
    'zoom.reset': () => prefsStore.zoomReset(),
    'overlay.escape': () => routerStore.closeTopOverlay(),
    'search.focus': () => routerStore.triggerSearchFocus(),
    'sidebar.toggle': () => opts.onToggleSidebar(),
    'settings.toggle': () => routerStore.toggleSettings(),
    'workbench.terminal': () => opts.onOpenWorkbenchTab('terminal'),
    'shortcuts.help': () => {
      routerStore.shortcutsHelpOpen = !routerStore.shortcutsHelpOpen;
    },
  });

  // BF-628: Capture-phase voice hotkey dispatcher (prevents macOS Opt+A 'å' insertion, blocks e.repeat,
  // guards IME & .xterm & capture-mode, and guarantees Esc cancels active recording first).
  const onVoiceHotkeyKeyDown = (ev: KeyboardEvent): void => {
    if (voiceHotkeyBus.isCaptureMode()) return;
    const isActiveRec = voiceHotkeyBus.isRecordingOrStarting();
    if (ev.key === 'Escape' && !ev.ctrlKey && !ev.altKey && !ev.metaKey && !ev.shiftKey && isActiveRec) {
      ev.preventDefault();
      ev.stopPropagation();
      voiceHotkeyBus.cancelActiveRecording();
      return;
    }
    const configured = prefsStore.voiceHotkey;
    if (!configured || !matchVoiceHotkeyEvent(ev, configured)) return;
    if (ev.repeat) {
      ev.preventDefault();
      ev.stopPropagation();
      return;
    }
    if ((ev.isComposing || ev.keyCode === 229) && !isActiveRec) return;
    const targetEl = ev.target instanceof HTMLElement ? ev.target : null;
    if (!isActiveRec && targetEl?.closest?.('.xterm')) return;
    if (!isActiveRec && (routerStore.settingsOpen || routerStore.shortcutsHelpOpen)) {
      ev.preventDefault();
      ev.stopPropagation();
      voiceHotkeyBus.emitNotice('请先进入对话再使用语音快捷键');
      return;
    }
    ev.preventDefault();
    ev.stopPropagation();
    voiceHotkeyBus.triggerToggle('keydown');
  };
  if (typeof window !== 'undefined') {
    window.addEventListener('keydown', onVoiceHotkeyKeyDown, true);
  }
  const unsubGlobalVoiceHotkey = hostBridge.onVoiceHotkeyTriggered?.(() => {
    if (voiceHotkeyBus.isCaptureMode()) return;
    if (!voiceHotkeyBus.isRecordingOrStarting() && routerStore.activePane !== 'chat' && routerStore.convId > 0) {
      routerStore.activePane = 'chat';
    }
    voiceHotkeyBus.triggerToggle('global');
  }) ?? (() => {});
  if (!isControlOnlyHost() && prefsStore.voiceHotkeyGlobal && prefsStore.voiceHotkey) {
    void hostBridge.setVoiceGlobalShortcut?.(toElectronAccelerator(prefsStore.voiceHotkey)).then((res) => {
      if (!res?.ok) prefsStore.setVoiceHotkeyGlobal(false);
    });
  }

  let powerHidden = false, tabletBgHidden = false, windowBlurred = false;
  let hasSyncedDocVisibility = false, prevDocOrPowerHidden = false;
  const syncWindowVisibility = (forceVisibleFromTablet = false): void => {
    const docOrPowerHidden =
      powerHidden ||
      tabletBgHidden ||
      (!forceVisibleFromTablet && typeof document !== 'undefined' && Boolean(document.hidden));
    const visualHidden = docOrPowerHidden || (!isTouchTabletHost() && windowBlurred);
    const resumedFromHidden = hasSyncedDocVisibility && prevDocOrPowerHidden && !docOrPowerHidden;
    hasSyncedDocVisibility = true;
    prevDocOrPowerHidden = docOrPowerHidden;

    windowHidden = docOrPowerHidden;
    opts.onWindowHiddenChange(visualHidden);
    coordinator.setWindowHidden?.(docOrPowerHidden);
    rpcClient.setDocumentHidden(docOrPowerHidden);
    presenceStore.setDocumentHidden(docOrPowerHidden);
    streamStore.setDocumentHidden(docOrPowerHidden);
    tasksStore.setDocumentHidden(docOrPowerHidden);
    todosStore.setDocumentHidden(docOrPowerHidden);
    workspaceStore.setDocumentHidden(docOrPowerHidden);
    chatStore.setDocumentHidden(docOrPowerHidden);
    controlPrimaryRedirector.setDocumentHidden(docOrPowerHidden);
    if (typeof document !== 'undefined') {
      document.documentElement.classList.toggle('bf-window-hidden', visualHidden);
      document.documentElement.classList.toggle('bf-doc-hidden', docOrPowerHidden);
    }
    if (resumedFromHidden) {
      controlPrimaryRedirector.onForegroundResume();
      if (pendingBootstrapOnResume) {
        pendingBootstrapOnResume = false;
        void coordinator.bootstrapCoreData();
      }
    }
  };
  const handleWindowBlur = (): void => {
    // P1-B: On iPadOS/tablet WKWebView, window.blur fires on keyboard dismiss or touch focus shifts
    // while document.hidden is still false; never freeze thinking animations/timers while visible.
    if (isTouchTabletHost() && typeof document !== 'undefined' && !document.hidden) {
      return;
    }
    windowBlurred = true;
    syncWindowVisibility(false);
  };
  const handleWindowFocus = (): void => {
    windowBlurred = false;
    syncWindowVisibility(false);
  };
  const handleTabletBackground = (): void => {
    tabletBgHidden = true;
    syncWindowVisibility(false);
  };
  const handleTabletResume = (): void => {
    tabletBgHidden = false;
    syncWindowVisibility(true);
  };
  const handlePageShow = (ev?: PageTransitionEvent): void => {
    if (isTouchTabletHost() && ev?.persisted === true) {
      handleTabletResume();
      return;
    }
    syncWindowVisibility(false);
  };
  const unsubPowerVis = hostBridge.onPowerVisibility?.((hidden) => {
    powerHidden = Boolean(hidden);
    secondClock.setPowerHidden(powerHidden);
    syncWindowVisibility(false);
  }) ?? (() => {});
  const handleVisibilityChange = (): void => {
    syncWindowVisibility(false);
  };
  const handleResize = (): void => {
    opts.onApplyResponsiveWidth(getViewportWidth(opts.getAppEl()));
  };

  let resizeObs: ResizeObserver | null = null;
  const appEl = opts.getAppEl();
  if (typeof ResizeObserver !== 'undefined' && appEl) {
    resizeObs = new ResizeObserver((entries) => {
      const w = entries[0]?.contentRect.width ?? getViewportWidth(opts.getAppEl());
      opts.onApplyResponsiveWidth(w);
    });
    resizeObs.observe(appEl);
  }
  if (typeof document !== 'undefined') {
    document.addEventListener('visibilitychange', handleVisibilityChange);
    syncWindowVisibility();
  }
  if (typeof window !== 'undefined') {
    window.addEventListener('resize', handleResize);
    window.addEventListener('blur', handleWindowBlur);
    window.addEventListener('focus', handleWindowFocus);
    window.addEventListener('pageshow', handlePageShow);
    window.addEventListener('bf-tablet-background', handleTabletBackground);
    window.addEventListener('bf-tablet-resume', handleTabletResume);
    handleResize();
  }
  const unsubReconcile = startReconnectReconcile();

  if (!opts.needsInitialPair) {
    rpcClient.connectPush();
    if (windowHidden) {
      pendingBootstrapOnResume = true;
    } else {
      void coordinator.bootstrapCoreData();
    }
  }

  return () => {
    controlPrimaryRedirector.stop();
    controlPrimaryRedirector.attachCoordinator(null);
    coordinator.dispose();
    resizeObs?.disconnect();
    unsubSnap();
    unsubSyncDev();
    unsubBrowserCdp();
    unsubConn();
    unsubReconcile();
    stopJankObserver();
    unsubShortcuts();
    unsubGlobalVoiceHotkey();
    unsubPowerVis();
    secondClock.setPowerHidden(false);
    if (typeof window !== 'undefined') {
      window.removeEventListener('keydown', onVoiceHotkeyKeyDown, true);
    }
    if (typeof document !== 'undefined') {
      document.removeEventListener('visibilitychange', handleVisibilityChange);
      document.documentElement.classList.remove('bf-window-hidden');
      document.documentElement.classList.remove('bf-doc-hidden');
    }
    rpcClient.setDocumentHidden(false);
    presenceStore.setDocumentHidden(false);
    streamStore.setDocumentHidden(false);
    tasksStore.setDocumentHidden(false);
    todosStore.setDocumentHidden(false);
    workspaceStore.setDocumentHidden(false);
    chatStore.setDocumentHidden(false);
    controlPrimaryRedirector.setDocumentHidden(false);
    if (typeof window !== 'undefined') {
      window.removeEventListener('resize', handleResize);
      window.removeEventListener('blur', handleWindowBlur);
      window.removeEventListener('focus', handleWindowFocus);
      window.removeEventListener('pageshow', handlePageShow);
      window.removeEventListener('bf-tablet-background', handleTabletBackground);
      window.removeEventListener('bf-tablet-resume', handleTabletResume);
    }
    pushRouter.stop();
    rpcClient.disconnectPush();
  };
}

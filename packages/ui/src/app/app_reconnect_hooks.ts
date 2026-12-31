/** App core coordinator (5939 workspace.bootstrap_snapshot 1-RTT + fallback), visibility & voice hotkey hooks. */
import { isVendorId, parseQuotaResponse, type RawQuotaRecord } from '../lib/quota_pool_mapper';
import { observeHostServerClock } from '../lib/server_clock';
import { matchVoiceHotkeyEvent, toElectronAccelerator, voiceHotkeyBus } from '../lib/voice_hotkey';
import { rpcClient } from '../rpc/client';
import { hostBridge, isControlOnlyHost, isTouchTabletHost } from '../rpc/host_bridge';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { accountStore } from '../bindings/account.svelte';
import { acctUsageStore } from '../bindings/acct_usage.svelte';
import { catalogStore } from '../bindings/catalog.svelte';
import { chatStore } from '../bindings/chat.svelte';
import { normalizeConv } from '../bindings/chat_normalizers';
import { clusterStore, normalizeClusterNode } from '../bindings/cluster.svelte';
import { controlPrimaryRedirector } from '../bindings/control_primary_redirector.svelte';
import { pluginsStore } from '../bindings/plugins.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { projectGroupsStore } from '../bindings/project_groups.svelte';
import { routerStore } from '../bindings/router.svelte';
import { secondClock } from '../bindings/second_clock.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { SyncRefreshScheduler } from '../bindings/sync_refresh_coordinator';
import { tasksStore } from '../bindings/tasks.svelte';
import { todosStore } from '../bindings/todos.svelte';
import { voiceAsrConfigStore } from '../bindings/voice_asr_config.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';

projectGroupsStore.bindProjectsProvider(() => workspaceStore.projects);

export async function syncProjectConversations(projId: number, opts?: { includeTasks?: boolean; skipDecisions?: boolean }): Promise<void> {
  if (projId <= 0) return;
  const convRes = await chatStore.loadConversations(projId).catch(() => []);
  if (opts?.includeTasks === true || routerStore.activePane === 'home' || routerStore.activePane === 'tasks') {
    void tasksStore.refresh(projId, { skipDecisions: opts?.skipDecisions }).catch(() => {});
  } else tasksStore.markProjectDirty(projId);
  const curConvId = routerStore.convId;
  const targetConvId = curConvId > 0 && convRes.find((c) => c.id === curConvId)?.dissolved !== true ? curConvId : (convRes.find((c) => !c.dissolved)?.id ?? 0);
  if (targetConvId > 0) {
    if (routerStore.convId !== targetConvId) routerStore.convId = targetConvId;
    if (routerStore.activePane === 'chat') void chatStore.loadHistory(targetConvId).catch(() => {});
  }
}

function resolveActiveProjectAndBot(): { projId: number; activeBotId: number } {
  const valid = routerStore.projId > 0 && Boolean(workspaceStore.getProject(routerStore.projId));
  const projId = valid ? routerStore.projId : ((workspaceStore.projects.find((p) => !p.archived) ?? workspaceStore.projects[0])?.id ?? 0);
  if (projId > 0 && routerStore.projId !== projId) routerStore.projId = projId;
  return { projId, activeBotId: routerStore.selectedBotId || workspaceStore.botsByProject(projId)[0]?.id || 0 };
}

function hydrateBootstrapSnapshot(snap: Record<string, unknown>): boolean {
  if (typeof snap.server_now_ms !== 'number' || snap.server_now_ms <= 0 || !Array.isArray(snap.projects) || !Array.isArray(snap.bots)) return false;
  if (!Array.isArray(snap.active_turns) && typeof snap.cluster_epoch !== 'number') return false;
  observeHostServerClock(snap.server_now_ms);
  workspaceStore.applySnapshot(snap);
  tasksStore.ingestUtilizationSnapshot(snap);
  const priId = typeof snap.primary_device_id === 'string' ? snap.primary_device_id.trim() : clusterStore.status.primaryDeviceId;
  const locId = typeof snap.local_device_id === 'string' ? snap.local_device_id.trim() : clusterStore.status.localDeviceId;
  const epoch = Number(snap.cluster_epoch);
  clusterStore.status = { ...clusterStore.status, ...(priId ? { primaryDeviceId: priId } : {}), ...(locId ? { localDeviceId: locId } : {}), ...(Number.isFinite(epoch) && epoch > 0 ? { epoch } : {}) };
  if (Array.isArray(snap.nodes)) {
    clusterStore.nodes = (snap.nodes as Record<string, unknown>[]).map((n) => normalizeClusterNode(n, priId, locId));
    const priNode = clusterStore.nodes.find((n) => n.deviceId === priId);
    if (priNode) clusterStore.status = { ...clusterStore.status, primaryDeviceName: priNode.name };
  }
  const unread = snap.unread_counts && typeof snap.unread_counts === 'object' ? (snap.unread_counts as Record<string, unknown>) : {};
  if (Array.isArray(snap.convs)) {
    for (const raw of snap.convs as Record<string, unknown>[]) {
      const conv = normalizeConv(raw, Number(raw.proj_id ?? raw.projId ?? 0) || 0);
      const u = Number(unread[String(conv.id)]);
      if (Number.isFinite(u) && u >= 0) conv.unreadCount = u;
      if (conv.id > 0) chatStore.upsertConversation(conv);
    }
  }
  if (Array.isArray(snap.active_turns)) {
    streamStore.hydrateResumeSnapshot(snap.active_turns as Record<string, unknown>[], { backgroundOnly: routerStore.activePane !== 'chat' });
  }
  if (Array.isArray(snap.quota_cache)) {
    for (const item of snap.quota_cache as RawQuotaRecord[]) {
      if (!item || !isVendorId(item.vendor)) continue;
      const devId = typeof item.device_id === 'string' ? item.device_id.trim() : '';
      const parsed = parseQuotaResponse(item.vendor, item);
      if (parsed && parsed.dataSource !== 'unavailable') acctUsageStore.syncQuotaInfo(devId, item.vendor, parsed, !devId || devId === locId);
    }
  }
  return true;
}

let manualBotRefreshInFlight: Promise<void> | null = null;
export function runManualBotListRefresh(): Promise<void> {
  if (manualBotRefreshInFlight) return manualBotRefreshInFlight;
  const run = (async () => {
    try {
      await workspaceStore.loadSnapshot().catch(() => {});
      const activeProjIds = workspaceStore.projects.filter((p) => !p.archived).map((p) => p.id);
      const activeProjId = routerStore.projId > 0 ? routerStore.projId : (activeProjIds[0] ?? 0);
      await Promise.allSettled([
        ...activeProjIds.map((pid) => chatStore.loadConversations(pid, chatStore.conversations.some((c) => c.projId === pid && c.dissolved))),
        todosStore.refresh(),
        projectGroupsStore.refresh(),
        routerStore.activePane === 'home' && activeProjId > 0 ? tasksStore.refresh(activeProjId) : Promise.resolve(),
        streamStore.resumeActiveStreams(undefined, { backgroundOnly: routerStore.activePane !== 'chat' }),
      ]);
    } catch (err) { void err; } finally { manualBotRefreshInFlight = null; }
  })();
  manualBotRefreshInFlight = run;
  return run;
}

export interface AppCoreCoordinator {
  syncProjectData(projId: number): Promise<void>; bootstrapCoreData(): Promise<void>;
  scheduleSyncAppliedRefresh(): void; setWindowHidden?(hidden: boolean): void;
  startCoreConnections(): void; markPushStarted(): void; dispose(): void;
}
function clearPendingStoreSyncTimers(preProjId: number, tasksPaneVisible: boolean): void {
  workspaceStore.clearPendingSyncReload();
  chatStore.clearPendingSyncReload();
  todosStore.clearPendingSyncReload();
  tasksStore.clearPendingSyncReload(tasksPaneVisible && preProjId > 0 ? preProjId : undefined);
}

export function createAppCoreCoordinator(opts: { onSyncedProject: (projId: number) => void }): AppCoreCoordinator {
  let bootstrapInFlight = false;
  let pushStarted = false;
  let unsubProjGroupsPush: (() => void) | null = null;
  let lastSyncDecisionsRefreshAt = 0;
  let lastSyncProjGroupsRefreshAt = Date.now();
  projectGroupsStore.bindProjectsProvider(() => workspaceStore.projects);
  const ensureProjGroupsPushSub = (): void => {
    if (unsubProjGroupsPush) return;
    unsubProjGroupsPush = pushRouter.onTopic(TOPICS.TOPIC_PROJ, (payload, raw) => {
      const ev = String(payload.event ?? raw.event ?? '').trim();
      if (ev === 'proj_groups_updated') {
        projectGroupsStore.handleRemoteUpdated(Number(payload.updated_ms ?? 0));
      }
    });
  };
  async function bootstrapCoreData(): Promise<void> {
    if (bootstrapInFlight) return;
    bootstrapInFlight = true;
    try {
      const snap = await rpcClient.call<Record<string, unknown>>('workspace.bootstrap_snapshot', {}).catch(() => null);
      const hydrated = Boolean(snap && typeof snap === 'object' && hydrateBootstrapSnapshot(snap));
      if (!hydrated) await workspaceStore.loadSnapshot().catch(() => {});
      const { projId, activeBotId } = resolveActiveProjectAndBot();
      const activeProjIds = workspaceStore.projects.filter((p) => !p.archived).map((p) => p.id);
      opts.onSyncedProject(projId);
      const jobs: Promise<unknown>[] = [
        accountStore.refresh().catch(() => {}).then(() => {
          lastSyncProjGroupsRefreshAt = Date.now();
          return projectGroupsStore.refresh();
        }),
        catalogStore.refreshCatalog(), todosStore.refresh(),
        activeProjIds.length > 0 ? tasksStore.refreshDecisions(activeProjIds) : Promise.resolve(), voiceAsrConfigStore.preheat(),
      ];
      if (!hydrated) {
        jobs.push(
          acctUsageStore.refreshAll(), clusterStore.refreshCluster(activeBotId || undefined),
          activeBotId > 0 ? clusterStore.loadBotManagedDevices(activeBotId) : Promise.resolve(),
          projId > 0 ? syncProjectConversations(projId) : Promise.resolve(),
          streamStore.resumeActiveStreams(undefined, { backgroundOnly: routerStore.activePane !== 'chat' }),
        );
      } else if (projId > 0 && routerStore.activePane === 'chat' && routerStore.convId > 0) jobs.push(chatStore.loadHistory(routerStore.convId));
      await Promise.allSettled(jobs);
    } finally { bootstrapInFlight = false; }
  }
  const syncScheduler = new SyncRefreshScheduler({
    initialDebounceMs: 500, minCooldownMs: 8000,
    run: async () => {
      const preProjId = routerStore.projId > 0 ? routerStore.projId : (workspaceStore.activeProject?.id ?? 0);
      const tasksPaneVisible = routerStore.activePane === 'home' || routerStore.activePane === 'tasks';
      clearPendingStoreSyncTimers(preProjId, tasksPaneVisible);
      await workspaceStore.loadSnapshot().catch(() => {});
      const { projId } = resolveActiveProjectAndBot();
      if (tasksPaneVisible && projId > 0 && projId !== preProjId) tasksStore.clearPendingSyncReload(projId);
      const now = Date.now();
      const refreshDec = lastSyncDecisionsRefreshAt === 0 || now - lastSyncDecisionsRefreshAt >= 30_000;
      if (refreshDec) lastSyncDecisionsRefreshAt = now;
      const refreshProjGroups = now - lastSyncProjGroupsRefreshAt >= 30_000;
      if (refreshProjGroups) lastSyncProjGroupsRefreshAt = now;
      opts.onSyncedProject(projId);
      await Promise.allSettled([
        projId > 0 ? syncProjectConversations(projId, { skipDecisions: !refreshDec }) : Promise.resolve(),
        todosStore.refresh(),
        refreshProjGroups ? projectGroupsStore.refresh() : Promise.resolve(),
        clusterStore.nodes.some((n) => !n.isLocal && !n.online) ? clusterStore.refreshNodes() : Promise.resolve(),
      ]);
    },
  });
  return {
    syncProjectData: syncProjectConversations, bootstrapCoreData,
    scheduleSyncAppliedRefresh(): void {
      const preProjId = routerStore.projId > 0 ? routerStore.projId : (workspaceStore.activeProject?.id ?? 0);
      clearPendingStoreSyncTimers(preProjId, routerStore.activePane === 'home' || routerStore.activePane === 'tasks');
      syncScheduler.schedule();
    },
    setWindowHidden: (hidden: boolean) => syncScheduler.setHidden(hidden),
    startCoreConnections(): void {
      if (!pushStarted) {
        pushStarted = true;
        pushRouter.start();
      }
      ensureProjGroupsPushSub();
      rpcClient.connectPush();
      void bootstrapCoreData();
      void pluginsStore.refresh();
    },
    markPushStarted: () => {
      pushStarted = true;
      ensureProjGroupsPushSub();
    },
    dispose: () => {
      unsubProjGroupsPush?.();
      unsubProjGroupsPush = null;
      syncScheduler.dispose();
    },
  };
}

export function attachVoiceHotkeyLifecycle(): () => void {
  const onKeyDown = (ev: KeyboardEvent): void => {
    if (voiceHotkeyBus.isCaptureMode()) return;
    const isActiveRec = voiceHotkeyBus.isRecordingOrStarting();
    if (ev.key === 'Escape' && !ev.ctrlKey && !ev.altKey && !ev.metaKey && !ev.shiftKey && isActiveRec) {
      ev.preventDefault();
      ev.stopPropagation();
      voiceHotkeyBus.cancelActiveRecording();
      return;
    }
    if (!prefsStore.voiceHotkey || !matchVoiceHotkeyEvent(ev, prefsStore.voiceHotkey)) return;
    if (ev.repeat) {
      ev.preventDefault();
      ev.stopPropagation();
      return;
    }
    if ((ev.isComposing || ev.keyCode === 229) && !isActiveRec) return;
    if (!isActiveRec && (ev.target instanceof HTMLElement ? ev.target : null)?.closest?.('.xterm')) return;
    ev.preventDefault();
    ev.stopPropagation();
    if (!isActiveRec && (routerStore.settingsOpen || routerStore.shortcutsHelpOpen)) {
      voiceHotkeyBus.emitNotice('请先进入对话再使用语音快捷键');
      return;
    }
    voiceHotkeyBus.triggerToggle('keydown');
  };
  if (typeof window !== 'undefined') window.addEventListener('keydown', onKeyDown, true);
  const unsubGlobal = hostBridge.onVoiceHotkeyTriggered?.(() => {
    if (voiceHotkeyBus.isCaptureMode()) return;
    if (!voiceHotkeyBus.isRecordingOrStarting() && routerStore.activePane !== 'chat' && routerStore.convId > 0) routerStore.activePane = 'chat';
    voiceHotkeyBus.triggerToggle('global');
  }) ?? (() => {});
  if (!isControlOnlyHost() && prefsStore.voiceHotkeyGlobal && prefsStore.voiceHotkey) {
    void hostBridge.setVoiceGlobalShortcut?.(toElectronAccelerator(prefsStore.voiceHotkey)).then((res) => { if (!res?.ok) prefsStore.setVoiceHotkeyGlobal(false); });
  }
  return () => {
    unsubGlobal();
    if (typeof window !== 'undefined') window.removeEventListener('keydown', onKeyDown, true);
  };
}

export function setStoresDocumentHidden(hidden: boolean): void {
  for (const s of [rpcClient, presenceStore, streamStore, tasksStore, todosStore, workspaceStore, chatStore, controlPrimaryRedirector]) s.setDocumentHidden(hidden);
}

export function attachVisibilityLifecycle(opts: {
  coordinator: AppCoreCoordinator; onWindowHiddenChange: (hidden: boolean) => void;
  onResumedFromHidden: () => void; onDocHiddenChange: (hidden: boolean) => void;
}): () => void {
  let [powerHidden, tabletBgHidden, lifecycleInactive, windowBlurred, hasSynced, prevDocHidden] = [false, false, false, false, false, false];
  let tabletNativeResumed = false;
  let lastObservedDocHidden = typeof document !== 'undefined' ? Boolean(document.hidden) : false;
  const applyLifecycleInactive = (inactive: boolean): void => {
    lifecycleInactive = inactive;
    secondClock.setLifecycleInactive(inactive);
    if (typeof document !== 'undefined') {
      document.documentElement.classList.toggle('bf-lifecycle-inactive', inactive);
    }
  };
  const handleHostLifecycleState = (rawState: unknown): void => {
    const st = String(typeof rawState === 'object' && rawState !== null ? (rawState as { state?: unknown }).state : rawState ?? '').trim().toLowerCase();
    if (st === 'inactive' || st === 'paused') applyLifecycleInactive(true);
    else if (st === 'resumed' || st === 'active') applyLifecycleInactive(false);
  };
  const sync = (forceVisibleFromTablet = false): void => {
    const rawDocHidden = typeof document !== 'undefined' ? Boolean(document.hidden) : false;
    if (!rawDocHidden) tabletNativeResumed = false;
    const ignoreTransientDocHidden = forceVisibleFromTablet || tabletNativeResumed;
    const docOrPowerHidden = powerHidden || tabletBgHidden || (!ignoreTransientDocHidden && rawDocHidden);
    const visualHidden = docOrPowerHidden || (!isTouchTabletHost() && windowBlurred);
    const resumed = hasSynced && prevDocHidden && !docOrPowerHidden;
    hasSynced = true;
    prevDocHidden = docOrPowerHidden;
    opts.onDocHiddenChange(docOrPowerHidden);
    opts.onWindowHiddenChange(visualHidden);
    opts.coordinator.setWindowHidden?.(docOrPowerHidden);
    setStoresDocumentHidden(docOrPowerHidden);
    if (typeof document !== 'undefined') {
      document.documentElement.classList.toggle('bf-window-hidden', visualHidden);
      document.documentElement.classList.toggle('bf-doc-hidden', docOrPowerHidden);
    }
    if (resumed) {
      controlPrimaryRedirector.onForegroundResume();
      opts.onResumedFromHidden();
    }
  };
  const syncWith = (update: () => void, force = false): void => {
    update();
    sync(force);
  };
  const winEvents: Array<[string, EventListener]> = [
    ['blur', () => {
      if (tabletNativeResumed) return;
      if (!isTouchTabletHost() || typeof document === 'undefined' || document.hidden) syncWith(() => (windowBlurred = true));
    }],
    ['focus', () => syncWith(() => {
      windowBlurred = false;
      applyLifecycleInactive(false);
    })],
    ['bf-tablet-background', () => syncWith(() => {
      tabletBgHidden = true;
      tabletNativeResumed = false;
    })],
    ['bf-tablet-resume', () => syncWith(() => {
      tabletBgHidden = false;
      tabletNativeResumed = true;
      applyLifecycleInactive(false);
    }, true)],
    ['bf-lifecycle-state', (ev) => handleHostLifecycleState((ev as CustomEvent).detail)],
    ['pageshow', (ev) => {
      if (isTouchTabletHost() && (ev as PageTransitionEvent)?.persisted === true) {
        syncWith(() => {
          tabletBgHidden = false;
          tabletNativeResumed = true;
          applyLifecycleInactive(false);
        }, true);
      } else {
        if (typeof document === 'undefined' || !document.hidden) applyLifecycleInactive(false);
        sync(false);
      }
    }],
  ];
  const handleVis = (): void => {
    const rawDocHidden = typeof document !== 'undefined' ? Boolean(document.hidden) : false;
    const transitionedVisibleToHidden = !lastObservedDocHidden && rawDocHidden;
    lastObservedDocHidden = rawDocHidden;
    if (!rawDocHidden) {
      tabletNativeResumed = false;
      tabletBgHidden = false;
      applyLifecycleInactive(false);
    } else if (transitionedVisibleToHidden) {
      tabletNativeResumed = false;
    }
    sync(false);
  };
  const unsubPower = hostBridge.onPowerVisibility?.((hidden) => {
    powerHidden = Boolean(hidden);
    secondClock.setPowerHidden(powerHidden);
    sync(false);
  }) ?? (() => {});
  const unsubLifecycle = hostBridge.onLifecycleStateChange?.((state) => {
    handleHostLifecycleState(state);
  }) ?? (() => {});
  if (typeof document !== 'undefined') {
    document.addEventListener('visibilitychange', handleVis);
    sync(false);
  }
  if (typeof window !== 'undefined') for (const [ev, fn] of winEvents) window.addEventListener(ev, fn);
  return () => {
    unsubPower();
    unsubLifecycle();
    secondClock.setPowerHidden(false);
    secondClock.setLifecycleInactive(false);
    if (typeof document !== 'undefined') {
      document.removeEventListener('visibilitychange', handleVis);
      document.documentElement.classList.remove('bf-window-hidden', 'bf-doc-hidden', 'bf-lifecycle-inactive');
    }
    setStoresDocumentHidden(false);
    if (typeof window !== 'undefined') for (const [ev, fn] of winEvents) window.removeEventListener(ev, fn);
  };
}

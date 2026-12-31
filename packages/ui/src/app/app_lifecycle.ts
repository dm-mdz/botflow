/**
 * App store initialization and top-level lifecycle mounting.
 * Coordinates push router, shortcuts, resize observer, voice hotkey, and visibility hooks.
 * Dependency boundary: App assembly layer only.
 */
import { startFrameJankObserver } from '../lib/frame_jank_observer';
import { getViewportWidth } from '../lib/layout_responsive';
import { installShortcutBus } from '../lib/shortcuts';
import { rpcClient } from '../rpc/client';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { accountStore } from '../bindings/account.svelte';
import { acctUsageStore } from '../bindings/acct_usage.svelte';
import { catalogStore } from '../bindings/catalog.svelte';
import { chatStore } from '../bindings/chat.svelte';
import { clusterStore } from '../bindings/cluster.svelte';
import { connStore } from '../bindings/conn.svelte';
import { controlPrimaryRedirector } from '../bindings/control_primary_redirector.svelte';
import { pluginsStore } from '../bindings/plugins.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { startReconnectReconcile } from '../bindings/reconnect_reconcile';
import { routerStore, type WorkbenchTab } from '../bindings/router.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { setCrossNodeUidLookup } from '../bindings/stream_turn_helpers';
import { tasksStore } from '../bindings/tasks.svelte';
import { todosStore } from '../bindings/todos.svelte';
import { voiceAsrConfigStore } from '../bindings/voice_asr_config.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { attachBrowserCdpAutoOpen } from '../components/workbench';
import { attachAppMobileBridges } from './app_mobile_bridges';
import {
  attachVisibilityLifecycle,
  attachVoiceHotkeyLifecycle,
  type AppCoreCoordinator,
} from './app_reconnect_hooks';

export {
  createAppCoreCoordinator,
  runManualBotListRefresh,
  syncProjectConversations,
  type AppCoreCoordinator,
} from './app_reconnect_hooks';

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

function attachAppResizeObserver(
  getAppEl: () => HTMLDivElement | undefined,
  onApplyResponsiveWidth: (width: number) => void,
): () => void {
  const handleResize = (): void => {
    onApplyResponsiveWidth(getViewportWidth(getAppEl()));
  };
  let resizeObs: ResizeObserver | null = null;
  const appEl = getAppEl();
  if (typeof ResizeObserver !== 'undefined' && appEl) {
    resizeObs = new ResizeObserver((entries) => {
      const w = entries[0]?.contentRect.width ?? getViewportWidth(getAppEl());
      onApplyResponsiveWidth(w);
    });
    resizeObs.observe(appEl);
  }
  if (typeof window !== 'undefined') {
    window.addEventListener('resize', handleResize);
    handleResize();
  }
  return () => {
    resizeObs?.disconnect();
    if (typeof window !== 'undefined') window.removeEventListener('resize', handleResize);
  };
}

export function mountAppLifecycle(opts: MountAppLifecycleOptions): () => void {
  const { coordinator } = opts;
  controlPrimaryRedirector.attachCoordinator(coordinator);
  controlPrimaryRedirector.start();
  coordinator.markPushStarted();
  pushRouter.start();

  if (!opts.needsInitialPair) {
    void accountStore.refresh();
    void pluginsStore.refresh();
  }

  const unsubSnap = pushRouter.onSnapshot((snap) => workspaceStore.applySnapshot(snap));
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
    if (state !== 'connected') return;
    if (windowHidden) { pendingBootstrapOnResume = true; return; }
    void coordinator.bootstrapCoreData();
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
    'shortcuts.help': () => { routerStore.shortcutsHelpOpen = !routerStore.shortcutsHelpOpen; },
  });
  const unsubVoiceHotkey = attachVoiceHotkeyLifecycle();
  const unsubVisibility = attachVisibilityLifecycle({
    coordinator,
    onWindowHiddenChange: opts.onWindowHiddenChange,
    onDocHiddenChange: (hidden) => { windowHidden = hidden; },
    onResumedFromHidden: () => {
      if (pendingBootstrapOnResume) {
        pendingBootstrapOnResume = false;
        void coordinator.bootstrapCoreData();
      }
    },
  });
  const unsubResize = attachAppResizeObserver(opts.getAppEl, opts.onApplyResponsiveWidth);
  const unsubReconcile = startReconnectReconcile();
  const unsubMobileBridges = attachAppMobileBridges({
    coordinator,
    onWindowHiddenChange: opts.onWindowHiddenChange,
  });

  if (!opts.needsInitialPair) {
    rpcClient.connectPush();
    if (windowHidden) pendingBootstrapOnResume = true;
    else void coordinator.bootstrapCoreData();
  }

  return () => {
    controlPrimaryRedirector.stop();
    controlPrimaryRedirector.attachCoordinator(null);
    coordinator.dispose();
    unsubResize();
    unsubSnap();
    unsubSyncDev();
    unsubBrowserCdp();
    unsubConn();
    unsubReconcile();
    stopJankObserver();
    unsubShortcuts();
    unsubVoiceHotkey();
    unsubVisibility();
    unsubMobileBridges();
    pushRouter.stop();
    rpcClient.disconnectPush();
  };
}

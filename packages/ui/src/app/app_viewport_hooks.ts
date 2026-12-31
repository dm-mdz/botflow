/**
 * Viewport metrics, responsive pane handlers, and pairing helpers for App.svelte.
 * Keeps root App shell assembly focused on lifecycle wiring and top-level routing.
 */
import {
  getViewportWidth,
  openWorkbenchWithMutualYield,
  resolveResponsivePaneState,
  toggleSidebarWithMutualYield,
  toggleWorkbenchWithMutualYield,
} from '../lib/layout_responsive';
import {
  applyControlHostCredentials,
  getHostFormFactor,
  hostBridge,
  isControlOnlyHost,
  type NativePairResult,
  type ViewportMetricsPayload,
} from '../rpc/host_bridge';
import { pushRouter } from '../rpc/push_router';
import { accountStore } from '../bindings/account.svelte';
import { chatStore } from '../bindings/chat.svelte';
import { connStore } from '../bindings/conn.svelte';
import { controlPrimaryRedirector } from '../bindings/control_primary_redirector.svelte';
import { pluginsStore } from '../bindings/plugins.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { routerStore, type WorkbenchTab } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { DEFAULT_PHONE_METRICS } from '../shells/compact/compact_types';
import { openOrCreateBotConv } from './app_actions';
import type { createAppShellState } from './app_state.svelte';
import type { AppCoreCoordinator } from './app_lifecycle';
import { subscribeViewportDomAdapter } from './viewport_dom_adapter';

export type AppShellState = ReturnType<typeof createAppShellState>;

export function createInitialViewportMetrics(): ViewportMetricsPayload {
  const w = typeof window !== 'undefined' ? window.innerWidth : 1280;
  const h = typeof window !== 'undefined' ? window.innerHeight : 800;
  const hostFormFactor = getHostFormFactor();
  return {
    ...DEFAULT_PHONE_METRICS,
    width: w,
    height: h,
    formFactor: isControlOnlyHost()
      ? hostFormFactor === 'desktop'
        ? 'phone'
        : hostFormFactor
      : 'desktop',
    sizeClass: typeof window !== 'undefined' && Math.min(w, h) < 600 ? 'compact' : 'regular',
    orientation: typeof window !== 'undefined' && h > w ? 'portrait' : 'landscape',
  };
}

export function attachViewportMetricsListeners(
  getCurrent: () => ViewportMetricsPayload,
  onUpdate: (next: ViewportMetricsPayload) => void,
): () => void {
  const unsubBridge =
    hostBridge.onViewportMetrics?.((next) => {
      const cur = getCurrent();
      const w = Number.isFinite(next.width) ? next.width : cur.width;
      const h = Number.isFinite(next.height) ? next.height : cur.height;
      onUpdate({
        ...next,
        width: w,
        height: h,
        orientation: next.orientation ?? (h > w ? 'portrait' : 'landscape'),
      });
    }) ?? (() => {});

  const unsubDomAdapter = subscribeViewportDomAdapter({
    isControlOnly: isControlOnlyHost(),
    onChange: (snap) => {
      const cur = getCurrent();
      onUpdate({
        ...cur,
        width: snap.width,
        height: snap.height,
        orientation: snap.orientation,
        sizeClass: snap.sizeClass,
        folded: snap.folded,
        formFactor: snap.formFactor,
        safeAreaTop: snap.hasSafeAreaPatch ? snap.safeAreaTop : cur.safeAreaTop,
        safeAreaBottom: snap.hasSafeAreaPatch ? snap.safeAreaBottom : cur.safeAreaBottom,
        safeAreaLeft: snap.hasSafeAreaPatch ? snap.safeAreaLeft : cur.safeAreaLeft,
        safeAreaRight: snap.hasSafeAreaPatch ? snap.safeAreaRight : cur.safeAreaRight,
        keyboardHeight: snap.keyboardInsetPx,
      });
    },
  });
  return () => {
    unsubBridge();
    unsubDomAdapter();
  };
}

export function handleAppPairSuccess(
  res: NativePairResult,
  coordinator: AppCoreCoordinator,
): void {
  routerStore.closePairGuide();
  coordinator.markPushStarted?.();
  pushRouter.start();
  if (res?.apiBaseUrl && res?.authToken) {
    const wsUrl =
      res.wsUrl || `${res.apiBaseUrl.replace(/^http/i, 'ws').replace(/\/+$/, '')}/ws`;
    applyControlHostCredentials({
      apiBaseUrl: res.apiBaseUrl,
      wsUrl,
      authToken: res.authToken,
      primaryDeviceName: res.primaryDeviceName,
    });
    void accountStore.recordPairedControlAccount({
      apiBaseUrl: res.apiBaseUrl,
      wsUrl,
      authToken: res.authToken,
      accountName: res.accountName,
      primaryDeviceId: res.primaryDeviceId,
      primaryDeviceName: res.primaryDeviceName,
      spkiFingerprint: res.spkiFingerprint,
    }).catch(() => undefined);
    connStore.notifyCredentialsChanged();
    void pluginsStore.refresh().catch(() => undefined);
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
  connStore.notifyCredentialsChanged();
  coordinator.startCoreConnections();
}

export function createResponsivePaneHandlers(getAppEl: () => HTMLDivElement | undefined) {
  const applyPaneState = (next: { sidebarOpen: boolean; workbenchOpen: boolean }): void => {
    if (next.workbenchOpen !== routerStore.workbenchOpen) {
      routerStore.workbenchOpen = next.workbenchOpen;
    }
    if (next.sidebarOpen !== prefsStore.sidebarOpen) {
      prefsStore.setSidebarOpen(next.sidebarOpen);
    }
  };
  const currentState = () => ({
    sidebarOpen: prefsStore.sidebarOpen,
    workbenchOpen: routerStore.workbenchOpen,
  });
  return {
    applyResponsiveWidth: (width: number): void =>
      applyPaneState(resolveResponsivePaneState(width, currentState())),
    handleToggleSidebar: (): void =>
      applyPaneState(toggleSidebarWithMutualYield(getViewportWidth(getAppEl()), currentState())),
    handleToggleWorkbench: (): void =>
      applyPaneState(toggleWorkbenchWithMutualYield(getViewportWidth(getAppEl()), currentState())),
    handleOpenWorkbenchTab: (tab: WorkbenchTab): void => {
      applyPaneState(openWorkbenchWithMutualYield(getViewportWidth(getAppEl()), currentState()));
      routerStore.openWorkbenchTab(tab);
    },
  };
}

export function createDirectBotConversation(
  shell: AppShellState,
  openConvFn: typeof openOrCreateBotConv = openOrCreateBotConv,
): void {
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
  void openConvFn(pid, primaryBot).then((convId) => {
    routerStore.projId = pid;
    routerStore.selectedBotId = primaryBot.id;
    routerStore.homeScopeAll = false;
    routerStore.convId = convId;
    routerStore.navigate('chat');
    void chatStore.loadHistory(convId).catch(() => undefined);
  });
}

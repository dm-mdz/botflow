/**
 * App-layer wiring for mobile canonical native bridges (T3-R2-S2 / #41788):
 * - notif.local + onNotificationTap: dispatch OS approval notifications & deep-link on tap
 * - system.networkType + onNetworkTypeChange: offline surfacing & online reconnect probe
 * - lifecycle.state + onLifecycleStateChange: inactive RETAINS remote desk, paused triggers <100ms emergencyKill
 */
import { rpcClient } from '../rpc/client';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { clusterStore } from '../bindings/cluster.svelte';
import { connStore } from '../bindings/conn.svelte';
import { controlPrimaryRedirector } from '../bindings/control_primary_redirector.svelte';
import { remoteDeskStore } from '../bindings/remote_desk.svelte';
import { routerStore } from '../bindings/router.svelte';
import { todosStore } from '../bindings/todos.svelte';
import {
  queryNativeLifecycleState,
  queryNativeNetworkType,
  sendNativeLocalNotif,
  subscribeNativeLifecycle,
  subscribeNativeNetworkType,
  subscribeNativeNotificationTap,
  type HostLifecycleTransition,
  type LocalNotificationRequest,
  type NativeNotifTapPayload,
  type NetworkTypeKind,
} from '../bindings/actions/mobile_bridge_actions';
import { approvalSelection } from './approval_selection.svelte';
import { hostBridge, isControlOnlyHost } from './host_platform_adapter';
import type { AppCoreCoordinator } from './app_reconnect_hooks';

export interface AppMobileBridgesOptions {
  readonly coordinator?: Pick<AppCoreCoordinator, 'bootstrapCoreData'>;
  readonly onWindowHiddenChange?: (hidden: boolean) => void;
  readonly onNotifFallback?: (reason: 'unsupported_on_host' | 'permission_denied', todoId: string) => void;
  readonly forceEnableLocalNotif?: boolean;
}

const NOTIF_ELIGIBLE_KINDS = new Set(['approval', 'decision', 'takeover', 'secure_store', 'question']);
const CLOSED_TODO_STATES = new Set(['answered', 'resolved', 'closed', 'cancelled', 'expired', 'denied']);

function parseTodoPushForNotif(payload: Record<string, unknown>): {
  id: string;
  title: string;
  body: string;
  projId: number;
  convId: number;
} | null {
  const ev = String(payload.event ?? payload.type ?? '').trim().toLowerCase();
  if (ev.includes('closed') || ev.includes('answered') || ev.includes('resolved') || ev.includes('delete')) {
    return null;
  }
  const raw =
    payload.todo && typeof payload.todo === 'object'
      ? (payload.todo as Record<string, unknown>)
      : payload;
  const status = String(raw.status ?? payload.status ?? '').trim().toLowerCase();
  if (status && CLOSED_TODO_STATES.has(status)) return null;
  const kind = String(raw.kind ?? payload.kind ?? '').trim().toLowerCase();
  if (kind && !NOTIF_ELIGIBLE_KINDS.has(kind)) return null;
  const id = String(raw.todo_id ?? raw.id ?? payload.todo_id ?? payload.id ?? '').trim();
  if (!id) return null;
  const title = String(raw.title ?? payload.title ?? '').trim() || 'BotFlow 待审批提醒';
  const body = String(raw.detail ?? raw.description ?? payload.detail ?? '').trim() || title;
  const projId = Number(raw.proj_id ?? payload.proj_id ?? 0) || 0;
  const convId = Number(raw.conv_id ?? payload.conv_id ?? 0) || 0;
  return { id, title, body, projId, convId };
}

function extractRouteApprovalId(rawRoute: unknown): string {
  if (typeof rawRoute !== 'string') return '';
  const trimmed = rawRoute.trim();
  if (!trimmed) return '';
  if (trimmed.startsWith('approvals:')) {
    return trimmed.slice('approvals:'.length).trim();
  }
  if (trimmed.startsWith('approvals/')) {
    return trimmed.slice('approvals/'.length).trim();
  }
  return '';
}

function readTrimmedString(obj: Record<string, unknown> | undefined, key: string): string {
  if (!obj) return '';
  const val = obj[key];
  return typeof val === 'string' ? val.trim() : '';
}

export function resolveTappedApprovalId(payload: NativeNotifTapPayload): string {
  const raw = payload.raw as Record<string, unknown> | undefined;
  const extended = payload as unknown as Record<string, unknown>;
  const direct =
    readTrimmedString(extended, 'approvalId') ||
    readTrimmedString(extended, 'approval_id') ||
    (payload.todoId ?? '').trim() ||
    readTrimmedString(raw, 'approvalId') ||
    readTrimmedString(raw, 'approval_id') ||
    readTrimmedString(raw, 'todoId') ||
    readTrimmedString(raw, 'todo_id') ||
    (payload.id ?? '').trim() ||
    readTrimmedString(raw, 'id');
  if (direct) return direct;
  return (
    extractRouteApprovalId(payload.routeHint) ||
    extractRouteApprovalId(payload.route) ||
    extractRouteApprovalId(raw?.routeHint) ||
    extractRouteApprovalId(raw?.route_hint) ||
    extractRouteApprovalId(raw?.route)
  );
}

function navigateToTappedNotification(payload: NativeNotifTapPayload): void {
  const targetId = resolveTappedApprovalId(payload);
  const matchedTodo = targetId
    ? todosStore.items.find((item) => String(item.id) === targetId)
    : undefined;
  const projId = payload.projId || matchedTodo?.projId || 0;
  const convId = payload.convId || matchedTodo?.convId || 0;
  const explicitApprovalsRoute = (payload.route ?? '').trim() === '/approvals';
  if (projId > 0) routerStore.projId = projId;

  if ((targetId || explicitApprovalsRoute) && approvalSelection.hasRouteListeners) {
    routerStore.notificationsOpen = false;
    routerStore.navigate('tasks');
    if (targetId) {
      approvalSelection.setSelectedApprovalId(targetId);
    } else {
      approvalSelection.requestOpenApprovals();
    }
    return;
  }

  if (targetId) {
    approvalSelection.setSelectedApprovalId(targetId);
  }
  if (!explicitApprovalsRoute && convId > 0) {
    routerStore.convId = convId;
    routerStore.navigate('chat');
  } else {
    routerStore.navigate('tasks');
  }
  routerStore.notificationsOpen = true;
}

function handleNetworkStateUpdate(
  nextType: NetworkTypeKind,
  prevType: NetworkTypeKind,
  coordinator?: Pick<AppCoreCoordinator, 'bootstrapCoreData'>,
): void {
  if (nextType === 'none') {
    connStore.status = 'offline';
    connStore.bannerMessage = '网络已断开，等待恢复连接';
    return;
  }
  if (nextType === 'wifi' || nextType === 'cellular' || nextType === 'ethernet') {
    const recoveredFromOffline = prevType === 'none' || connStore.status !== 'connected';
    if (recoveredFromOffline) {
      connStore.reconnectNow();
      rpcClient.reconnectNow();
    } else if (coordinator) {
      void coordinator.bootstrapCoreData().catch(() => undefined);
    }
  }
}

function handleLifecycleStateTransition(
  state: HostLifecycleTransition,
  onWindowHiddenChange?: (hidden: boolean) => void,
): void {
  if (state === 'inactive') {
    // BF-793 / B1 §4.1: inactive (notification shade / incoming call / app switcher)
    // MUST retain active remote desk session & audio focus with ZERO emergencyKill.
    return;
  }
  if (state === 'paused') {
    // True background / lock screen: immediate <100ms emergencyKill of active remote desk session.
    controlPrimaryRedirector.setDocumentHidden(true);
    onWindowHiddenChange?.(true);
    void hostBridge.nativeRemoteDesk?.sendReleaseAll?.().catch(() => undefined);
    void hostBridge.nativeRemoteDesk?.closeSession?.('paused_emergency_kill').catch(() => undefined);
    if (remoteDeskStore.state.afarSessionId) {
      const localId = clusterStore.status.localDeviceId || 'mobile';
      void remoteDeskStore.closeStandaloneAfar(localId, 'paused_emergency_kill').catch(() => undefined);
    }
    return;
  }
  // resumed (including inactive -> resumed from Control Center / incoming call)
  controlPrimaryRedirector.setDocumentHidden(false);
  onWindowHiddenChange?.(false);
  rpcClient.nudgeOnForeground({ forceProbe: true });
  if (connStore.status !== 'connected') {
    connStore.reconnectNow();
  }
}

export function attachAppMobileBridges(opts: AppMobileBridgesOptions = {}): () => void {
  const sentNotifIds = new Set<string>();
  let lastNetType: NetworkTypeKind = 'unknown';

  const unsubTodoNotif = pushRouter.onTopic(TOPICS.TOPIC_TODO, (payload) => {
    if (!opts.forceEnableLocalNotif && !isControlOnlyHost()) return;
    const item = parseTodoPushForNotif(payload);
    if (!item || sentNotifIds.has(item.id)) return;
    sentNotifIds.add(item.id);
    if (sentNotifIds.size > 200) sentNotifIds.clear();
    const routeHint = `approvals:${item.id}`;
    const reqPayload: LocalNotificationRequest & {
      readonly approvalId: string;
      readonly todoId: string;
      readonly route: string;
    } = {
      id: item.id,
      approvalId: item.id,
      todoId: item.id,
      title: item.title,
      body: item.body,
      route: '/approvals',
      routeHint,
      ...(item.projId > 0 ? { projId: item.projId } : {}),
      ...(item.convId > 0 ? { convId: item.convId } : {}),
    };
    void sendNativeLocalNotif(reqPayload).then((res) => {
      if (!res.ok && (res.errorCode === 'unsupported_on_host' || res.errorCode === 'permission_denied')) {
        approvalSelection.setNotifFallback({
          reason: res.errorCode,
          approvalId: item.id,
          title: item.title,
          atMs: Date.now(),
        });
        opts.onNotifFallback?.(res.errorCode, item.id);
      }
    });
  });

  const unsubNotifTap = subscribeNativeNotificationTap((payload) => {
    navigateToTappedNotification(payload);
  });

  void queryNativeNetworkType().then((res) => {
    if (!res.ok) return;
    const prev = lastNetType;
    lastNetType = res.data.networkType;
    if (res.data.networkType === 'none') {
      handleNetworkStateUpdate('none', prev, opts.coordinator);
    }
  });

  const unsubNet = subscribeNativeNetworkType((nextType) => {
    const prev = lastNetType;
    lastNetType = nextType;
    handleNetworkStateUpdate(nextType, prev, opts.coordinator);
  });

  void queryNativeLifecycleState().then((res) => {
    if (res.ok && res.data.state === 'paused') {
      handleLifecycleStateTransition('paused', opts.onWindowHiddenChange);
    }
  });

  const unsubLifecycle = subscribeNativeLifecycle((state) => {
    handleLifecycleStateTransition(state, opts.onWindowHiddenChange);
  });

  return () => {
    unsubTodoNotif();
    unsubNotifTap.unsubscribe();
    unsubNet.unsubscribe();
    unsubLifecycle.unsubscribe();
  };
}

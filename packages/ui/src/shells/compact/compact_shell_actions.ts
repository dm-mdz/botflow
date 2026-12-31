/** Remote takeover & preview URL dispatch helpers for CompactShell (BF-ARCH-05 / BF-1031). */
import { isControlOnlyHost } from '../../app/host_platform_adapter';
import { hasNativePreviewWebView, openHostPathSafe, validatePreviewUrl, type ViewportMetricsPayload } from '../../bindings/actions/chat_rpc_actions';
import { clusterStore } from '../../bindings/cluster.svelte';
import { remoteDeskStore } from '../../bindings/remote_desk.svelte';
import { todosStore, type TodoItem } from '../../bindings/todos.svelte';
import { isFollowerOrRemotePrimaryHost, isRemoteLoopbackLink, openRemoteTargetPreview, type RemotePreviewMintContext } from '../../components/common';
import type { PhoneTakeoverRequest } from './compact_types';

function openValidatedPreviewUrl(rawUrl: string, title: string | undefined, onOpenPreviewUrl?: (url: string, title?: string) => void): void {
  const check = validatePreviewUrl(rawUrl);
  if (!check.ok || !check.normalizedUrl) return;
  if (onOpenPreviewUrl) return onOpenPreviewUrl(check.normalizedUrl, title);
  if (hasNativePreviewWebView()) void remoteDeskStore.openPreviewUrl({ url: check.normalizedUrl, title, presentation: 'sheet' }).catch(() => undefined);
  else void openHostPathSafe(check.normalizedUrl).catch(() => undefined);
}

export function dispatchCompactPreviewUrl(
  rawUrl: string, title: string | undefined,
  onOpenPreviewUrl?: (url: string, title?: string) => void, ctx?: RemotePreviewMintContext,
): void {
  const clean = rawUrl.trim();
  const remoteLoopback = isRemoteLoopbackLink(clean, { isControlOnly: isControlOnlyHost(), isFollowerOrRemote: isFollowerOrRemotePrimaryHost() });
  if (/^file:\/\//i.test(clean) || remoteLoopback) {
    void openRemoteTargetPreview(clean, ctx, { title, onOpenPreviewUrl: (mintedUrl, t) => openValidatedPreviewUrl(mintedUrl, t, onOpenPreviewUrl) }).catch(() => undefined);
    return;
  }
  openValidatedPreviewUrl(clean, title, onOpenPreviewUrl);
}

export function beginCompactTodoTakeover(todo: TodoItem, activeProjId: number): PhoneTakeoverRequest {
  const peerId = clusterStore.status.primaryDeviceId || 'primary';
  const hostName = clusterStore.status.primaryDeviceName || peerId;
  remoteDeskStore.beginCdpTakeover({
    projId: todo.projId || activeProjId, tabId: todo.scopePattern || 'tab_1',
    todoId: String(todo.id), peerId, hostDeviceName: hostName, reason: todo.detail || todo.title,
  });
  void remoteDeskStore.refreshHostCapability(peerId).catch(() => undefined);
  return { todoId: String(todo.id), projId: todo.projId || activeProjId, deviceId: peerId };
}

export function beginCompactTodoTakeoverById(todoId: string, projId: number, activeProjId: number): PhoneTakeoverRequest {
  const matched = todosStore.items.find((it) => String(it.id) === todoId);
  if (matched) return beginCompactTodoTakeover(matched, activeProjId);
  const peerId = clusterStore.status.primaryDeviceId || 'primary';
  remoteDeskStore.beginCdpTakeover({ projId, tabId: 'tab_1', todoId, peerId, hostDeviceName: clusterStore.status.primaryDeviceName || peerId, reason: '' });
  return { todoId, projId, deviceId: peerId };
}

export function launchCompactRemoteDesk(opts: {
  deviceId: string; activeProjId: number; hasTakeoverSlot: boolean;
  viewerDeviceId: string; viewerName: string; metrics: ViewportMetricsPayload;
}): PhoneTakeoverRequest {
  const req: PhoneTakeoverRequest = { todoId: '', projId: opts.activeProjId, deviceId: opts.deviceId };
  if (opts.hasTakeoverSlot) return req;
  const node = clusterStore.nodes.find((n) => n.deviceId === opts.deviceId);
  void remoteDeskStore.openAfarRemoteDesk({
    targetDeviceId: opts.deviceId, hostDeviceName: node?.name || opts.deviceId,
    viewerDeviceId: opts.viewerDeviceId, viewerName: opts.viewerName, viewerFormFactor: 'phone',
    rect: {
      x: 0, y: Math.round(opts.metrics.safeAreaTop + 48),
      width: Math.max(320, Math.round(opts.metrics.width)),
      height: Math.max(240, Math.round(opts.metrics.height - opts.metrics.safeAreaTop - opts.metrics.safeAreaBottom - 96)),
    },
  }).catch(() => undefined);
  return req;
}

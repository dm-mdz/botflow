/**
 * Canonical single-SSOT bindings facade for the 6 native mobile host bridges (`v3:201`).
 * Thin pass-through over `@botflow/core/transport` `createMobileSixBridgeClient(getRawHostApi())`
 * so all UI layers (`l3_shared`, `l3_wide`, `l3_compact`, `app`) stay 100% BF-ARCH-21 compliant.
 */
import { MAX_INLINE_UPLOAD_BYTES } from '@botflow/core/state/chat';
export {
  MAX_INLINE_UPLOAD_BYTES, resolveConfirmedExecutorDeviceId, resolveMobilePickDeliveryTarget,
} from '@botflow/core/state/chat';
import {
  createMobileSixBridgeClient, type HostLifecycleTransition, type LocalNotificationRequest,
  type MediaPickDeliveryTarget, type MediaPickUploadReceipt, type MediaPickUploadRequest,
  type MobileBridgeCapabilitySnapshot, type MobileBridgeErrorCode, type MobileBridgeOp,
  type MobileBridgeRecoverableAction, type MobileBridgeResult, type MobileBridgeSubscription,
  type MobileNotificationTapPayload, type NetworkTypeKind, type NotificationTapPayload,
  type QrScanPayload, type SystemShareRequest,
} from '@botflow/core/transport';
import { getCoreEndpoints, getRawHostApi } from '../../rpc/host_bridge';

export * from './mobile_bridge_ui_helpers';
export type NativeNotifTapPayload = MobileNotificationTapPayload;
export type {
  HostLifecycleTransition, LocalNotificationRequest, MediaPickDeliveryTarget,
  MediaPickUploadReceipt, MediaPickUploadRequest, MobileBridgeCapabilitySnapshot,
  MobileBridgeErrorCode, MobileBridgeOp, MobileBridgeRecoverableAction, MobileBridgeResult,
  MobileBridgeSubscription, MobileNotificationTapPayload, NetworkTypeKind,
  NotificationTapPayload, QrScanPayload, SystemShareRequest,
};

function getClient() {
  return createMobileSixBridgeClient(getRawHostApi());
}

export function getMobileBridgeCapabilities(): MobileBridgeCapabilitySnapshot {
  return getClient().capabilitySnapshot;
}

export function hasNativeQrBridge(): boolean {
  return getClient().capabilitySnapshot.supportedOps['qr.scan'];
}

export function resolveNativeMediaUploadEndpoint(projId: number): {
  uploadUrl: string;
  authToken?: string;
} {
  const { apiBaseUrl, authToken } = getCoreEndpoints();
  const base = (apiBaseUrl || '').trim().replace(/\/+$/, '');
  const query = projId > 0 ? `?proj_id=${encodeURIComponent(String(projId))}` : '';
  const uploadUrl = base ? `${base}/file/upload${query}` : `/file/upload${query}`;
  return authToken ? { uploadUrl, authToken } : { uploadUrl };
}

export function scanNativeQr(
  nowMsOrOpts?: number | Record<string, unknown>,
): Promise<MobileBridgeResult<QrScanPayload>> {
  return getClient().scanQr(nowMsOrOpts);
}

export function pickAndUploadNativeMedia(
  req: MediaPickUploadRequest & { readonly projId?: number },
): Promise<MobileBridgeResult<MediaPickUploadReceipt>> {
  if (req.deliveryTarget === 'inline_base64') {
    return getClient().pickAndUploadMedia({
      accept: req.accept ?? 'any',
      multiple: req.multiple ?? false,
      ...(req.source ? { source: req.source } : {}),
      deliveryTarget: 'inline_base64',
      maxInlineBytes: req.maxInlineBytes ?? MAX_INLINE_UPLOAD_BYTES,
    });
  }
  if (req.uploadUrl === undefined && req.projId !== undefined) {
    const { uploadUrl, authToken } = resolveNativeMediaUploadEndpoint(req.projId);
    return getClient().pickAndUploadMedia({
      accept: req.accept ?? 'any',
      multiple: req.multiple ?? false,
      ...(req.source ? { source: req.source } : {}),
      ...(req.deliveryTarget ? { deliveryTarget: req.deliveryTarget } : {}),
      ...(req.maxInlineBytes !== undefined ? { maxInlineBytes: req.maxInlineBytes } : {}),
      uploadUrl,
      ...(req.authToken ?? authToken ? { authToken: req.authToken ?? authToken } : {}),
    });
  }
  return getClient().pickAndUploadMedia(req);
}

export function shareNativeSystem(
  req: SystemShareRequest,
): Promise<MobileBridgeResult<{ shared: true }>> {
  return getClient().shareSystem(req);
}

export function sendNativeLocalNotif(
  req: LocalNotificationRequest,
): Promise<MobileBridgeResult<{ delivered: true }>> {
  return getClient().notifyLocal(req);
}

export function queryNativeNetworkType(): Promise<
  MobileBridgeResult<{ networkType: NetworkTypeKind }>
> {
  return getClient().getNetworkType();
}

export function queryNativeLifecycleState(): Promise<
  MobileBridgeResult<{ state: HostLifecycleTransition }>
> {
  return getClient().getLifecycleState();
}

export function subscribeNativeNetworkType(
  cb: (networkType: NetworkTypeKind) => void,
): MobileBridgeSubscription {
  return getClient().subscribeNetworkType(cb);
}

export function subscribeNativeLifecycle(
  cb: (state: HostLifecycleTransition) => void,
): MobileBridgeSubscription {
  return getClient().subscribeLifecycleState(cb);
}

export function subscribeNativeNotificationTap(
  cb: (payload: MobileNotificationTapPayload) => void,
): MobileBridgeSubscription {
  return getClient().subscribeNotificationTap(cb);
}

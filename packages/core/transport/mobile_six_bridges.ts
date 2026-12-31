import type { BfUnifiedHostApi } from './host_bridge_types';
import { normalizeHostPlatformKind } from './host_bridge';
import {
  classifyMobileBridgeError,
  makeUnsupportedBridgeFailure,
  MOBILE_BRIDGE_RECOVERY_BY_OP,
  normalizeLifecycleValue,
  normalizeMobileBridgeResult,
  normalizeNetworkTypeValue,
  normalizeNotifTapPayload,
  type HostLifecycleTransition,
  type LocalNotificationRequest,
  type MediaPickUploadReceipt,
  type MediaPickUploadRequest,
  type MobileBridgeCapabilitySnapshot,
  type MobileBridgeFailure,
  type MobileBridgeOp,
  type MobileBridgeResult,
  type MobileBridgeSubscription,
  type MobileNotificationTapPayload,
  type NetworkTypeKind,
  type QrScanPayload,
  type SystemShareRequest,
} from './mobile_six_bridges_types';

export * from './mobile_six_bridges_types';

interface ResolvedSixBridgeHandlers {
  readonly scanQr?: (opts?: Record<string, unknown>) => Promise<unknown>;
  readonly pickAndUploadMedia?: (req: Record<string, unknown>) => Promise<unknown>;
  readonly shareSystem?: (req: Record<string, unknown>) => Promise<unknown>;
  readonly notifyLocal?: (req: Record<string, unknown>) => Promise<unknown>;
  readonly getNetworkType?: () => Promise<unknown>;
  readonly getLifecycleState?: () => Promise<unknown>;
  readonly onNetworkTypeChange?: (cb: (networkType: unknown) => void) => () => void;
  readonly onLifecycleState?: (cb: (state: unknown) => void) => () => void;
  readonly onNotificationTap?: (cb: (payload: Record<string, unknown>) => void) => () => void;
}

/**
 * Resolves handlers from BOTH nested `raw.mobileSixBridges.*` AND flat `bf_mobile_host_shim.js`
 * (`window.bfHost` / `window.botflow`) methods so zero ops degrade to `unsupported_on_host`.
 */
function resolveSixBridgeHandlers(raw?: BfUnifiedHostApi): ResolvedSixBridgeHandlers {
  const nested = raw?.mobileSixBridges;
  return {
    scanQr:
      typeof raw?.qrScan === 'function'
        ? (opts) => raw.qrScan!(opts)
        : typeof nested?.scanQr === 'function'
          ? (opts) => nested.scanQr!(opts)
          : undefined,
    pickAndUploadMedia:
      typeof raw?.mediaPickAndUpload === 'function'
        ? (req) => raw.mediaPickAndUpload!(req)
        : typeof nested?.pickAndUploadMedia === 'function'
          ? (req) => nested.pickAndUploadMedia!(req)
          : undefined,
    shareSystem:
      typeof raw?.systemShare === 'function'
        ? (req) => raw.systemShare!(req)
        : typeof nested?.shareSystem === 'function'
          ? (req) => nested.shareSystem!(req)
          : undefined,
    notifyLocal:
      typeof raw?.notifLocal === 'function'
        ? (req) => raw.notifLocal!(req)
        : typeof nested?.notifyLocal === 'function'
          ? (req) => nested.notifyLocal!(req)
          : undefined,
    getNetworkType:
      typeof raw?.systemNetworkType === 'function'
        ? () => raw.systemNetworkType!()
        : typeof nested?.getNetworkType === 'function'
          ? () => nested.getNetworkType!()
          : undefined,
    getLifecycleState:
      typeof raw?.lifecycleState === 'function'
        ? () => raw.lifecycleState!()
        : typeof nested?.getLifecycleState === 'function'
          ? () => nested.getLifecycleState!()
          : undefined,
    onNetworkTypeChange:
      typeof raw?.onNetworkTypeChange === 'function'
        ? (cb) => raw.onNetworkTypeChange!(cb)
        : typeof nested?.onNetworkTypeChange === 'function'
          ? (cb) => nested.onNetworkTypeChange!(cb)
          : undefined,
    onLifecycleState:
      typeof raw?.onLifecycleStateChange === 'function'
        ? (cb) => raw.onLifecycleStateChange!(cb)
        : typeof nested?.onLifecycleState === 'function'
          ? (cb) => nested.onLifecycleState!(cb)
          : undefined,
    onNotificationTap:
      typeof raw?.onNotificationTap === 'function'
        ? (cb) => raw.onNotificationTap!(cb)
        : typeof nested?.onNotificationTap === 'function'
          ? (cb) => nested.onNotificationTap!(cb)
          : undefined,
  };
}

export function buildMobileBridgeCapabilitySnapshot(
  raw?: BfUnifiedHostApi,
): MobileBridgeCapabilitySnapshot {
  const platform = normalizeHostPlatformKind(raw?.hostPlatform);
  const isControlOnly =
    raw?.isControlOnly === true ||
    platform === 'ios' ||
    platform === 'android' ||
    platform === 'harmonyos';
  const h = resolveSixBridgeHandlers(raw);
  return {
    platform,
    isControlOnly,
    supportedOps: {
      'qr.scan': typeof h.scanQr === 'function',
      'media.pickAndUpload': typeof h.pickAndUploadMedia === 'function',
      'system.share': typeof h.shareSystem === 'function',
      'notif.local': typeof h.notifyLocal === 'function',
      'system.networkType': typeof h.getNetworkType === 'function',
      'lifecycle.state':
        typeof h.onLifecycleState === 'function' || typeof h.getLifecycleState === 'function',
    },
  };
}

export interface MobileSixBridgeClient {
  readonly capabilitySnapshot: MobileBridgeCapabilitySnapshot;
  scanQr(nowMsOrOpts?: number | Record<string, unknown>): Promise<MobileBridgeResult<QrScanPayload>>;
  pickAndUploadMedia(req: MediaPickUploadRequest): Promise<MobileBridgeResult<MediaPickUploadReceipt>>;
  shareSystem(req: SystemShareRequest): Promise<MobileBridgeResult<{ shared: true }>>;
  notifyLocal(req: LocalNotificationRequest): Promise<MobileBridgeResult<{ delivered: true }>>;
  getNetworkType(): Promise<MobileBridgeResult<{ networkType: NetworkTypeKind }>>;
  getLifecycleState(): Promise<MobileBridgeResult<{ state: HostLifecycleTransition }>>;
  subscribeNetworkType(cb: (networkType: NetworkTypeKind) => void): MobileBridgeSubscription;
  subscribeLifecycleState(cb: (state: HostLifecycleTransition) => void): MobileBridgeSubscription;
  subscribeNotificationTap(cb: (payload: MobileNotificationTapPayload) => void): MobileBridgeSubscription;
}

function catchBridgeError(op: MobileBridgeOp, err: unknown): MobileBridgeFailure {
  const msg = err instanceof Error ? err.message : String(err);
  const code = classifyMobileBridgeError('', msg);
  return {
    ok: false,
    op,
    errorCode: code,
    message: msg,
    recoverableAction: code === 'permission_denied' ? 'open_os_settings' : MOBILE_BRIDGE_RECOVERY_BY_OP[op],
  };
}

export function createMobileSixBridgeClient(raw?: BfUnifiedHostApi): MobileSixBridgeClient {
  const capabilitySnapshot = buildMobileBridgeCapabilitySnapshot(raw);
  const h = resolveSixBridgeHandlers(raw);

  return {
    capabilitySnapshot,

    async scanQr(nowMsOrOpts = Date.now()) {
      if (!h.scanQr) return makeUnsupportedBridgeFailure('qr.scan');
      const nowMs =
        typeof nowMsOrOpts === 'number'
          ? nowMsOrOpts
          : typeof nowMsOrOpts?.nowMs === 'number'
            ? nowMsOrOpts.nowMs
            : Date.now();
      const opts = typeof nowMsOrOpts === 'object' && nowMsOrOpts ? nowMsOrOpts : undefined;
      try {
        const rawRes = await h.scanQr(opts);
        const norm = normalizeMobileBridgeResult<QrScanPayload>('qr.scan', rawRes, (o) => {
          const rawText = String(o.rawText ?? o.payload ?? o.text ?? '').trim();
          if (!rawText) return null;
          const expRaw = o.expiresAtMs ?? o.expires_at_ms;
          const expiresAtMs =
            typeof expRaw === 'number' && Number.isFinite(expRaw) ? expRaw : undefined;
          const hint =
            typeof o.accountHint === 'string' && o.accountHint.trim()
              ? o.accountHint.trim()
              : undefined;
          return {
            rawText,
            ...(expiresAtMs !== undefined ? { expiresAtMs } : {}),
            ...(hint ? { accountHint: hint } : {}),
          };
        });
        if (!norm.ok) return norm;
        if (norm.data.expiresAtMs !== undefined && norm.data.expiresAtMs <= nowMs) {
          return {
            ok: false,
            op: 'qr.scan',
            errorCode: 'expired_ticket',
            message: 'QR pairing ticket expired (>300s fail-closed)',
            recoverableAction: 'manual_pair_code',
          };
        }
        return norm;
      } catch (err) {
        return catchBridgeError('qr.scan', err);
      }
    },

    async pickAndUploadMedia(req) {
      if (!h.pickAndUploadMedia) return makeUnsupportedBridgeFailure('media.pickAndUpload');
      const isInline = req.deliveryTarget === 'inline_base64';
      if (!isInline && req.uploadUrl !== undefined && !req.uploadUrl.trim()) {
        return { ok: false, op: 'media.pickAndUpload', errorCode: 'invalid_payload', message: 'uploadUrl must be non-empty when provided', recoverableAction: 'web_file_picker' };
      }
      const forwardReq: Record<string, unknown> = { ...req };
      if (isInline) {
        delete forwardReq.uploadUrl;
        delete forwardReq.authToken;
      }
      try {
        const rawRes = await h.pickAndUploadMedia(forwardReq);
        return normalizeMobileBridgeResult<MediaPickUploadReceipt>('media.pickAndUpload', rawRes, (o) => {
          if (o.nativePickerUsed === false) return null;
          const p = String(o.path ?? o.filePath ?? o.remotePath ?? '').trim();
          const rawB64 = o.dataBase64 ?? o.data_base64 ?? o.content_b64;
          const dataBase64 = typeof rawB64 === 'string' ? rawB64.trim() : '';
          if (!p && !dataBase64) return null;
          const rawTarget = String(o.deliveryTarget ?? o.delivery_target ?? '').trim();
          const deliveryTarget =
            rawTarget === 'inline_base64' || rawTarget === 'primary_http'
              ? rawTarget
              : isInline || (Boolean(dataBase64) && !p) ? 'inline_base64' : 'primary_http';
          const sha256 = typeof o.sha256 === 'string' && o.sha256.trim() ? o.sha256.trim() : undefined;
          const rawAid = o.attachmentId ?? o.attachment_id;
          const attachmentId = typeof rawAid === 'string' || typeof rawAid === 'number' ? String(rawAid).trim() || undefined : undefined;
          return {
            path: p,
            name: String(o.name ?? o.fileName ?? o.file_name ?? (p ? p.split('/').pop() : '') ?? 'file') || 'file',
            mimeType: String(o.mimeType ?? o.mime_type ?? 'application/octet-stream'),
            sizeBytes: Number(o.sizeBytes ?? o.size_bytes ?? 0) || 0,
            nativePickerUsed: true,
            deliveryTarget,
            ...(dataBase64 ? { dataBase64 } : {}),
            ...(sha256 ? { sha256 } : {}),
            ...(attachmentId ? { attachmentId } : {}),
          };
        });
      } catch (err) {
        return catchBridgeError('media.pickAndUpload', err);
      }
    },

    async shareSystem(req) {
      if (!h.shareSystem) return makeUnsupportedBridgeFailure('system.share');
      if (req.kind === 'file' && !req.filePath?.trim() && !req.fileUrl?.trim() && !req.url?.trim()) {
        return {
          ok: false,
          op: 'system.share',
          errorCode: 'invalid_payload',
          message: 'filePath or fileUrl is required for file share',
          recoverableAction: 'copy_or_save',
        };
      }
      try {
        const rawRes = await h.shareSystem({ ...req });
        return normalizeMobileBridgeResult<{ shared: true }>('system.share', rawRes, () => ({
          shared: true,
        }));
      } catch (err) {
        return catchBridgeError('system.share', err);
      }
    },

    async notifyLocal(req) {
      if (!h.notifyLocal) return makeUnsupportedBridgeFailure('notif.local');
      try {
        const canonicalId = String(req.approvalId ?? req.todoId ?? req.id ?? '').trim();
        const canonicalRoute = String(
          req.route ?? req.routeHint ?? (canonicalId ? `approvals:${canonicalId}` : ''),
        ).trim();
        const payload: Record<string, unknown> = {
          ...req,
          id: String(req.id || canonicalId).trim(),
          ...(canonicalId
            ? {
                approvalId: String(req.approvalId ?? canonicalId).trim(),
                todoId: String(req.todoId ?? canonicalId).trim(),
              }
            : {}),
          ...(canonicalRoute
            ? {
                route: String(req.route ?? canonicalRoute).trim(),
                routeHint: String(req.routeHint ?? canonicalRoute).trim(),
              }
            : {}),
        };
        const rawRes = await h.notifyLocal(payload);
        return normalizeMobileBridgeResult<{ delivered: true }>('notif.local', rawRes, () => ({
          delivered: true,
        }));
      } catch (err) {
        return catchBridgeError('notif.local', err);
      }
    },

    async getNetworkType() {
      if (!h.getNetworkType) return makeUnsupportedBridgeFailure('system.networkType');
      try {
        const rawRes = await h.getNetworkType();
        return normalizeMobileBridgeResult<{ networkType: NetworkTypeKind }>(
          'system.networkType',
          rawRes,
          (o) => {
            const networkType = normalizeNetworkTypeValue(o);
            return networkType ? { networkType } : null;
          },
        );
      } catch (err) {
        return catchBridgeError('system.networkType', err);
      }
    },

    async getLifecycleState() {
      if (!h.getLifecycleState) return makeUnsupportedBridgeFailure('lifecycle.state');
      try {
        const rawRes = await h.getLifecycleState();
        return normalizeMobileBridgeResult<{ state: HostLifecycleTransition }>(
          'lifecycle.state',
          rawRes,
          (o) => {
            const state = normalizeLifecycleValue(o);
            return state ? { state } : null;
          },
        );
      } catch (err) {
        return catchBridgeError('lifecycle.state', err);
      }
    },

    subscribeNetworkType(cb) {
      if (!h.onNetworkTypeChange) {
        return { ok: false, errorCode: 'unsupported_on_host', unsubscribe: () => {} };
      }
      const unsub = h.onNetworkTypeChange((rawType) => {
        const normalized = normalizeNetworkTypeValue(rawType);
        if (normalized) cb(normalized);
      });
      return { ok: true, unsubscribe: typeof unsub === 'function' ? unsub : () => {} };
    },

    subscribeLifecycleState(cb) {
      if (!h.onLifecycleState) {
        return { ok: false, errorCode: 'unsupported_on_host', unsubscribe: () => {} };
      }
      const unsub = h.onLifecycleState((rawState) => {
        const normalized = normalizeLifecycleValue(rawState);
        if (normalized) cb(normalized);
      });
      return { ok: true, unsubscribe: typeof unsub === 'function' ? unsub : () => {} };
    },

    subscribeNotificationTap(cb) {
      if (!h.onNotificationTap) {
        return { ok: false, errorCode: 'unsupported_on_host', unsubscribe: () => {} };
      }
      const unsub = h.onNotificationTap((payload) => {
        cb(normalizeNotifTapPayload(payload));
      });
      return { ok: true, unsubscribe: typeof unsub === 'function' ? unsub : () => {} };
    },
  };
}

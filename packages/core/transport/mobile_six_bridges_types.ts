import type { HostPlatformKind, NotificationTapPayload } from './host_bridge_types';

export type MobileBridgeOp =
  | 'qr.scan'
  | 'media.pickAndUpload'
  | 'system.share'
  | 'notif.local'
  | 'system.networkType'
  | 'lifecycle.state';

export const CANONICAL_MOBILE_BRIDGE_OPS: readonly MobileBridgeOp[] = [
  'qr.scan',
  'media.pickAndUpload',
  'system.share',
  'notif.local',
  'system.networkType',
  'lifecycle.state',
] as const;

export type MobileBridgeErrorCode =
  | 'unsupported_on_host'
  | 'permission_denied'
  | 'cancelled'
  | 'expired_ticket'
  | 'invalid_payload'
  | 'host_error';

export type MobileBridgeRecoverableAction =
  | 'manual_pair_code'
  | 'web_file_picker'
  | 'copy_or_save'
  | 'in_app_banner'
  | 'open_os_settings';

export interface MobileBridgeSuccess<T = Record<string, unknown>> {
  readonly ok: true;
  readonly op: MobileBridgeOp;
  readonly data: T;
}

export interface MobileBridgeFailure {
  readonly ok: false;
  readonly op: MobileBridgeOp;
  readonly errorCode: MobileBridgeErrorCode;
  readonly message: string;
  readonly recoverableAction?: MobileBridgeRecoverableAction;
}

export type MobileBridgeResult<T = Record<string, unknown>> =
  | MobileBridgeSuccess<T>
  | MobileBridgeFailure;

export interface MobileBridgeSubscription {
  readonly ok: boolean;
  readonly errorCode?: MobileBridgeErrorCode;
  readonly unsubscribe: () => void;
}

export interface MobileBridgeCapabilitySnapshot {
  readonly platform: HostPlatformKind;
  readonly isControlOnly: boolean;
  readonly supportedOps: Readonly<Record<MobileBridgeOp, boolean>>;
}

export interface QrScanPayload {
  readonly rawText: string;
  readonly expiresAtMs?: number;
  readonly accountHint?: string;
}

export type MediaPickDeliveryTarget = 'primary_http' | 'inline_base64';

export interface MediaPickUploadRequest {
  readonly accept?: 'image' | 'file' | 'any';
  readonly source?: 'photo' | 'file' | 'media' | 'document';
  readonly multiple?: boolean;
  readonly uploadUrl?: string;
  readonly authToken?: string;
  readonly deliveryTarget?: MediaPickDeliveryTarget;
  readonly maxInlineBytes?: number;
}

export interface MediaPickUploadReceipt {
  readonly path: string;
  readonly name: string;
  readonly mimeType: string;
  readonly sizeBytes: number;
  readonly nativePickerUsed: true;
  readonly deliveryTarget?: MediaPickDeliveryTarget;
  readonly dataBase64?: string;
  readonly sha256?: string;
  readonly attachmentId?: string;
}

export interface SystemShareRequest {
  readonly kind: 'bot' | 'file';
  readonly title: string;
  readonly text?: string;
  readonly url?: string;
  readonly shareUrl?: string;
  readonly filePath?: string;
  readonly fileUrl?: string;
  readonly fileName?: string;
}

export interface LocalNotificationRequest {
  readonly id: string;
  readonly approvalId?: string;
  readonly todoId?: string;
  readonly title: string;
  readonly body: string;
  readonly route?: string;
  readonly routeHint?: string;
  readonly convId?: number;
  readonly botId?: number;
  readonly projId?: number;
}

export interface MobileNotificationTapPayload extends NotificationTapPayload {
  readonly approvalId?: string;
}

export type NetworkTypeKind = 'wifi' | 'cellular' | 'ethernet' | 'none' | 'unknown';
export type HostLifecycleTransition = 'resumed' | 'inactive' | 'paused';

export const QR_TICKET_MAX_TTL_MS = 300_000 as const;

export const MOBILE_BRIDGE_RECOVERY_BY_OP: Readonly<
  Record<MobileBridgeOp, MobileBridgeRecoverableAction>
> = {
  'qr.scan': 'manual_pair_code',
  'media.pickAndUpload': 'web_file_picker',
  'system.share': 'copy_or_save',
  'notif.local': 'in_app_banner',
  'system.networkType': 'in_app_banner',
  'lifecycle.state': 'in_app_banner',
};

const PERMISSION_DENIED_RE =
  /permission[_\s-]?denied|not[_\s-]?authorized|denied|eacces|eprem|camera_denied|notification_denied/i;
const UNSUPPORTED_RE =
  /unsupported[_\s-]?on[_\s-]?host|not[_\s-]?implemented|unavailable|not[_\s-]?supported/i;
const CANCELLED_RE = /cancel|user_abort|dismissed/i;

export function classifyMobileBridgeError(
  rawCode: string,
  rawMessage: string,
): MobileBridgeErrorCode {
  const combined = `${rawCode} ${rawMessage}`.trim();
  if (PERMISSION_DENIED_RE.test(combined)) return 'permission_denied';
  if (UNSUPPORTED_RE.test(combined)) return 'unsupported_on_host';
  if (CANCELLED_RE.test(combined)) return 'cancelled';
  if (/expired/i.test(combined)) return 'expired_ticket';
  if (/invalid/i.test(combined)) return 'invalid_payload';
  return 'host_error';
}

export function makeUnsupportedBridgeFailure(
  op: MobileBridgeOp,
  detail?: string,
): MobileBridgeFailure {
  return {
    ok: false,
    op,
    errorCode: 'unsupported_on_host',
    message: detail?.trim() || `${op} is unsupported_on_host`,
    recoverableAction: MOBILE_BRIDGE_RECOVERY_BY_OP[op],
  };
}

export function makePermissionDeniedBridgeFailure(
  op: MobileBridgeOp,
  detail?: string,
): MobileBridgeFailure {
  return {
    ok: false,
    op,
    errorCode: 'permission_denied',
    message: detail?.trim() || `${op} permission_denied`,
    recoverableAction: 'open_os_settings',
  };
}

export function normalizeMobileBridgeResult<T = Record<string, unknown>>(
  op: MobileBridgeOp,
  raw: unknown,
  extractData?: (obj: Record<string, unknown>) => T | null,
): MobileBridgeResult<T> {
  if (!raw || typeof raw !== 'object') {
    return {
      ok: false,
      op,
      errorCode: 'host_error',
      message: `${op} returned invalid non-object host response`,
      recoverableAction: MOBILE_BRIDGE_RECOVERY_BY_OP[op],
    };
  }
  const obj = raw as Record<string, unknown>;
  if (obj.ok === true) {
    const data = extractData ? extractData(obj) : (obj as unknown as T);
    if (data === null) {
      return {
        ok: false,
        op,
        errorCode: 'invalid_payload',
        message: `${op} host response missing required payload fields`,
        recoverableAction: MOBILE_BRIDGE_RECOVERY_BY_OP[op],
      };
    }
    return { ok: true, op, data };
  }
  const rawCode = String(obj.errorCode ?? obj.error_code ?? obj.code ?? '').trim();
  const rawMsg = String(obj.message ?? obj.error ?? '').trim();
  const errorCode = classifyMobileBridgeError(rawCode, rawMsg);
  return {
    ok: false,
    op,
    errorCode,
    message: rawMsg || rawCode || `${op} failed`,
    recoverableAction:
      errorCode === 'permission_denied' ? 'open_os_settings' : MOBILE_BRIDGE_RECOVERY_BY_OP[op],
  };
}

export function normalizeNetworkTypeValue(raw: unknown): NetworkTypeKind | null {
  const val =
    raw && typeof raw === 'object'
      ? (raw as Record<string, unknown>).networkType ??
        (raw as Record<string, unknown>).network_type ??
        (raw as Record<string, unknown>).type
      : raw;
  const k = String(val ?? '').trim().toLowerCase();
  if (k === 'wifi' || k === 'cellular' || k === 'ethernet' || k === 'none' || k === 'unknown') {
    return k;
  }
  return null;
}

export function normalizeLifecycleValue(raw: unknown): HostLifecycleTransition | null {
  const val = raw && typeof raw === 'object' ? (raw as Record<string, unknown>).state : raw;
  const s = String(val ?? '').trim().toLowerCase();
  if (s === 'active' || s === 'resumed') return 'resumed';
  if (s === 'inactive' || s === 'paused') return s;
  return null;
}

export function normalizeNotifTapPayload(raw: unknown): MobileNotificationTapPayload {
  const obj = raw && typeof raw === 'object' ? (raw as Record<string, unknown>) : {};
  const toPosInt = (v: unknown): number | undefined => {
    const n = Number(v);
    return Number.isFinite(n) && n > 0 ? Math.trunc(n) : undefined;
  };
  const readStr = (v: unknown): string | undefined =>
    typeof v === 'string' && v.trim() ? v.trim() : undefined;
  const rawRoute = readStr(obj.route);
  const rawRouteHint = readStr(obj.routeHint ?? obj.route_hint);
  const route = rawRoute ?? rawRouteHint;
  const routeHint = rawRouteHint ?? rawRoute;
  const routeExtractedId =
    route && route.startsWith('approvals:') ? readStr(route.slice('approvals:'.length)) : undefined;
  const rawApprovalId = readStr(obj.approvalId ?? obj.approval_id);
  const rawTodoId = readStr(obj.todoId ?? obj.todo_id);
  const rawId = readStr(obj.id);
  const approvalId = rawApprovalId ?? rawTodoId ?? rawId ?? routeExtractedId;
  const todoId = rawTodoId ?? rawApprovalId ?? rawId ?? routeExtractedId;
  const id = rawId ?? rawApprovalId ?? rawTodoId ?? routeExtractedId;
  const convId = toPosInt(obj.convId ?? obj.conv_id);
  const botId = toPosInt(obj.botId ?? obj.bot_id);
  const projId = toPosInt(obj.projId ?? obj.proj_id);
  return {
    ...(id ? { id } : {}),
    ...(approvalId ? { approvalId } : {}),
    ...(todoId ? { todoId } : {}),
    ...(route ? { route } : {}),
    ...(routeHint ? { routeHint } : {}),
    ...(convId ? { convId } : {}),
    ...(botId ? { botId } : {}),
    ...(projId ? { projId } : {}),
    raw: { ...obj },
  };
}

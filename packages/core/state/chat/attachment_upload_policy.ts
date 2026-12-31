/**
 * Pure L1 Chat attachment upload routing & authoritative executor policy (BF-826).
 * Zero DOM / zero Svelte. Never defaults empty `execDeviceId` to `connectedPrimaryDeviceId`.
 */
import type { MediaPickDeliveryTarget } from '../../transport';

export const LARGE_FILE_PATH_REF_BYTES = 20 * 1024 * 1024;
export const MAX_INLINE_IMAGE_TOTAL_BYTES = 16 * 1024 * 1024;
export const MAX_AUDIO_UPLOAD_BYTES = 10 * 1024 * 1024;
export const MAX_INLINE_UPLOAD_BYTES = 16 * 1024 * 1024;

export type DraftAttachmentOrigin = 'local_file' | 'uploaded_remote' | 'inline_memory';
export type AttachmentDeliveryMode = 'inline' | 'path_ref';
export type AttachmentUploadErrorCode =
  | 'BF_ATTACH_EMPTY_PAYLOAD'
  | 'BF_ATTACH_HOST_CHANGED_REPICK'
  | 'BF_ATTACH_REMOTE_LIMIT_16M'
  | 'BF_ATTACH_AUDIO_LIMIT_10M'
  | 'BF_ATTACH_OVERSIZE_NO_PATH'
  | 'BF_ATTACH_LOCAL_READ_FAILED';

export class AttachmentUploadPolicyError extends Error {
  readonly code: AttachmentUploadErrorCode;
  constructor(code: AttachmentUploadErrorCode, message: string) {
    super(message);
    this.name = 'AttachmentUploadPolicyError';
    this.code = code;
  }
}

export interface AttachmentUploadCandidate {
  readonly id: string;
  readonly name: string;
  readonly mime: string;
  readonly sizeBytes: number;
  readonly localPath?: string;
  readonly dataBase64?: string;
  readonly deliveryMode?: AttachmentDeliveryMode;
  readonly origin?: DraftAttachmentOrigin;
  readonly uploadedHostDeviceId?: string;
  readonly remoteSha256?: string;
  readonly remoteAttachmentId?: string;
}

export interface AttachmentUploadRouteInput {
  readonly att: AttachmentUploadCandidate;
  readonly remoteExecution: boolean;
  readonly preferPathRef: boolean;
  readonly hasStreamFile: boolean;
  readonly hasHostLocalFileReader: boolean;
  readonly isControlOnly?: boolean;
  readonly confirmedExecDeviceId?: string;
  readonly connectedPrimaryDeviceId?: string;
  readonly resolvedSizeBytes?: number;
}

export type AttachmentUploadRouteDecision =
  | { readonly route: 'reuse_uploaded_remote' }
  | { readonly route: 'local_path_ref' }
  | { readonly route: 'http_stream_file' }
  | { readonly route: 'rpc_5700_b64'; readonly source: 'draft_b64' | 'stream_file' | 'host_ipc_read' }
  | { readonly route: 'fail_fast'; readonly errorCode: AttachmentUploadErrorCode; readonly message: string };

const fail = (errorCode: AttachmentUploadErrorCode, message: string): AttachmentUploadRouteDecision => ({
  route: 'fail_fast',
  errorCode,
  message,
});

/**
 * Returns ONLY a trimmed non-empty `targetBot.execDeviceId` confirmed from live bot metadata.
 * NEVER falls back to `connectedPrimaryDeviceId`; absent/empty returns `''` (UNKNOWN).
 */
export function resolveConfirmedExecutorDeviceId(
  targetBot?: { readonly execDeviceId?: string | null } | null,
): string {
  const raw = targetBot?.execDeviceId;
  return typeof raw === 'string' ? raw.trim() : '';
}

/**
 * 4-row authoritative mobile picker delivery policy:
 * - `A === A` (both confirmed non-empty) -> `'primary_http'`
 * - `B !== A`, `empty + A`, `empty + unknown` -> `'inline_base64'` (0 POST to Primary A)
 */
export function resolveMobilePickDeliveryTarget(
  confirmedExecDeviceId: string,
  connectedPrimaryDeviceId?: string | null,
): MediaPickDeliveryTarget {
  const execId = confirmedExecDeviceId.trim();
  const primaryId = typeof connectedPrimaryDeviceId === 'string' ? connectedPrimaryDeviceId.trim() : '';
  return execId && primaryId && execId === primaryId ? 'primary_http' : 'inline_base64';
}

export function decideAttachmentUploadRoute(
  input: AttachmentUploadRouteInput,
): AttachmentUploadRouteDecision {
  const { att, preferPathRef, hasStreamFile, hasHostLocalFileReader } = input;
  const confirmedExec = (input.confirmedExecDeviceId ?? '').trim();
  const primaryId = (input.connectedPrimaryDeviceId ?? '').trim();
  const hasB64 = Boolean(att.dataBase64 && att.dataBase64.trim().length > 0);
  const hasLocalPath = Boolean(att.localPath && att.localPath.trim().length > 0);
  const effSize =
    typeof input.resolvedSizeBytes === 'number' && Number.isFinite(input.resolvedSizeBytes)
      ? input.resolvedSizeBytes
      : att.sizeBytes;
  const isAudio = att.mime.toLowerCase().startsWith('audio/');

  if (att.origin === 'uploaded_remote') {
    const uploadedHost = (att.uploadedHostDeviceId ?? '').trim();
    const matched =
      hasLocalPath &&
      uploadedHost.length > 0 &&
      confirmedExec.length > 0 &&
      primaryId.length > 0 &&
      confirmedExec === primaryId &&
      uploadedHost === confirmedExec;
    return matched
      ? { route: 'reuse_uploaded_remote' }
      : fail('BF_ATTACH_HOST_CHANGED_REPICK', '目标执行设备已切换，请重新选择附件');
  }

  const desktopLocalConfirmed =
    !input.remoteExecution && !input.isControlOnly && confirmedExec.length > 0;
  const hasExplicitEmptyExec =
    input.confirmedExecDeviceId !== undefined && confirmedExec.length === 0;
  const mustUploadForRemote = Boolean(
    input.remoteExecution || input.isControlOnly || hasExplicitEmptyExec,
  );
  if (!mustUploadForRemote) {
    if (desktopLocalConfirmed && hasLocalPath && (!hasB64 || preferPathRef)) {
      return { route: 'local_path_ref' };
    }
    if (hasStreamFile && preferPathRef) return { route: 'http_stream_file' };
    if (isAudio && effSize > MAX_AUDIO_UPLOAD_BYTES) {
      return fail('BF_ATTACH_AUDIO_LIMIT_10M', '音频文件超出 10 MiB 上限，已拦截');
    }
    if (effSize > MAX_INLINE_UPLOAD_BYTES) {
      return fail(
        'BF_ATTACH_OVERSIZE_NO_PATH',
        `文件 ${att.name} 超出 16 MiB 且无本地路径，请从文件选择器或 Finder 拖入`,
      );
    }
  } else {
    if (isAudio && effSize > MAX_AUDIO_UPLOAD_BYTES) {
      return fail('BF_ATTACH_AUDIO_LIMIT_10M', '音频文件超出 10 MiB 上限，已拦截');
    }
    if (effSize > MAX_INLINE_UPLOAD_BYTES) {
      return fail('BF_ATTACH_REMOTE_LIMIT_16M', '跨设备发送附件上限为 16 MiB，请压缩或在目标设备本地选择');
    }
  }

  if (hasB64) return { route: 'rpc_5700_b64', source: 'draft_b64' };
  if (hasStreamFile) return { route: 'rpc_5700_b64', source: 'stream_file' };
  if (hasLocalPath && hasHostLocalFileReader) return { route: 'rpc_5700_b64', source: 'host_ipc_read' };
  return fail('BF_ATTACH_EMPTY_PAYLOAD', `附件 ${att.name} 内容为空或无法读取本地文件，请重新选择`);
}

export function assertNonEmptyAttachmentBase64(contentB64: string, fileName: string): string {
  const trimmed = typeof contentB64 === 'string' ? contentB64.trim() : '';
  if (!trimmed) {
    throw new AttachmentUploadPolicyError(
      'BF_ATTACH_EMPTY_PAYLOAD',
      `附件 ${fileName} 内容为空，已阻止发送空附件请求`,
    );
  }
  return trimmed;
}

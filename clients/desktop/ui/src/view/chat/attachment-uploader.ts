import { rpcClient } from '../../rpc/client';
import { getCoreEndpoints } from '../../rpc/host_bridge';
import { draftsStore, type DraftAttachment } from '../../stores/drafts.svelte';
import {
  formatAttachmentSize,
  getAttachmentPreviewUrl,
  LARGE_FILE_PATH_REF_BYTES,
  LONG_TEXT_AUTO_ATTACH_BYTES,
  LONG_TEXT_HINT_BYTES,
  MAX_ATTACHMENTS_PER_MSG,
  MAX_INLINE_IMAGE_TOTAL_BYTES,
  registerAttachmentPreviewUrl,
  type AttachmentDeliveryMode,
  type ComposerAttachmentItem,
} from './composer-attachments';

export { LARGE_FILE_PATH_REF_BYTES, MAX_INLINE_IMAGE_TOTAL_BYTES };
export const MAX_AUDIO_BYTES = 10 * 1024 * 1024;
export const MAX_INLINE_UPLOAD_BYTES = 16 * 1024 * 1024;
export const MAX_GENERAL_BYTES = MAX_INLINE_UPLOAD_BYTES;
export const MAX_INLINE_ATTACH_BYTES = MAX_INLINE_UPLOAD_BYTES;

export interface SavedAttachmentWire {
  attachment_id: string | number;
  path?: string;
  sha256?: string;
  name: string;
  mime_type: string;
  size_bytes: number;
  delivery_mode?: AttachmentDeliveryMode;
  thumb_url?: string;
}

const streamingFilesById = new Map<string, File>();

export function registerStreamingUploadFile(id: string, file: File): void {
  streamingFilesById.set(id, file);
}

export function getStreamingUploadFile(id: string): File | undefined {
  return streamingFilesById.get(id);
}

export function clearStreamingUploadFile(id: string): void {
  streamingFilesById.delete(id);
}

export async function createCompressedImageThumb(
  file: Blob,
  maxEdge = 480,
): Promise<string | undefined> {
  if (
    typeof document === 'undefined' ||
    typeof Image === 'undefined' ||
    typeof URL === 'undefined' ||
    typeof URL.createObjectURL !== 'function'
  ) {
    return undefined;
  }
  const tmpUrl = URL.createObjectURL(file);
  try {
    const img = await new Promise<HTMLImageElement | null>((resolve) => {
      const el = new Image();
      el.onload = () => resolve(el);
      el.onerror = () => resolve(null);
      el.src = tmpUrl;
    });
    if (!img || !img.naturalWidth || !img.naturalHeight) return undefined;
    const scale = Math.min(1, maxEdge / Math.max(img.naturalWidth, img.naturalHeight));
    const w = Math.max(1, Math.round(img.naturalWidth * scale));
    const h = Math.max(1, Math.round(img.naturalHeight * scale));
    const canvas = document.createElement('canvas');
    canvas.width = w;
    canvas.height = h;
    const ctx = canvas.getContext?.('2d');
    if (!ctx) return undefined;
    ctx.drawImage(img, 0, 0, w, h);
    return canvas.toDataURL('image/jpeg', 0.78);
  } catch {
    return undefined;
  } finally {
    if (typeof URL.revokeObjectURL === 'function') URL.revokeObjectURL(tmpUrl);
  }
}

export async function uploadFileViaHttpStream(opts: {
  projId: number;
  file: File;
  name?: string;
  mime?: string;
  attId?: string;
}): Promise<SavedAttachmentWire> {
  const { apiBaseUrl, authToken } = getCoreEndpoints();
  const name = opts.name || opts.file.name || 'attachment';
  const mime = opts.mime || opts.file.type || 'application/octet-stream';
  const headers: Record<string, string> = {
    'Content-Type': mime,
    'X-BotFlow-Filename': encodeURIComponent(name),
    'X-BotFlow-Mime': mime,
    'X-BotFlow-Proj-Id': String(opts.projId),
    ...(authToken
      ? { 'X-BotFlow-Token': authToken, Authorization: `Bearer ${authToken}` }
      : {}),
  };
  const res = await fetch(`${apiBaseUrl.replace(/\/+$/, '')}/file/upload`, {
    method: 'POST',
    headers,
    body: opts.file,
  });
  if (!res.ok) {
    throw new Error(`流式上传失败 (HTTP ${res.status})`);
  }
  const data = (await res.json()) as {
    attachment_id?: string | number;
    id?: string | number;
    path?: string;
    sha256?: string;
    name?: string;
    mime_type?: string;
    size_bytes?: number;
    delivery_mode?: AttachmentDeliveryMode;
  };
  return {
    attachment_id: data.attachment_id ?? data.id ?? opts.attId ?? `up_${Date.now()}`,
    ...(data.path ? { path: data.path } : {}),
    ...(data.sha256 ? { sha256: data.sha256 } : {}),
    name: data.name || name,
    mime_type: data.mime_type || mime,
    size_bytes:
      typeof data.size_bytes === 'number' && Number.isFinite(data.size_bytes)
        ? data.size_bytes
        : opts.file.size,
    delivery_mode: data.delivery_mode ?? 'path_ref',
  };
}

export function bytesToBase64(bytes: Uint8Array): string {
  const chunkSize = 0x8000;
  const parts: string[] = [];
  for (let i = 0; i < bytes.length; i += chunkSize) {
    const slice = bytes.subarray(i, i + chunkSize);
    parts.push(String.fromCharCode(...slice));
  }
  return typeof btoa === 'function' ? btoa(parts.join('')) : '';
}

export function utf8TextToBase64(text: string): { base64: string; byteLength: number } {
  const bytes = new TextEncoder().encode(text);
  return { base64: bytesToBase64(bytes), byteLength: bytes.byteLength };
}

export function utf8ByteLength(text: string): number {
  return text ? new TextEncoder().encode(text).byteLength : 0;
}

export function createLongTextDraftAttachment(text: string): DraftAttachment {
  const { base64, byteLength } = utf8TextToBase64(text);
  const stamp = Date.now();
  return {
    id: `txt_${stamp}_${Math.random().toString(36).slice(2, 6)}`,
    name: `long-text-${stamp}.txt`,
    mime: 'text/plain',
    sizeBytes: byteLength,
    dataBase64: base64,
  };
}

export async function addComposerItemsToDraft(
  convId: number,
  items: readonly ComposerAttachmentItem[],
): Promise<string | null> {
  const remaining = MAX_ATTACHMENTS_PER_MSG - draftsStore.get(convId).attachments.length;
  if (remaining <= 0) {
    return `单条消息最多附带 ${MAX_ATTACHMENTS_PER_MSG} 个文件`;
  }
  let errMsg: string | null =
    items.length > remaining
      ? `单条消息最多附带 ${MAX_ATTACHMENTS_PER_MSG} 个文件，已截取前 ${remaining} 个`
      : null;
  for (const item of items.slice(0, remaining)) {
    try {
      draftsStore.addAttachment(convId, await draftAttachmentFromComposerItem(item));
    } catch (err) {
      errMsg = err instanceof Error ? err.message : '添加附件失败';
    }
  }
  return errMsg;
}

export async function addAudioFileToDraft(convId: number, file: File): Promise<string | null> {
  if (file.size > MAX_AUDIO_BYTES) {
    return '音频文件超出 10 MiB 上限，已拦截';
  }
  try {
    const dataBase64 = await fileToBase64(file);
    draftsStore.addAttachment(convId, {
      id: `aud_${Date.now()}`,
      name: file.name,
      mime: file.type || 'audio/mpeg',
      sizeBytes: file.size,
      dataBase64,
    });
    return null;
  } catch (err) {
    return err instanceof Error ? err.message : '音频读取失败';
  }
}

export function spillLongTextToAttachment(
  convId: number,
  text: string,
): { text: string; error: string | null } {
  if (utf8ByteLength(text) <= LONG_TEXT_AUTO_ATTACH_BYTES) {
    return { text, error: null };
  }
  if (draftsStore.get(convId).attachments.length >= MAX_ATTACHMENTS_PER_MSG) {
    return { text, error: `单条消息最多附带 ${MAX_ATTACHMENTS_PER_MSG} 个文件` };
  }
  draftsStore.addAttachment(convId, createLongTextDraftAttachment(text));
  return { text: '', error: null };
}

export function handleLongTextPaste(
  convId: number,
  pastedText: string,
): { preventDefault: boolean; error: string | null; hint: string | null } {
  const bytes = utf8ByteLength(pastedText);
  if (bytes > LONG_TEXT_AUTO_ATTACH_BYTES) {
    if (draftsStore.get(convId).attachments.length >= MAX_ATTACHMENTS_PER_MSG) {
      return {
        preventDefault: true,
        error: `单条消息最多附带 ${MAX_ATTACHMENTS_PER_MSG} 个文件`,
        hint: null,
      };
    }
    draftsStore.addAttachment(convId, createLongTextDraftAttachment(pastedText));
    return {
      preventDefault: true,
      error: null,
      hint: `粘贴文本超过 256 KB（${formatAttachmentSize(bytes)}），已自动转为 .txt 附件`,
    };
  }
  if (bytes > LONG_TEXT_HINT_BYTES) {
    return {
      preventDefault: false,
      error: null,
      hint: `文本较长（${formatAttachmentSize(bytes)}），可直接发送；超过 256 KB 将自动转为 .txt 附件`,
    };
  }
  return { preventDefault: false, error: null, hint: null };
}

export async function fileToBase64(file: Blob): Promise<string> {
  if (typeof FileReader !== 'undefined') {
    return new Promise<string>((resolve, reject) => {
      const reader = new FileReader();
      reader.onerror = () => reject(reader.error ?? new Error('读取附件内容失败'));
      reader.onload = () => {
        if (typeof reader.result === 'string') {
          const comma = reader.result.indexOf(',');
          resolve(comma >= 0 ? reader.result.slice(comma + 1) : reader.result);
        } else if (reader.result instanceof ArrayBuffer) {
          resolve(bytesToBase64(new Uint8Array(reader.result)));
        } else {
          reject(new Error('附件内容读取异常'));
        }
      };
      reader.readAsDataURL(file);
    });
  }
  if (typeof file.arrayBuffer === 'function') {
    return bytesToBase64(new Uint8Array(await file.arrayBuffer()));
  }
  return '';
}

export async function saveDraftAttachmentViaRpc(opts: {
  projId: number;
  convId: number;
  workDir?: string;
  att: DraftAttachment;
  forcePathRef?: boolean;
  botId?: number;
  botUid?: string;
  targetDeviceId?: string;
  remoteExecution?: boolean;
}): Promise<SavedAttachmentWire> {
  const { projId, convId, workDir, att, forcePathRef, botId, botUid, targetDeviceId, remoteExecution } = opts;
  const isLarge = att.sizeBytes > LARGE_FILE_PATH_REF_BYTES;
  const isImage = att.mime.toLowerCase().startsWith('image/');
  const preferPathRef = Boolean(forcePathRef || isLarge || att.deliveryMode === 'path_ref');
  const mustUploadForRemote = Boolean(remoteExecution && att.sizeBytes <= MAX_INLINE_UPLOAD_BYTES);

  // BF-643-N7: When target Bot executes on a remote host, NEVER shortcut raw localPath
  // (e.g. Windows C:/... on Follower) for files <= 16 MiB — always upload via 5700!
  if (att.localPath && !mustUploadForRemote && (!att.dataBase64 || preferPathRef)) {
    const mode: AttachmentDeliveryMode =
      preferPathRef || !isImage ? 'path_ref' : (att.deliveryMode ?? 'inline');
    return {
      attachment_id: att.id,
      path: att.localPath,
      name: att.name,
      mime_type: att.mime,
      size_bytes: att.sizeBytes,
      delivery_mode: mode,
      ...(att.thumbUrl ? { thumb_url: att.thumbUrl } : {}),
    };
  }
  const streamFile = getStreamingUploadFile(att.id);
  if (streamFile && preferPathRef && !mustUploadForRemote) {
    const uploaded = await uploadFileViaHttpStream({
      projId,
      file: streamFile,
      name: att.name,
      mime: att.mime,
      attId: att.id,
    });
    clearStreamingUploadFile(att.id);
    return uploaded;
  }
  const isAudio = att.mime.startsWith('audio/');
  const limit = isAudio ? MAX_AUDIO_BYTES : MAX_INLINE_UPLOAD_BYTES;
  if (att.sizeBytes > limit) {
    throw new Error(
      isAudio
        ? '音频文件超出 10 MiB 上限，已拦截'
        : `文件 ${att.name} 超出 16 MiB 且无本地路径，请从文件选择器或 Finder 拖入`,
    );
  }
  let contentB64 = att.dataBase64 ?? '';
  if (!contentB64 && streamFile) {
    contentB64 = await fileToBase64(streamFile);
  }
  const params: Record<string, unknown> = {
    proj_id: projId,
    conv_id: convId,
    file_name: att.name,
    mime_type: att.mime,
    size_bytes: att.sizeBytes,
    content_b64: contentB64,
    delivery_mode: preferPathRef ? 'path_ref' : 'inline',
    ...(botId && botId > 0 ? { bot_id: botId } : {}),
    ...(botUid && botUid.trim() ? { bot_uid: botUid.trim() } : {}),
    ...(targetDeviceId && targetDeviceId.trim() ? { target_device_id: targetDeviceId.trim() } : {}),
  };
  if (workDir && workDir.trim()) {
    params.work_dir = workDir.trim();
  }
  const saveRes = await rpcClient.call<{
    attachment_id?: string | number;
    id?: string | number;
    path?: string;
    sha256?: string;
    name?: string;
    mime_type?: string;
    size_bytes?: number;
    delivery_mode?: AttachmentDeliveryMode;
  }>('tool.attachment.save', params);
  return {
    attachment_id: saveRes.attachment_id ?? saveRes.id ?? att.id,
    ...(saveRes.path ? { path: saveRes.path } : {}),
    ...(saveRes.sha256 ? { sha256: saveRes.sha256 } : {}),
    name: saveRes.name || att.name,
    mime_type: saveRes.mime_type || att.mime,
    size_bytes:
      typeof saveRes.size_bytes === 'number' && Number.isFinite(saveRes.size_bytes)
        ? saveRes.size_bytes
        : att.sizeBytes,
    delivery_mode: saveRes.delivery_mode ?? (preferPathRef ? 'path_ref' : 'inline'),
    ...(att.thumbUrl ? { thumb_url: att.thumbUrl } : {}),
  };
}

export async function draftAttachmentFromComposerItem(
  item: ComposerAttachmentItem,
): Promise<DraftAttachment> {
  const isLarge = item.size > LARGE_FILE_PATH_REF_BYTES;
  // Local filesystem path (Finder drag via webUtils.getPathForFile or openFileDialog):
  // never read large files, videos, or documents into renderer memory as Base64.
  if (item.path && item.path.trim()) {
    const mode: AttachmentDeliveryMode =
      isLarge || item.kind !== 'image' ? 'path_ref' : (item.deliveryMode ?? 'inline');
    return {
      id: item.id,
      name: item.name,
      mime: item.mime,
      sizeBytes: item.size,
      localPath: item.path.trim(),
      deliveryMode: mode,
      ...(item.thumbUrl ? { thumbUrl: item.thumbUrl } : {}),
    };
  }
  // Pathless > 20 MiB file: never read Base64 or original ObjectURL; stream via POST /file/upload.
  if (isLarge && item.rawFile) {
    registerStreamingUploadFile(item.id, item.rawFile);
    return {
      id: item.id,
      name: item.name,
      mime: item.mime,
      sizeBytes: item.size,
      deliveryMode: 'path_ref',
    };
  }
  const isAudio = item.mime.startsWith('audio/');
  const limit = isAudio ? MAX_AUDIO_BYTES : MAX_INLINE_UPLOAD_BYTES;
  if (item.size > limit) {
    throw new Error(
      isAudio
        ? '音频文件超出 10 MiB 上限，已拦截'
        : `文件 ${item.name} 超出 16 MiB 且无本地路径，请从文件选择器或 Finder 拖入`,
    );
  }
  let thumbUrl = item.thumbUrl;
  if (item.kind === 'image' && item.rawFile) {
    // D07: Preserve original full-res ObjectURL in previewUrlCache; never overwrite/revoke it with 480px thumbUrl.
    if (!getAttachmentPreviewUrl(item.id)) {
      if (item.previewUrl && item.previewUrl !== item.thumbUrl) {
        registerAttachmentPreviewUrl(item.id, item.previewUrl);
      } else if (typeof URL !== 'undefined' && typeof URL.createObjectURL === 'function') {
        registerAttachmentPreviewUrl(item.id, URL.createObjectURL(item.rawFile));
      }
    }
    if (!thumbUrl) {
      thumbUrl = await createCompressedImageThumb(item.rawFile, 480);
    }
  }
  const dataBase64 = item.dataBase64 ?? (item.rawFile ? await fileToBase64(item.rawFile) : '');
  if (item.rawFile) registerStreamingUploadFile(item.id, item.rawFile);
  return {
    id: item.id,
    name: item.name,
    mime: item.mime,
    sizeBytes: item.size,
    dataBase64,
    deliveryMode: item.deliveryMode ?? 'inline',
    ...(thumbUrl ? { thumbUrl } : {}),
  };
}

export async function uploadPendingDraftAttachments(opts: {
  projId: number;
  convId: number;
  workDir?: string;
  attachments: readonly DraftAttachment[];
  botId?: number;
  botUid?: string;
  targetDeviceId?: string;
  remoteExecution?: boolean;
}): Promise<SavedAttachmentWire[]> {
  if (opts.attachments.length > MAX_ATTACHMENTS_PER_MSG) {
    throw new Error(`单条消息最多附带 ${MAX_ATTACHMENTS_PER_MSG} 个文件`);
  }
  const saved: SavedAttachmentWire[] = [];
  let inlineBytesBudgetUsed = 0;
  for (const att of opts.attachments) {
    const isAlreadyPathRef =
      att.deliveryMode === 'path_ref' ||
      att.sizeBytes > LARGE_FILE_PATH_REF_BYTES ||
      (Boolean(att.localPath) && !att.mime.toLowerCase().startsWith('image/'));
    const exceedsInlineBudget =
      !isAlreadyPathRef &&
      Boolean(att.dataBase64) &&
      inlineBytesBudgetUsed + att.sizeBytes > MAX_INLINE_IMAGE_TOTAL_BYTES;
    const forcePathRef = isAlreadyPathRef || exceedsInlineBudget;
    if (!forcePathRef && att.dataBase64) {
      inlineBytesBudgetUsed += att.sizeBytes;
    }
    saved.push(
      await saveDraftAttachmentViaRpc({
        projId: opts.projId,
        convId: opts.convId,
        workDir: opts.workDir,
        att,
        forcePathRef,
        botId: opts.botId,
        botUid: opts.botUid,
        targetDeviceId: opts.targetDeviceId,
        remoteExecution: opts.remoteExecution,
      }),
    );
  }
  return saved;
}

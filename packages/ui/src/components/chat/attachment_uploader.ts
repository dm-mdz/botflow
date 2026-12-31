import { getCoreEndpoints, getRawHostApi, hostBridge, isControlOnlyHost } from '../../app/host_platform_adapter';
import { saveAttachmentViaRpc } from '../../bindings/actions/chat_rpc_actions';
import {
  assertNonEmptyAttachmentBase64, AttachmentUploadPolicyError, decideAttachmentUploadRoute,
  draftsStore, MAX_AUDIO_UPLOAD_BYTES, MAX_INLINE_UPLOAD_BYTES, type DraftAttachment,
} from '../../bindings/drafts.svelte';
import {
  formatAttachmentSize, getAttachmentPreviewUrl, LARGE_FILE_PATH_REF_BYTES, LONG_TEXT_AUTO_ATTACH_BYTES,
  LONG_TEXT_HINT_BYTES, MAX_ATTACHMENTS_PER_MSG, MAX_INLINE_IMAGE_TOTAL_BYTES, registerAttachmentPreviewUrl,
  type AttachmentDeliveryMode, type ComposerAttachmentItem,
} from './composer_attachments';

export { LARGE_FILE_PATH_REF_BYTES, MAX_INLINE_IMAGE_TOTAL_BYTES, MAX_INLINE_UPLOAD_BYTES };
export const MAX_AUDIO_BYTES = MAX_AUDIO_UPLOAD_BYTES;

export interface SavedAttachmentWire {
  attachment_id: string | number; path?: string; sha256?: string; name: string; mime_type: string;
  size_bytes: number; delivery_mode?: AttachmentDeliveryMode; thumb_url?: string;
  preview_url?: string; is_local?: boolean; can_inline_preview?: boolean; source_device_id?: string; file_ext?: string;
}
export interface SaveAttachmentContextOpts {
  projId: number; convId: number; workDir?: string; botId?: number; botUid?: string;
  targetDeviceId?: string; remoteExecution?: boolean; confirmedExecDeviceId?: string;
  connectedPrimaryDeviceId?: string; isControlOnly?: boolean;
}
interface SaveDraftRpcOpts extends SaveAttachmentContextOpts {
  att: DraftAttachment;
  forcePathRef?: boolean;
}
type UploadPendingOpts = SaveAttachmentContextOpts & { attachments: readonly DraftAttachment[] };
type RawSavedResp = Partial<SavedAttachmentWire> & { id?: string | number };

const streamingFilesById = new Map<string, File>();
export const registerStreamingUploadFile = (id: string, file: File): void => { streamingFilesById.set(id, file); };
export const getStreamingUploadFile = (id: string): File | undefined => streamingFilesById.get(id);
export const clearStreamingUploadFile = (id: string): void => { streamingFilesById.delete(id); };

const toSavedWire = (data: RawSavedResp, fb: { id: string; name: string; mime: string; size: number; mode: AttachmentDeliveryMode; thumbUrl?: string }): SavedAttachmentWire => ({
  attachment_id: data.attachment_id ?? data.id ?? fb.id, name: data.name || fb.name, mime_type: data.mime_type || fb.mime,
  size_bytes: typeof data.size_bytes === 'number' && Number.isFinite(data.size_bytes) ? data.size_bytes : fb.size,
  delivery_mode: data.delivery_mode ?? fb.mode, ...(data.path ? { path: data.path } : {}), ...(data.sha256 ? { sha256: data.sha256 } : {}),
  ...(data.preview_url ? { preview_url: data.preview_url } : {}), ...(data.thumb_url || fb.thumbUrl ? { thumb_url: data.thumb_url ?? fb.thumbUrl } : {}),
  ...(typeof data.is_local === 'boolean' ? { is_local: data.is_local } : {}),
  ...(typeof data.can_inline_preview === 'boolean' ? { can_inline_preview: data.can_inline_preview } : {}),
  ...(data.source_device_id ? { source_device_id: data.source_device_id } : {}), ...(data.file_ext ? { file_ext: data.file_ext } : {}),
});

export async function createCompressedImageThumb(file: Blob, maxEdge = 480): Promise<string | undefined> {
  if (typeof document === 'undefined' || typeof Image === 'undefined' || typeof URL?.createObjectURL !== 'function') return undefined;
  const tmpUrl = URL.createObjectURL(file);
  try {
    const img = await new Promise<HTMLImageElement | null>((resolve) => {
      const el = new Image();
      el.onload = () => resolve(el);
      el.onerror = () => resolve(null);
      el.src = tmpUrl;
    });
    if (!img?.naturalWidth || !img.naturalHeight) return undefined;
    const scale = Math.min(1, maxEdge / Math.max(img.naturalWidth, img.naturalHeight));
    const canvas = Object.assign(document.createElement('canvas'), { width: Math.max(1, Math.round(img.naturalWidth * scale)), height: Math.max(1, Math.round(img.naturalHeight * scale)) });
    const ctx = canvas.getContext?.('2d');
    if (!ctx) return undefined;
    ctx.drawImage(img, 0, 0, canvas.width, canvas.height);
    return canvas.toDataURL('image/jpeg', 0.78);
  } catch { return undefined; } finally { URL.revokeObjectURL?.(tmpUrl); }
}

export async function uploadFileViaHttpStream(opts: { projId: number; file: File; name?: string; mime?: string; attId?: string }): Promise<SavedAttachmentWire> {
  const { apiBaseUrl, authToken } = getCoreEndpoints();
  const name = opts.name || opts.file.name || 'attachment';
  const mime = opts.mime || opts.file.type || 'application/octet-stream';
  const headers: Record<string, string> = {
    'Content-Type': mime, 'X-BotFlow-Filename': encodeURIComponent(name), 'X-BotFlow-Mime': mime, 'X-BotFlow-Proj-Id': String(opts.projId),
    ...(authToken ? { 'X-BotFlow-Token': authToken, Authorization: `Bearer ${authToken}` } : {}),
  };
  const res = await fetch(`${apiBaseUrl.replace(/\/+$/, '')}/file/upload`, { method: 'POST', headers, body: opts.file });
  if (!res.ok) throw new Error(`流式上传失败 (HTTP ${res.status})`);
  return toSavedWire((await res.json()) as RawSavedResp, { id: opts.attId ?? `up_${Date.now()}`, name, mime, size: opts.file.size, mode: 'path_ref' });
}

export function bytesToBase64(bytes: Uint8Array): string {
  const parts: string[] = [];
  for (let i = 0; i < bytes.length; i += 0x8000) parts.push(String.fromCharCode(...bytes.subarray(i, i + 0x8000)));
  return typeof btoa === 'function' ? btoa(parts.join('')) : '';
}

export const utf8TextToBase64 = (text: string): { base64: string; byteLength: number } => {
  const bytes = new TextEncoder().encode(text);
  return { base64: bytesToBase64(bytes), byteLength: bytes.byteLength };
};
export const utf8ByteLength = (text: string): number => (text ? new TextEncoder().encode(text).byteLength : 0);

export function createLongTextDraftAttachment(text: string): DraftAttachment {
  const { base64, byteLength } = utf8TextToBase64(text);
  const stamp = Date.now();
  return { id: `txt_${stamp}_${Math.random().toString(36).slice(2, 6)}`, name: `long-text-${stamp}.txt`, mime: 'text/plain', sizeBytes: byteLength, dataBase64: base64, origin: 'inline_memory' };
}

const MAX_ATT_ERR = `单条消息最多附带 ${MAX_ATTACHMENTS_PER_MSG} 个文件`;

export async function addComposerItemsToDraft(convId: number, items: readonly ComposerAttachmentItem[]): Promise<string | null> {
  const remaining = MAX_ATTACHMENTS_PER_MSG - draftsStore.get(convId).attachments.length;
  if (remaining <= 0) return MAX_ATT_ERR;
  let errMsg: string | null = items.length > remaining ? `${MAX_ATT_ERR}，已截取前 ${remaining} 个` : null;
  for (const item of items.slice(0, remaining)) {
    try { draftsStore.addAttachment(convId, await draftAttachmentFromComposerItem(item)); }
    catch (err) { errMsg = err instanceof Error ? err.message : '添加附件失败'; }
  }
  return errMsg;
}

export async function addAudioFileToDraft(convId: number, file: File): Promise<string | null> {
  if (file.size > MAX_AUDIO_BYTES) return '音频文件超出 10 MiB 上限，已拦截';
  try {
    draftsStore.addAttachment(convId, { id: `aud_${Date.now()}`, name: file.name, mime: file.type || 'audio/mpeg', sizeBytes: file.size, dataBase64: await fileToBase64(file), origin: 'inline_memory' });
    return null;
  } catch (err) { return err instanceof Error ? err.message : '音频读取失败'; }
}

export function spillLongTextToAttachment(convId: number, text: string): { text: string; error: string | null } {
  if (utf8ByteLength(text) <= LONG_TEXT_AUTO_ATTACH_BYTES) return { text, error: null };
  if (draftsStore.get(convId).attachments.length >= MAX_ATTACHMENTS_PER_MSG) return { text, error: MAX_ATT_ERR };
  draftsStore.addAttachment(convId, createLongTextDraftAttachment(text));
  return { text: '', error: null };
}

export function handleLongTextPaste(convId: number, pastedText: string): { preventDefault: boolean; error: string | null; hint: string | null } {
  const bytes = utf8ByteLength(pastedText);
  if (bytes > LONG_TEXT_AUTO_ATTACH_BYTES) {
    if (draftsStore.get(convId).attachments.length >= MAX_ATTACHMENTS_PER_MSG) return { preventDefault: true, error: MAX_ATT_ERR, hint: null };
    draftsStore.addAttachment(convId, createLongTextDraftAttachment(pastedText));
    return { preventDefault: true, error: null, hint: `粘贴文本超过 256 KB（${formatAttachmentSize(bytes)}），已自动转为 .txt 附件` };
  }
  return bytes > LONG_TEXT_HINT_BYTES
    ? { preventDefault: false, error: null, hint: `文本较长（${formatAttachmentSize(bytes)}），可直接发送；超过 256 KB 将自动转为 .txt 附件` }
    : { preventDefault: false, error: null, hint: null };
}

export async function fileToBase64(file: Blob): Promise<string> {
  if (typeof FileReader === 'undefined') return typeof file.arrayBuffer === 'function' ? bytesToBase64(new Uint8Array(await file.arrayBuffer())) : '';
  return new Promise<string>((resolve, reject) => {
    const reader = new FileReader();
    reader.onerror = () => reject(reader.error ?? new Error('读取附件内容失败'));
    reader.onload = () => {
      if (typeof reader.result === 'string') resolve(reader.result.slice(reader.result.indexOf(',') + 1));
      else if (reader.result instanceof ArrayBuffer) resolve(bytesToBase64(new Uint8Array(reader.result)));
      else reject(new Error('附件内容读取异常'));
    };
    reader.readAsDataURL(file);
  });
}

type HostLocalFileReader = (filePath: string, maxBytes?: number) => Promise<{ ok: boolean; base64?: string; dataBase64?: string; sizeBytes?: number; mimeType?: string; error?: string; code?: string; errorCode?: string }>;
const resolveHostLocalFileReader = (): HostLocalFileReader | undefined => {
  const b = (hostBridge as unknown as { readLocalFileBase64?: HostLocalFileReader }).readLocalFileBase64;
  if (typeof b === 'function') return b.bind(hostBridge);
  const raw = getRawHostApi();
  return typeof raw?.readLocalFileBase64 === 'function' ? raw.readLocalFileBase64.bind(raw) : undefined;
};

export async function saveDraftAttachmentViaRpc(opts: SaveDraftRpcOpts): Promise<SavedAttachmentWire> {
  const { projId, convId, workDir, att, forcePathRef, botId, botUid, targetDeviceId, remoteExecution } = opts;
  const preferPathRef = Boolean(forcePathRef || att.sizeBytes > LARGE_FILE_PATH_REF_BYTES || att.deliveryMode === 'path_ref');
  const streamFile = getStreamingUploadFile(att.id);
  const hostReader = resolveHostLocalFileReader();
  const effectiveSize = streamFile && streamFile.size > 0 ? streamFile.size : att.sizeBytes;
  const decision = decideAttachmentUploadRoute({
    att, remoteExecution: Boolean(remoteExecution), preferPathRef, hasStreamFile: Boolean(streamFile),
    hasHostLocalFileReader: Boolean(hostReader), isControlOnly: opts.isControlOnly ?? isControlOnlyHost(),
    ...(opts.confirmedExecDeviceId !== undefined || targetDeviceId !== undefined ? { confirmedExecDeviceId: (opts.confirmedExecDeviceId ?? targetDeviceId ?? '').trim() } : {}),
    connectedPrimaryDeviceId: (opts.connectedPrimaryDeviceId ?? '').trim(), resolvedSizeBytes: effectiveSize,
  });

  if (decision.route === 'reuse_uploaded_remote') return toSavedWire({ attachment_id: att.remoteAttachmentId ?? att.id, path: att.localPath, sha256: att.remoteSha256 }, { id: att.id, name: att.name, mime: att.mime, size: effectiveSize, mode: 'path_ref', thumbUrl: att.thumbUrl });
  if (decision.route === 'local_path_ref') return toSavedWire({ attachment_id: att.id, path: att.localPath }, { id: att.id, name: att.name, mime: att.mime, size: effectiveSize, mode: preferPathRef || !att.mime.toLowerCase().startsWith('image/') ? 'path_ref' : (att.deliveryMode ?? 'inline'), thumbUrl: att.thumbUrl });
  if (decision.route === 'http_stream_file') {
    if (!streamFile) throw new AttachmentUploadPolicyError('BF_ATTACH_EMPTY_PAYLOAD', `附件 ${att.name} 缺少流式文件句柄`);
    return uploadFileViaHttpStream({ projId, file: streamFile, name: att.name, mime: att.mime, attId: att.id });
  }
  if (decision.route === 'fail_fast') throw new AttachmentUploadPolicyError(decision.errorCode, decision.message);

  let contentB64 = att.dataBase64 ?? '';
  let resolvedBytes = effectiveSize;
  if (decision.source === 'stream_file' && streamFile) {
    contentB64 = await fileToBase64(streamFile);
    resolvedBytes = streamFile.size;
  } else if (decision.source === 'host_ipc_read' && att.localPath && hostReader) {
    const readRes = await hostReader(att.localPath, MAX_INLINE_UPLOAD_BYTES);
    if (!readRes?.ok) {
      const isOver = (readRes?.code ?? readRes?.errorCode) === 'EXCEEDS_INLINE_LIMIT';
      throw new AttachmentUploadPolicyError(isOver ? 'BF_ATTACH_REMOTE_LIMIT_16M' : 'BF_ATTACH_LOCAL_READ_FAILED', isOver ? '跨设备发送附件上限为 16 MiB，请压缩或在目标设备本地选择' : (readRes?.error || `无法读取本地附件 ${att.name}`));
    }
    contentB64 = readRes.base64 ?? readRes.dataBase64 ?? '';
    if (typeof readRes.sizeBytes === 'number' && readRes.sizeBytes > 0) resolvedBytes = readRes.sizeBytes;
  }
  const effectiveTarget = (targetDeviceId ?? opts.confirmedExecDeviceId ?? '').trim();
  const saveRes = (await saveAttachmentViaRpc({
    proj_id: projId, conv_id: convId, file_name: att.name, mime_type: att.mime, size_bytes: resolvedBytes,
    content_b64: assertNonEmptyAttachmentBase64(contentB64, att.name), delivery_mode: preferPathRef ? 'path_ref' : 'inline',
    ...(botId && botId > 0 ? { bot_id: botId } : {}), ...(botUid?.trim() ? { bot_uid: botUid.trim() } : {}),
    ...(effectiveTarget ? { target_device_id: effectiveTarget } : {}), ...(workDir?.trim() ? { work_dir: workDir.trim() } : {}),
  })) as RawSavedResp;
  const saved = toSavedWire(saveRes, { id: att.id, name: att.name, mime: att.mime, size: resolvedBytes, mode: preferPathRef ? 'path_ref' : 'inline', thumbUrl: att.thumbUrl });
  const localPreview = getAttachmentPreviewUrl(att.id, saved.sha256, att.localPath ?? saved.path);
  if (localPreview) registerAttachmentPreviewUrl(String(saved.attachment_id), localPreview, { sha256: saved.sha256, path: saved.path ?? att.localPath });
  return saved;
}

export async function draftAttachmentFromComposerItem(item: ComposerAttachmentItem): Promise<DraftAttachment> {
  const isLarge = item.size > LARGE_FILE_PATH_REF_BYTES;
  let thumbUrl = item.thumbUrl;
  if (item.kind === 'image' && item.rawFile && !isLarge) {
    if (!getAttachmentPreviewUrl(item.id, item.sha256, item.path)) {
      const preview = item.previewUrl && item.previewUrl !== item.thumbUrl ? item.previewUrl : URL?.createObjectURL?.(item.rawFile);
      if (preview) registerAttachmentPreviewUrl(item.id, preview, { sha256: item.sha256, path: item.path });
    }
    if (!thumbUrl) thumbUrl = await createCompressedImageThumb(item.rawFile, 480);
  }
  if (item.path?.trim()) {
    if (item.rawFile) registerStreamingUploadFile(item.id, item.rawFile);
    return { id: item.id, name: item.name, mime: item.mime, sizeBytes: item.size, localPath: item.path.trim(), deliveryMode: isLarge || item.kind !== 'image' ? 'path_ref' : (item.deliveryMode ?? 'inline'), origin: 'local_file', ...(thumbUrl ? { thumbUrl } : {}) };
  }
  if (isLarge && item.rawFile) {
    registerStreamingUploadFile(item.id, item.rawFile);
    return { id: item.id, name: item.name, mime: item.mime, sizeBytes: item.size, deliveryMode: 'path_ref', origin: 'inline_memory' };
  }
  const isAudio = item.mime.startsWith('audio/');
  if (item.size > (isAudio ? MAX_AUDIO_BYTES : MAX_INLINE_UPLOAD_BYTES)) throw new Error(isAudio ? '音频文件超出 10 MiB 上限，已拦截' : `文件 ${item.name} 超出 16 MiB 且无本地路径，请从文件选择器或 Finder 拖入`);
  if (item.rawFile) registerStreamingUploadFile(item.id, item.rawFile);
  return { id: item.id, name: item.name, mime: item.mime, sizeBytes: item.size, dataBase64: item.dataBase64 ?? (item.rawFile ? await fileToBase64(item.rawFile) : ''), deliveryMode: item.deliveryMode ?? 'inline', origin: 'inline_memory', ...(thumbUrl ? { thumbUrl } : {}) };
}

export async function uploadPendingDraftAttachments(opts: UploadPendingOpts): Promise<SavedAttachmentWire[]> {
  if (opts.attachments.length > MAX_ATTACHMENTS_PER_MSG) throw new Error(MAX_ATT_ERR);
  const saved: SavedAttachmentWire[] = [];
  let inlineBytesBudgetUsed = 0;
  for (const att of opts.attachments) {
    const isPathRef = att.deliveryMode === 'path_ref' || att.sizeBytes > LARGE_FILE_PATH_REF_BYTES || (Boolean(att.localPath) && !att.mime.toLowerCase().startsWith('image/'));
    const forcePathRef = isPathRef || (Boolean(att.dataBase64) && inlineBytesBudgetUsed + att.sizeBytes > MAX_INLINE_IMAGE_TOTAL_BYTES);
    if (!forcePathRef && att.dataBase64) inlineBytesBudgetUsed += att.sizeBytes;
    saved.push(await saveDraftAttachmentViaRpc({ ...opts, att, forcePathRef }));
  }
  return saved;
}

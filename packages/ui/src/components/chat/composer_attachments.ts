import type { VendorId } from '@botflow/core/protocol';
import { resolveFileCardMeta, resolveFileSemanticIcon } from '../../lib/file_types';
import { hostBridge } from '../../app/host_platform_adapter';
import { registerAccountPurgeHook } from '../../bindings/account_switch_purge';
import { acctUsageStore } from '../../bindings/acct_usage.svelte';
import type { MessageDeliveryMode } from '../../bindings/chat_normalizers';
import type { IconName } from '../common';
import { AUDIO_MIME, EXT_MIME_MAP, IMAGE_MIME, VIDEO_MIME } from './composer_mime_map';

export type AttachmentKind = 'image' | 'video' | 'audio' | 'file';
export type AttachmentDeliveryMode = 'inline' | 'path_ref';

export const LARGE_FILE_PATH_REF_BYTES = 20 * 1024 * 1024;
export const MAX_INLINE_IMAGE_TOTAL_BYTES = 16 * 1024 * 1024;
export const MAX_ATTACHMENTS_PER_MSG = 10;
export const LONG_TEXT_HINT_BYTES = 100 * 1024;
export const LONG_TEXT_AUTO_ATTACH_BYTES = 256 * 1024;

export interface MsgAttachmentView {
  id: string;
  name: string;
  path?: string;
  sha256?: string;
  mime: string;
  size: number;
  kind: AttachmentKind;
  deliveryMode?: AttachmentDeliveryMode;
  previewUrl?: string;
  thumbUrl?: string;
}

export interface ComposerAttachmentItem extends MsgAttachmentView {
  dataBase64?: string;
  rawFile?: File;
}

export interface ComposerSendPayload {
  convId: number;
  text: string;
  vendor: VendorId;
  model: string;
  tier: string;
  approvalMode: string;
  deliveryMode?: MessageDeliveryMode;
  attachments?: readonly ComposerAttachmentItem[];
}

export const MAX_ATTACHMENT_PREVIEW_CACHE_URLS = 64;
const previewUrlCache = new Map<string, string>();
const previewUrlAliases = new Map<string, Set<string>>();

function revokeBlobUrlSafe(url: string): void {
  if (typeof URL !== 'undefined' && typeof URL.revokeObjectURL === 'function' && url.startsWith('blob:')) {
    URL.revokeObjectURL(url);
  }
}

function dropPreviewUrlEntry(url: string): void {
  const keys = previewUrlAliases.get(url);
  if (keys) {
    for (const k of keys) previewUrlCache.delete(k);
    previewUrlAliases.delete(url);
  }
  revokeBlobUrlSafe(url);
}

export function registerAttachmentPreviewUrl(
  id: string, url: string, extra?: { sha256?: string; path?: string },
): void {
  const keys = [id, extra?.sha256?.trim() ? `sha:${extra.sha256.trim()}` : '', extra?.path?.trim() ? `path:${extra.path.trim()}` : ''].filter(Boolean);
  if (!url || keys.length === 0) return;
  const set = previewUrlAliases.get(url) ?? new Set<string>();
  previewUrlAliases.delete(url);
  previewUrlAliases.set(url, set);
  for (const k of keys) {
    const prev = previewUrlCache.get(k);
    if (prev && prev !== url) {
      const prevSet = previewUrlAliases.get(prev);
      prevSet?.delete(k);
      if (prevSet && prevSet.size === 0) dropPreviewUrlEntry(prev);
    }
    previewUrlCache.set(k, url);
    set.add(k);
  }
  while (previewUrlAliases.size > MAX_ATTACHMENT_PREVIEW_CACHE_URLS) {
    const oldest = previewUrlAliases.keys().next().value;
    if (oldest === undefined) break;
    dropPreviewUrlEntry(oldest);
  }
}

export function getAttachmentPreviewUrl(id: string, sha256?: string, path?: string): string | undefined {
  const url = previewUrlCache.get(id)
    ?? (sha256?.trim() ? previewUrlCache.get(`sha:${sha256.trim()}`) : undefined)
    ?? (path?.trim() ? previewUrlCache.get(`path:${path.trim()}`) : undefined);
  if (url) {
    const set = previewUrlAliases.get(url);
    if (set) {
      previewUrlAliases.delete(url);
      previewUrlAliases.set(url, set);
    }
  }
  return url;
}

export function revokeAttachmentPreviewUrl(id: string): void {
  const url = previewUrlCache.get(id);
  if (!url) return;
  previewUrlCache.delete(id);
  dropPreviewUrlEntry(url);
}

export function clearAttachmentPreviewUrlCache(): void {
  for (const url of Array.from(previewUrlAliases.keys())) revokeBlobUrlSafe(url);
  previewUrlAliases.clear();
  previewUrlCache.clear();
}

registerAccountPurgeHook('attachment_preview_url_cache', clearAttachmentPreviewUrlCache);

function extractExt(nameOrPath: string): string {
  const base = basenameFromPath(nameOrPath);
  const dot = base.lastIndexOf('.');
  return dot > 0 ? base.slice(dot + 1).toLowerCase() : '';
}

export const basenameFromPath = (filePath: string): string =>
  filePath.split(/[\\/]/).filter(Boolean).pop() ?? filePath;

export function inferAttachmentMime(nameOrPath: string, browserType = ''): string {
  const cleanType = browserType.trim().toLowerCase();
  if (cleanType && cleanType !== 'application/octet-stream') return cleanType;
  const ext = extractExt(nameOrPath);
  return (ext && EXT_MIME_MAP[ext]) || cleanType || 'application/octet-stream';
}

export function inferAttachmentKind(mime: string, nameOrPath = ''): AttachmentKind {
  const lower = mime.toLowerCase();
  if (lower.startsWith('image/')) return 'image';
  if (lower.startsWith('video/')) return 'video';
  if (lower.startsWith('audio/')) return 'audio';
  const ext = extractExt(nameOrPath);
  if (ext in IMAGE_MIME) return 'image';
  if (ext in VIDEO_MIME) return 'video';
  return ext in AUDIO_MIME ? 'audio' : 'file';
}

export function attachmentKindLabel(kind: AttachmentKind, mime = '', name = ''): string {
  if (mime === 'inode/directory') return '文件夹';
  if (kind === 'image') return '图片';
  if (kind === 'video') return '视频';
  if (kind === 'audio') return '音频';
  return resolveFileCardMeta(name, mime).label;
}

export const attachmentKindIcon = (kind: AttachmentKind, mime = '', name = ''): IconName =>
  resolveFileSemanticIcon(mime, name, kind);

export function formatAttachmentSize(bytes: number): string {
  if (!Number.isFinite(bytes) || bytes <= 0) return '';
  if (bytes < 1024) return `${bytes} B`;
  if (bytes < 1024 * 1024) return `${(bytes / 1024).toFixed(1)} KB`;
  if (bytes < 1024 * 1024 * 1024) return `${(bytes / (1024 * 1024)).toFixed(1)} MB`;
  return `${(bytes / (1024 * 1024 * 1024)).toFixed(1)} GB`;
}

export async function pickHostDialogAttachments(): Promise<ComposerAttachmentItem[] | null> {
  if (typeof window === 'undefined' || typeof window.bfHost?.openFileDialog !== 'function') return null;
  const paths = await hostBridge.openFileDialog({ multiple: true });
  return paths.length > 0 ? buildAttachmentsFromPaths(paths) : [];
}

export async function pickHostDirectoryAttachment(): Promise<ComposerAttachmentItem | null> {
  if (typeof window === 'undefined' || typeof window.bfHost?.openDirDialog !== 'function') return null;
  const cleaned = (await hostBridge.openDirDialog({ title: '选择文件夹上下文' }))?.trim() ?? '';
  return cleaned
    ? { id: nextAttachmentId(), name: basenameFromPath(cleaned), path: cleaned, mime: 'inode/directory', size: 0, kind: 'file', deliveryMode: 'path_ref' }
    : null;
}

const nextAttachmentId = (): string => `${Date.now()}-${Math.random().toString(36).slice(2, 8)}`;

export function buildComposerAttachments(files: readonly File[]): ComposerAttachmentItem[] {
  return files.map((f) => {
    const localPath = hostBridge.getPathForFile(f);
    const name = f.name || (localPath ? basenameFromPath(localPath) : 'attachment');
    const mime = inferAttachmentMime(localPath || name, f.type);
    const kind = inferAttachmentKind(mime, localPath || name);
    const size = typeof f.size === 'number' && Number.isFinite(f.size) ? f.size : 0;
    const isLarge = size > LARGE_FILE_PATH_REF_BYTES;
    const deliveryMode: AttachmentDeliveryMode =
      isLarge || (Boolean(localPath) && kind !== 'image') ? 'path_ref' : 'inline';
    const id = nextAttachmentId();
    const previewUrl =
      !isLarge && kind === 'image' && typeof URL !== 'undefined' && typeof URL.createObjectURL === 'function'
        ? URL.createObjectURL(f)
        : undefined;
    if (previewUrl) registerAttachmentPreviewUrl(id, previewUrl, { path: localPath });
    return {
      id, name, ...(localPath ? { path: localPath } : {}), rawFile: f, mime, size, kind, deliveryMode,
      ...(previewUrl ? { previewUrl } : {}),
    };
  });
}

export function buildAttachmentsFromPaths(paths: readonly string[]): ComposerAttachmentItem[] {
  const out: ComposerAttachmentItem[] = [];
  for (const raw of paths) {
    const cleaned = raw.trim();
    if (!cleaned) continue;
    const name = basenameFromPath(cleaned);
    const mime = inferAttachmentMime(name);
    const kind = inferAttachmentKind(mime, name);
    out.push({ id: nextAttachmentId(), name, path: cleaned, mime, size: 0, kind, deliveryMode: kind !== 'image' ? 'path_ref' : 'inline' });
  }
  return out;
}

export const attachmentsFromLocalPaths = (paths: readonly string[]): ComposerAttachmentItem[] =>
  buildAttachmentsFromPaths(paths);

export function extractDataTransferFiles(data: DataTransfer | null): File[] {
  if (!data) return [];
  if (data.files && data.files.length > 0) return Array.from(data.files);
  const files: File[] = [];
  for (const item of Array.from(data.items ?? [])) {
    if (item.kind !== 'file') continue;
    const f = item.getAsFile();
    if (f) files.push(f);
  }
  return files;
}

const ATT_LINE_RE = /^\[(?:图片|视频|音频|文件|文件夹): [^\]]+\](?: .+)?$/;
export const stripAttachmentMarkerLines = (content: string, hasAttachments: boolean): string =>
  !hasAttachments || !content
    ? content
    : content.split('\n').filter((line) => !ATT_LINE_RE.test(line.trim())).join('\n').trim();

export function attachmentsFromFileInput(ev: Event): ComposerAttachmentItem[] {
  const input = ev.currentTarget as HTMLInputElement;
  const files = Array.from(input.files ?? []);
  input.value = '';
  return files.length > 0 ? buildComposerAttachments(files) : [];
}

export function attachmentsFromTransfer(data: DataTransfer | null): ComposerAttachmentItem[] {
  const files = extractDataTransferFiles(data);
  return files.length > 0 ? buildComposerAttachments(files) : [];
}

/**
 * Resolves native OS clipboard file paths (Finder Cmd+V / Windows CF_HDROP) first,
 * falling back to browser DataTransfer files or async host clipboard when available.
 */
export function resolveTransferAttachments(
  data: DataTransfer | null,
  ev: Event,
  isDrop: boolean,
  onAsyncFallback?: (items: ComposerAttachmentItem[]) => void,
): { items: ComposerAttachmentItem[]; handled: boolean } {
  if (!isDrop) {
    const nativePaths = hostBridge.readClipboardFilePathsSync();
    if (nativePaths.length > 0) {
      ev.preventDefault();
      return { items: attachmentsFromLocalPaths(nativePaths), handled: true };
    }
  }
  const added = attachmentsFromTransfer(data);
  if (isDrop || added.length > 0) ev.preventDefault();
  if (added.length > 0) return { items: added, handled: true };
  if (
    !isDrop &&
    !(data?.getData('text/plain') ?? '') &&
    onAsyncFallback &&
    typeof window !== 'undefined' &&
    typeof window.bfHost?.readClipboardFilePathsSync !== 'function' &&
    typeof window.bfHost?.readClipboardFilePaths === 'function'
  ) {
    void hostBridge.readClipboardFilePaths().then((paths) => {
      const items = attachmentsFromLocalPaths(paths);
      if (items.length > 0) onAsyncFallback(items);
    });
  }
  return { items: [], handled: false };
}

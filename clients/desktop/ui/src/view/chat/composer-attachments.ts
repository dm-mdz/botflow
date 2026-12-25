import type { VendorId } from '../../gen/vendors.gen';
import { resolveFileSemanticIcon } from '../../lib/file-types';
import { hostBridge } from '../../rpc/host_bridge';
import { acctUsageStore } from '../../stores/acct_usage.svelte';
import type { MessageDeliveryMode } from '../../stores/chat_normalizers';
import type { IconName } from '../common/icon-paths';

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

const IMAGE_MIME: Record<string, string> = {
  png: 'image/png',
  jpg: 'image/jpeg',
  jpeg: 'image/jpeg',
  gif: 'image/gif',
  webp: 'image/webp',
  bmp: 'image/bmp',
  svg: 'image/svg+xml',
  ico: 'image/x-icon',
  avif: 'image/avif',
  tif: 'image/tiff',
  tiff: 'image/tiff',
  heic: 'image/heic',
};

const VIDEO_MIME: Record<string, string> = {
  mp4: 'video/mp4',
  mov: 'video/quicktime',
  mkv: 'video/x-matroska',
  webm: 'video/webm',
  avi: 'video/x-msvideo',
  m4v: 'video/x-m4v',
  wmv: 'video/x-ms-wmv',
  flv: 'video/x-flv',
  '3gp': 'video/3gpp',
};

const AUDIO_MIME: Record<string, string> = {
  mp3: 'audio/mpeg',
  wav: 'audio/wav',
  ogg: 'audio/ogg',
  flac: 'audio/flac',
  m4a: 'audio/mp4',
  aac: 'audio/aac',
  opus: 'audio/opus',
  wma: 'audio/x-ms-wma',
  amr: 'audio/amr',
};

const DOC_CODE_MIME: Record<string, string> = {
  pdf: 'application/pdf',
  doc: 'application/msword',
  docx: 'application/vnd.openxmlformats-officedocument.wordprocessingml.document',
  xls: 'application/vnd.ms-excel',
  xlsx: 'application/vnd.openxmlformats-officedocument.spreadsheetml.sheet',
  ppt: 'application/vnd.ms-powerpoint',
  pptx: 'application/vnd.openxmlformats-officedocument.presentationml.presentation',
  txt: 'text/plain',
  md: 'text/markdown',
  csv: 'text/csv',
  rtf: 'application/rtf',
  log: 'text/plain',
  zip: 'application/zip',
  tar: 'application/x-tar',
  gz: 'application/gzip',
  '7z': 'application/x-7z-compressed',
  rar: 'application/vnd.rar',
  json: 'application/json',
  yaml: 'application/yaml',
  yml: 'application/yaml',
  xml: 'application/xml',
  toml: 'application/toml',
  ini: 'text/plain',
  html: 'text/html',
  htm: 'text/html',
  css: 'text/css',
  js: 'text/javascript',
  mjs: 'text/javascript',
  cjs: 'text/javascript',
  ts: 'text/typescript',
  tsx: 'text/typescript',
  jsx: 'text/javascript',
  svelte: 'text/plain',
  vue: 'text/plain',
  py: 'text/x-python',
  c: 'text/x-c',
  h: 'text/x-c',
  cpp: 'text/x-c++',
  hpp: 'text/x-c++',
  rs: 'text/x-rust',
  go: 'text/x-go',
  java: 'text/x-java',
  sh: 'text/x-shellscript',
  ps1: 'text/plain',
  sql: 'application/sql',
};

const EXT_MIME_MAP: Record<string, string> = {
  ...IMAGE_MIME,
  ...VIDEO_MIME,
  ...AUDIO_MIME,
  ...DOC_CODE_MIME,
};

const previewUrlCache = new Map<string, string>();

export function registerAttachmentPreviewUrl(id: string, url: string): void {
  previewUrlCache.set(id, url);
}

export function getAttachmentPreviewUrl(id: string): string | undefined {
  return previewUrlCache.get(id);
}

export function revokeAttachmentPreviewUrl(id: string): void {
  const url = previewUrlCache.get(id);
  if (url) {
    if (typeof URL !== 'undefined' && typeof URL.revokeObjectURL === 'function' && url.startsWith('blob:')) {
      URL.revokeObjectURL(url);
    }
    previewUrlCache.delete(id);
  }
}

function extractExt(nameOrPath: string): string {
  const base = basenameFromPath(nameOrPath);
  const dot = base.lastIndexOf('.');
  return dot > 0 ? base.slice(dot + 1).toLowerCase() : '';
}

export function basenameFromPath(filePath: string): string {
  const parts = filePath.split(/[\\/]/).filter(Boolean);
  return parts[parts.length - 1] ?? filePath;
}

export function inferAttachmentMime(nameOrPath: string, browserType = ''): string {
  const cleanType = browserType.trim().toLowerCase();
  if (cleanType && cleanType !== 'application/octet-stream') {
    return cleanType;
  }
  const ext = extractExt(nameOrPath);
  if (ext && EXT_MIME_MAP[ext]) {
    return EXT_MIME_MAP[ext];
  }
  return cleanType || 'application/octet-stream';
}

export function inferAttachmentKind(mime: string, nameOrPath = ''): AttachmentKind {
  const lower = mime.toLowerCase();
  if (lower.startsWith('image/')) return 'image';
  if (lower.startsWith('video/')) return 'video';
  if (lower.startsWith('audio/')) return 'audio';
  const ext = extractExt(nameOrPath);
  if (ext in IMAGE_MIME) return 'image';
  if (ext in VIDEO_MIME) return 'video';
  if (ext in AUDIO_MIME) return 'audio';
  return 'file';
}

export function attachmentKindLabel(kind: AttachmentKind, mime = '', name = ''): string {
  if (mime === 'inode/directory') return '文件夹';
  const lowMime = mime.toLowerCase();
  const ext = extractExt(name);
  if (lowMime === 'application/pdf' || ext === 'pdf') return 'PDF';
  if (
    lowMime.includes('spreadsheet') ||
    lowMime === 'application/vnd.ms-excel' ||
    ext === 'xlsx' ||
    ext === 'xls'
  ) {
    return 'Excel';
  }
  if (lowMime === 'text/csv' || ext === 'csv') return 'CSV';
  if (
    lowMime.includes('presentation') ||
    lowMime === 'application/vnd.ms-powerpoint' ||
    ext === 'pptx' ||
    ext === 'ppt'
  ) {
    return 'PPT';
  }
  if (
    lowMime.includes('wordprocessingml') ||
    lowMime === 'application/msword' ||
    ext === 'docx' ||
    ext === 'doc'
  ) {
    return 'Word';
  }
  switch (kind) {
    case 'image':
      return '图片';
    case 'video':
      return '视频';
    case 'audio':
      return '音频';
    default:
      return '文件';
  }
}

export function attachmentKindIcon(kind: AttachmentKind, mime = '', name = ''): IconName {
  return resolveFileSemanticIcon(mime, name, kind);
}

export function formatAttachmentSize(bytes: number): string {
  if (!Number.isFinite(bytes) || bytes <= 0) return '';
  if (bytes < 1024) return `${bytes} B`;
  if (bytes < 1024 * 1024) return `${(bytes / 1024).toFixed(1)} KB`;
  if (bytes < 1024 * 1024 * 1024) return `${(bytes / (1024 * 1024)).toFixed(1)} MB`;
  return `${(bytes / (1024 * 1024 * 1024)).toFixed(1)} GB`;
}

export async function pickHostDialogAttachments(): Promise<ComposerAttachmentItem[] | null> {
  if (typeof window === 'undefined' || typeof window.bfHost?.openFileDialog !== 'function') {
    return null;
  }
  const paths = await hostBridge.openFileDialog({ multiple: true });
  return paths.length > 0 ? buildAttachmentsFromPaths(paths) : [];
}

export async function pickHostDirectoryAttachment(): Promise<ComposerAttachmentItem | null> {
  if (typeof window === 'undefined' || typeof window.bfHost?.openDirDialog !== 'function') {
    return null;
  }
  const dir = await hostBridge.openDirDialog({ title: '选择文件夹上下文' });
  const cleaned = dir?.trim() ?? '';
  if (!cleaned) return null;
  return {
    id: nextAttachmentId(),
    name: basenameFromPath(cleaned),
    path: cleaned,
    mime: 'inode/directory',
    size: 0,
    kind: 'file',
    deliveryMode: 'path_ref',
  };
}

function nextAttachmentId(): string {
  return `${Date.now()}-${Math.random().toString(36).slice(2, 8)}`;
}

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
    // Never create ObjectURL for >20 MiB files or videos/non-images.
    const previewUrl =
      !isLarge &&
      kind === 'image' &&
      typeof URL !== 'undefined' &&
      typeof URL.createObjectURL === 'function'
        ? URL.createObjectURL(f)
        : undefined;
    if (previewUrl) registerAttachmentPreviewUrl(id, previewUrl);
    return {
      id,
      name,
      ...(localPath ? { path: localPath } : { rawFile: f }),
      mime,
      size,
      kind,
      deliveryMode,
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
    out.push({
      id: nextAttachmentId(),
      name,
      path: cleaned,
      mime,
      size: 0,
      kind,
      deliveryMode: kind !== 'image' ? 'path_ref' : 'inline',
    });
  }
  return out;
}

export function attachmentsFromLocalPaths(paths: readonly string[]): ComposerAttachmentItem[] {
  return buildAttachmentsFromPaths(paths);
}

export function extractDataTransferFiles(data: DataTransfer | null): File[] {
  if (!data) return [];
  const files: File[] = [];
  if (data.files && data.files.length > 0) {
    for (const f of Array.from(data.files)) files.push(f);
    return files;
  }
  if (data.items && data.items.length > 0) {
    for (const item of Array.from(data.items)) {
      if (item.kind === 'file') {
        const f = item.getAsFile();
        if (f) files.push(f);
      }
    }
  }
  return files;
}

const ATT_LINE_RE = /^\[(?:图片|视频|音频|文件|文件夹): [^\]]+\](?: .+)?$/;
export function stripAttachmentMarkerLines(content: string, hasAttachments: boolean): string {
  if (!hasAttachments || !content) return content;
  return content
    .split('\n')
    .filter((line) => !ATT_LINE_RE.test(line.trim()))
    .join('\n')
    .trim();
}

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

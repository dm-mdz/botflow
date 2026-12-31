import {
  classifyLocalPreviewKind, isImageFilePath, isKnownLocalFileExt,
  type FilePreviewKind as LocalFilePreviewKind,
} from '../../lib/file_types';
import {
  isCoreFilePreviewUrl as isCoreFilePreviewUrlCore,
  toCoreImageOriginalUrl, toCoreImageThumbUrl,
} from '../../bindings/files.svelte';
import type { MediaPreviewTarget } from '../../bindings/media_preview.svelte';
import { isLocalPathCompatibleWithCurrentHost, type HostOsFamily } from '../chat';

export { isLocalPathCompatibleWithCurrentHost, toCoreImageOriginalUrl, toCoreImageThumbUrl, type HostOsFamily };

export type MediaPreviewContext = Pick<
  MediaPreviewTarget,
  'projId' | 'convId' | 'botId' | 'attachId' | 'sha256' | 'deviceId' | 'mimeType'
> & {
  previewUrl?: string; thumbUrl?: string; isLocal?: boolean;
  canInlinePreview?: boolean; sourceDeviceId?: string; fileExt?: string;
};

export interface SavePreviewFileOptions {
  tokenUrl: string; fileName: string; mimeType?: string;
  reissueToken?: () => Promise<string | null>; signal?: AbortSignal;
}

export interface LocalMediaRef {
  path: string; name: string; kind: LocalFilePreviewKind; isImage: boolean;
  previewUrl?: string; thumbUrl?: string; isLocal?: boolean;
  canInlinePreview?: boolean; sourceDeviceId?: string; fileExt?: string;
}

const WIN_ROOT_RE = /^[A-Za-z]:[\\/]/;
const UNIX_ROOT_RE = /^\/(?:Users|home|tmp|var|opt|Applications|Volumes)\//;
const TRAVERSAL_SEG_RE = /(?:^|[\\/])\.\.(?:[\\/]|$)/;
const NON_LOCAL_SCHEME_RE = /^(?:https?|javascript|data|vbscript):/i;
const FILE_URI_PREFIX_RE = /^file:\/\/(?:localhost)?\//i;
const CTRL_CHAR_RE = /[\x00-\x1f\x7f]/;

export const basenameOfLocalPath = (localPath: string): string => {
  const parts = localPath.split(/[\\/]/).filter(Boolean);
  return parts[parts.length - 1] ?? localPath;
};

export const classifyLocalFile = (localPath: string): LocalFilePreviewKind => classifyLocalPreviewKind(localPath);
export const isPreviewableImagePath = (localPath: string): boolean => isImageFilePath(localPath);
export const isCoreFilePreviewUrl = (rawUrl: string | null | undefined): boolean =>
  typeof rawUrl === 'string' && isCoreFilePreviewUrlCore(rawUrl);

export function normalizeLocalFileHref(raw: string): string | null {
  let s = raw.trim().replace(/[),.;:!?'"`]+$/, '');
  if (!s || s.length > 2048 || CTRL_CHAR_RE.test(s) || NON_LOCAL_SCHEME_RE.test(s)) return null;
  const fromFileUri = FILE_URI_PREFIX_RE.test(s);
  if (fromFileUri) s = s.replace(FILE_URI_PREFIX_RE, '');
  for (const sep of ['#', '?']) {
    const idx = s.indexOf(sep);
    if (idx > 0 && (fromFileUri || isKnownLocalFileExt(s.slice(0, idx)))) s = s.slice(0, idx);
  }
  s = s.trim();
  if (/%[0-9a-fA-F]{2}/.test(s)) {
    try {
      s = decodeURIComponent(s);
    } catch {
      s = s.replace(/%(?:[0-9a-fA-F]{2})+/g, (m) => {
        try { return decodeURIComponent(m); } catch { return m; }
      });
    }
  }
  if (/^\/[A-Za-z]:[\\/]/.test(s)) s = s.slice(1);
  if (fromFileUri && !WIN_ROOT_RE.test(s) && !s.startsWith('/')) s = `/${s}`;
  s = s.replace(/:(\d+)(?::\d+)?(?:-\d+(?::\d+)?)?$/, '').trim();
  if (!s || CTRL_CHAR_RE.test(s) || TRAVERSAL_SEG_RE.test(s)) return null;
  if (!WIN_ROOT_RE.test(s) && !(fromFileUri ? s.startsWith('/') : UNIX_ROOT_RE.test(s))) return null;
  const hasExt = isKnownLocalFileExt(s) || (fromFileUri && !/[\\/]$/.test(s) && /[\\/][^\\/]+\.[A-Za-z0-9_-]{1,16}$/.test(s));
  return /[\\/]/.test(s) && hasExt ? s : null;
}

export function toEncodedFileUri(localPath: string): string {
  const trimmed = localPath.trim();
  if (FILE_URI_PREFIX_RE.test(trimmed)) {
    const norm = normalizeLocalFileHref(trimmed);
    return norm ? toEncodedFileUri(norm) : trimmed;
  }
  const slash = trimmed.replace(/\\/g, '/');
  const isWin = WIN_ROOT_RE.test(slash);
  const segs = (isWin ? slash.slice(2) : slash).split('/').filter(Boolean).map(encodeURIComponent);
  return isWin ? `file:///${slash.slice(0, 2)}/${segs.join('/')}` : `file:///${segs.join('/')}`;
}

export const toLocalMediaPreviewUrl = (localPath: string): string => toEncodedFileUri(localPath);

export function toSafeLocalMediaPreviewUrl(localPath: string | null | undefined, hostOs?: HostOsFamily): string | null {
  const raw = typeof localPath === 'string' ? localPath.trim() : '';
  if (!raw) return null;
  const decoded = FILE_URI_PREFIX_RE.test(raw) ? (normalizeLocalFileHref(raw) ?? raw) : raw;
  return isLocalPathCompatibleWithCurrentHost(decoded, hostOs) ? toEncodedFileUri(decoded) : null;
}

function extractLegacyBotflowLocalMediaPath(rawUrl: string): string | null {
  if (!rawUrl.trim().toLowerCase().startsWith('botflow://app/__local_media?')) return null;
  try {
    const u = new URL(rawUrl.trim());
    return u.protocol === 'botflow:' && u.hostname === 'app' && u.pathname === '/__local_media'
      ? (u.searchParams.get('path') ?? '')
      : null;
  } catch { return null; }
}

export function normalizeDisplayMediaUrl(rawUrl: string | null | undefined): string {
  const trimmed = typeof rawUrl === 'string' ? rawUrl.trim() : '';
  if (!trimmed) return '';
  const legacyPath = extractLegacyBotflowLocalMediaPath(trimmed);
  if (legacyPath !== null) {
    const resolved = normalizeLocalFileHref(legacyPath) ?? resolveAttachmentLocalPath(legacyPath);
    return resolved ? (toSafeLocalMediaPreviewUrl(resolved) ?? '') : '';
  }
  if (/^file:\/\//i.test(trimmed)) return toSafeLocalMediaPreviewUrl(trimmed) ?? '';
  if (/^(?:https?|data|blob):/i.test(trimmed) || isCoreFilePreviewUrl(trimmed)) return trimmed;
  const local = normalizeLocalFileHref(trimmed);
  return local ? (toSafeLocalMediaPreviewUrl(local) ?? '') : trimmed;
}

export function resolveAttachmentLocalPath(rawPath: string | null | undefined, projectWorkdir?: string | null): string | null {
  const cleaned = typeof rawPath === 'string' ? rawPath.trim() : '';
  if (!cleaned || cleaned.length > 2048 || CTRL_CHAR_RE.test(cleaned) || NON_LOCAL_SCHEME_RE.test(cleaned)) return null;
  const norm = /^\/[A-Za-z]:[\\/]/.test(cleaned) ? cleaned.slice(1) : cleaned;
  if (TRAVERSAL_SEG_RE.test(norm)) return null;
  if (WIN_ROOT_RE.test(norm) || norm.startsWith('/')) return norm;
  const base = typeof projectWorkdir === 'string' ? projectWorkdir.trim() : '';
  if (!base || CTRL_CHAR_RE.test(base) || TRAVERSAL_SEG_RE.test(base) || (!WIN_ROOT_RE.test(base) && !base.startsWith('/'))) return null;
  const rel = norm.replace(/^(?:\.[\\/])+/, '').replace(/^[\\/]+/, '');
  if (!rel || TRAVERSAL_SEG_RE.test(rel)) return null;
  const sep = base.includes('\\') && !base.startsWith('/') ? '\\' : '/';
  return `${base.replace(/[\\/]+$/, '')}${sep}${rel.replace(/[\\/]+/g, sep)}`;
}

export function parseLocalMediaImageUrl(rawUrl: string): string | null {
  const trimmed = rawUrl.trim();
  const candidate = FILE_URI_PREFIX_RE.test(trimmed) ? trimmed : extractLegacyBotflowLocalMediaPath(trimmed);
  if (candidate === null) return null;
  const normalized = normalizeLocalFileHref(candidate);
  return normalized && classifyLocalFile(normalized) === 'image' ? normalized : null;
}

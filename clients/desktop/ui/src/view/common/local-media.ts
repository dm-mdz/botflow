import {
  classifyLocalPreviewKind,
  isImageFilePath,
  isKnownLocalFileExt,
  type FilePreviewKind as LocalFilePreviewKind,
} from '../../lib/file-types';
import {
  hostBridge,
  isControlOnlyHost,
  isTouchTabletHost,
  type HostOpResult,
} from '../../rpc/host_bridge';
import { clusterStore } from '../../stores/cluster.svelte';
import { mediaPreviewStore, type MediaPreviewTarget } from '../../stores/media_preview.svelte';
import { routerStore } from '../../stores/router.svelte';
import {
  isLocalPathCompatibleWithCurrentHost,
  type HostOsFamily,
} from '../chat/tool-media-path';

export { isLocalPathCompatibleWithCurrentHost, type HostOsFamily };

export type MediaPreviewContext = Pick<
  MediaPreviewTarget,
  'projId' | 'convId' | 'botId' | 'attachId' | 'sha256' | 'deviceId' | 'mimeType'
>;

export interface SavePreviewFileOptions {
  tokenUrl: string;
  fileName: string;
  mimeType?: string;
  reissueToken?: () => Promise<string | null>;
  signal?: AbortSignal;
}

export interface LocalMediaRef {
  path: string;
  name: string;
  kind: LocalFilePreviewKind;
  isImage: boolean;
  previewUrl?: string;
}

const WIN_ROOT_RE = /^[A-Za-z]:[\\/]/;
const UNIX_ROOT_RE = /^\/(?:Users|home|tmp|var|opt|Applications|Volumes)\//;
const TRAVERSAL_SEG_RE = /(?:^|[\\/])\.\.(?:[\\/]|$)/;

const MD_EXPLICIT_LOCAL_TARGET_RE =
  /(!?\[[^\]]*\]\()((?:file:\/\/\/|\/?[A-Za-z]:[\\/]|\/(?:Users|home|tmp|var|opt|Applications|Volumes)\/)[^)\r\n]+)(\))/g;

const PLAIN_ROOTED_PATH_RE =
  /(^|[\s(（【「『：:,，;；])((?:[A-Za-z]:\\|\/(?:Users|home|tmp|var|opt|Applications|Volumes)\/)[^\s<>"'`()[\]{}，。；：！？]+)/g;

function hasControlChars(s: string): boolean {
  for (let i = 0; i < s.length; i += 1) {
    const code = s.charCodeAt(i);
    if (code <= 0x1f || code === 0x7f) return true;
  }
  return false;
}

export function basenameOfLocalPath(localPath: string): string {
  const parts = localPath.split(/[\\/]/).filter(Boolean);
  return parts[parts.length - 1] ?? localPath;
}

export function classifyLocalFile(localPath: string): LocalFilePreviewKind {
  return classifyLocalPreviewKind(localPath);
}

export function isPreviewableImagePath(localPath: string): boolean {
  return isImageFilePath(localPath);
}

/**
 * Validates and normalizes an explicit rooted local file path or `file:///` URI.
 * Rejects bare filenames without directory separators, relative paths, non-local schemes,
 * traversal segments, and control characters.
 */
export function normalizeLocalFileHref(raw: string): string | null {
  let s = raw.trim().replace(/[),.;:!?'"`]+$/, '');
  if (!s || s.length > 2048 || hasControlChars(s)) return null;

  const lower = s.toLowerCase();
  if (lower.startsWith('http://') || lower.startsWith('https://')) return null;
  if (
    lower.startsWith('javascript:') ||
    lower.startsWith('data:') ||
    lower.startsWith('vbscript:')
  ) {
    return null;
  }

  let fromFileUri = false;
  if (lower.startsWith('file:///')) {
    fromFileUri = true;
    s = s.slice('file:///'.length);
  }

  const hashIdx = s.indexOf('#');
  if (hashIdx > 0) {
    const beforeHash = s.slice(0, hashIdx);
    if (fromFileUri || isKnownLocalFileExt(beforeHash)) s = beforeHash;
  }
  const qIdx = s.indexOf('?');
  if (qIdx > 0) {
    const beforeQ = s.slice(0, qIdx);
    if (fromFileUri || isKnownLocalFileExt(beforeQ)) s = beforeQ;
  }
  s = s.trim();

  if (/%[0-9a-fA-F]{2}/.test(s)) {
    try {
      s = decodeURIComponent(s);
    } catch {
      return null;
    }
  }
  if (/^\/[A-Za-z]:[\\/]/.test(s)) {
    s = s.slice(1);
  }
  if (fromFileUri && !WIN_ROOT_RE.test(s) && !s.startsWith('/')) {
    s = `/${s}`;
  }
  s = s.replace(/:(\d+)(?::\d+)?(?:-\d+(?::\d+)?)?$/, '').trim();

  if (!s || hasControlChars(s) || TRAVERSAL_SEG_RE.test(s)) return null;
  if (!WIN_ROOT_RE.test(s) && !(fromFileUri ? s.startsWith('/') : UNIX_ROOT_RE.test(s))) {
    return null;
  }
  // Must contain a directory separator and a valid file extension (never bare filenames).
  if (!/[\\/]/.test(s) || !isKnownLocalFileExt(s)) return null;
  return s;
}

export function toEncodedFileUri(localPath: string): string {
  const trimmed = localPath.trim();
  if (/^file:\/\/\//i.test(trimmed)) {
    const normalizedFromUri = normalizeLocalFileHref(trimmed);
    if (normalizedFromUri) return toEncodedFileUri(normalizedFromUri);
    return trimmed;
  }
  const normalized = trimmed.replace(/\\/g, '/');
  if (WIN_ROOT_RE.test(normalized)) {
    const drive = normalized.slice(0, 2);
    const segs = normalized
      .slice(2)
      .split('/')
      .filter((s) => s.length > 0)
      .map((s) => encodeURIComponent(s));
    return `file:///${drive}/${segs.join('/')}`;
  }
  const segs = normalized
    .split('/')
    .filter((s) => s.length > 0)
    .map((s) => encodeURIComponent(s));
  return `file:///${segs.join('/')}`;
}

export function toLocalMediaPreviewUrl(localPath: string): string {
  return toEncodedFileUri(localPath);
}

export function toSafeLocalMediaPreviewUrl(
  localPath: string | null | undefined,
  hostOs?: HostOsFamily,
): string | null {
  const raw = typeof localPath === 'string' ? localPath.trim() : '';
  if (!raw) return null;
  const decoded = /^file:\/\/\//i.test(raw) ? (normalizeLocalFileHref(raw) ?? raw) : raw;
  if (!isLocalPathCompatibleWithCurrentHost(decoded, hostOs)) return null;
  return toEncodedFileUri(decoded);
}

function extractLegacyBotflowLocalMediaPath(rawUrl: string): string | null {
  const trimmed = rawUrl.trim();
  if (!trimmed.toLowerCase().startsWith('botflow://app/__local_media?')) return null;
  try {
    const parsed = new URL(trimmed);
    if (
      parsed.protocol !== 'botflow:' ||
      parsed.hostname !== 'app' ||
      parsed.pathname !== '/__local_media'
    ) {
      return null;
    }
    return parsed.searchParams.get('path') ?? '';
  } catch {
    return null;
  }
}

export function normalizeDisplayMediaUrl(rawUrl: string | null | undefined): string {
  const trimmed = typeof rawUrl === 'string' ? rawUrl.trim() : '';
  if (!trimmed) return '';
  const legacyPath = extractLegacyBotflowLocalMediaPath(trimmed);
  if (legacyPath !== null) {
    const resolved = normalizeLocalFileHref(legacyPath) ?? resolveAttachmentLocalPath(legacyPath);
    return resolved ? (toSafeLocalMediaPreviewUrl(resolved) ?? '') : '';
  }
  const lower = trimmed.toLowerCase();
  if (lower.startsWith('file://')) {
    return toSafeLocalMediaPreviewUrl(trimmed) ?? '';
  }
  if (
    lower.startsWith('http://') ||
    lower.startsWith('https://') ||
    lower.startsWith('data:') ||
    lower.startsWith('blob:') ||
    isCoreFilePreviewUrl(trimmed)
  ) {
    return trimmed;
  }
  const local = normalizeLocalFileHref(trimmed);
  return local ? (toSafeLocalMediaPreviewUrl(local) ?? '') : trimmed;
}

export function isCoreFilePreviewUrl(rawUrl: string | null | undefined): boolean {
  if (!rawUrl) return false;
  const low = rawUrl.trim().toLowerCase();
  if (low.startsWith('file://') || low.startsWith('data:') || low.startsWith('blob:')) {
    return false;
  }
  return /\/file\/[^/?#]+/i.test(rawUrl);
}

export function toCoreImageThumbUrl(rawUrl: string, maxEdge = 640): string {
  const trimmed = rawUrl.trim();
  if (!trimmed || !isCoreFilePreviewUrl(trimmed)) return trimmed;
  try {
    const isRelative = trimmed.startsWith('/');
    const parsed = new URL(trimmed, 'http://127.0.0.1');
    parsed.searchParams.set('thumb', '1');
    parsed.searchParams.set('max', String(maxEdge));
    return isRelative ? `${parsed.pathname}${parsed.search}${parsed.hash}` : parsed.toString();
  } catch {
    const sep = trimmed.includes('?') ? '&' : '?';
    return `${trimmed}${sep}thumb=1&max=${maxEdge}`;
  }
}

export function toCoreImageOriginalUrl(rawUrl: string): string {
  const trimmed = rawUrl.trim();
  if (!trimmed || !isCoreFilePreviewUrl(trimmed)) return trimmed;
  try {
    const isRelative = trimmed.startsWith('/');
    const parsed = new URL(trimmed, 'http://127.0.0.1');
    parsed.searchParams.delete('thumb');
    parsed.searchParams.delete('max');
    return isRelative ? `${parsed.pathname}${parsed.search}${parsed.hash}` : parsed.toString();
  } catch {
    return trimmed.replace(/[?&](?:thumb|max)=[^&]*/g, '').replace(/\?$/, '');
  }
}

/**
 * Resolves an attachment path (absolute or project-relative like `.botflow/attachments/...`)
 * into a safe rooted local file path for Electron `file:///` media loading.
 * Rejects path traversal (`..`), control chars, and non-local URI schemes.
 */
export function resolveAttachmentLocalPath(
  rawPath: string | null | undefined,
  projectWorkdir?: string | null,
): string | null {
  const cleaned = typeof rawPath === 'string' ? rawPath.trim() : '';
  if (!cleaned || cleaned.length > 2048 || hasControlChars(cleaned)) return null;
  const lower = cleaned.toLowerCase();
  if (
    lower.startsWith('http://') ||
    lower.startsWith('https://') ||
    lower.startsWith('javascript:') ||
    lower.startsWith('data:') ||
    lower.startsWith('vbscript:')
  ) {
    return null;
  }
  const normalized =
    cleaned.startsWith('/') && /^\/[A-Za-z]:[\\/]/.test(cleaned) ? cleaned.slice(1) : cleaned;
  if (TRAVERSAL_SEG_RE.test(normalized)) return null;
  if (WIN_ROOT_RE.test(normalized) || normalized.startsWith('/')) {
    return normalized;
  }
  const base = typeof projectWorkdir === 'string' ? projectWorkdir.trim() : '';
  if (!base || hasControlChars(base) || TRAVERSAL_SEG_RE.test(base)) return null;
  if (!WIN_ROOT_RE.test(base) && !base.startsWith('/')) return null;
  const rel = normalized.replace(/^(?:\.[\\/])+/, '').replace(/^[\\/]+/, '');
  if (!rel || TRAVERSAL_SEG_RE.test(rel)) return null;
  const sep = base.includes('\\') && !base.startsWith('/') ? '\\' : '/';
  const trimmedBase = base.replace(/[\\/]+$/, '');
  const joinedRel = rel.replace(/[\\/]+/g, sep);
  return `${trimmedBase}${sep}${joinedRel}`;
}

export function parseLocalMediaImageUrl(rawUrl: string): string | null {
  const trimmed = rawUrl.trim();
  const lower = trimmed.toLowerCase();
  if (lower.startsWith('file:///')) {
    const normalized = normalizeLocalFileHref(trimmed);
    if (!normalized || classifyLocalFile(normalized) !== 'image') return null;
    return normalized;
  }
  const legacyPath = extractLegacyBotflowLocalMediaPath(trimmed);
  if (legacyPath === null) return null;
  const normalized = normalizeLocalFileHref(legacyPath);
  if (!normalized || classifyLocalFile(normalized) !== 'image') return null;
  return normalized;
}

function transformMarkdownProseSegment(segment: string): string {
  // 1. Protect and normalize explicit Markdown links/images pointing to local paths.
  const placeholders: string[] = [];
  const withProtectedMd = segment.replace(
    MD_EXPLICIT_LOCAL_TARGET_RE,
    (full, prefix: string, rawTarget: string, suffix: string) => {
      const normalized = normalizeLocalFileHref(rawTarget);
      if (!normalized) return full;
      const token = `\uE000BFMD${placeholders.length}\uE001`;
      placeholders.push(`${prefix}${toEncodedFileUri(normalized)}${suffix}`);
      return token;
    },
  );

  // 2. Linkify explicit rooted local file paths in plain prose (never bare filenames).
  const linkified = withProtectedMd.replace(
    PLAIN_ROOTED_PATH_RE,
    (full, lead: string, rawPath: string) => {
      const normalized = normalizeLocalFileHref(rawPath);
      if (!normalized) return full;
      const escapedLabel = normalized.replace(/[[\]\\]/g, (ch) => `\\${ch}`);
      return `${lead}[${escapedLabel}](${toEncodedFileUri(normalized)})`;
    },
  );

  // 3. Restore explicit Markdown links/images.
  return linkified.replace(/\uE000BFMD(\d+)\uE001/g, (_m, idxStr: string) => {
    const idx = Number.parseInt(idxStr, 10);
    return placeholders[idx] ?? '';
  });
}

function transformLineOutsideInlineCode(line: string): string {
  const parts: string[] = [];
  let i = 0;
  let plainStart = 0;
  while (i < line.length) {
    if (line[i] === '`') {
      if (i > plainStart) {
        parts.push(transformMarkdownProseSegment(line.slice(plainStart, i)));
      }
      let ticks = 0;
      while (i + ticks < line.length && line[i + ticks] === '`') ticks += 1;
      const delim = '`'.repeat(ticks);
      const closeIdx = line.indexOf(delim, i + ticks);
      if (closeIdx === -1) {
        parts.push(line.slice(i));
        return parts.join('');
      }
      parts.push(line.slice(i, closeIdx + ticks));
      i = closeIdx + ticks;
      plainStart = i;
    } else {
      i += 1;
    }
  }
  if (plainStart < line.length) {
    parts.push(transformMarkdownProseSegment(line.slice(plainStart)));
  }
  return parts.join('');
}

/**
 * Rewrites explicit Markdown local links/images (including Windows backslashes)
 * and plain-text rooted local file paths into clean `file:///` Markdown links/images
 * while leaving fenced code blocks and inline code spans completely untouched.
 */
export function preprocessMarkdownLocalPaths(source: string): string {
  if (!source) return source;
  const lines = source.split('\n');
  let fenceChar: '`' | '~' | null = null;
  let fenceLen = 0;

  for (let i = 0; i < lines.length; i += 1) {
    const line = lines[i]!;
    const fenceMatch = /^[ ]{0,3}(`{3,}|~{3,})/.exec(line);
    if (fenceMatch) {
      const marker = fenceMatch[1]!;
      const ch = marker[0] as '`' | '~';
      if (fenceChar === null) {
        fenceChar = ch;
        fenceLen = marker.length;
      } else if (
        ch === fenceChar &&
        marker.length >= fenceLen &&
        /^[ ]{0,3}(?:`+|~+)[ ]*$/.test(line)
      ) {
        fenceChar = null;
        fenceLen = 0;
      }
      continue;
    }
    if (fenceChar !== null) continue;
    lines[i] = transformLineOutsideInlineCode(line);
  }

  return lines.join('\n');
}

export function isFollowerOrRemotePrimaryHost(): boolean {
  if (isTouchTabletHost() || isControlOnlyHost()) return true;
  const status = clusterStore.status;
  const role = String(status?.role ?? '').trim().toUpperCase();
  if (role && role !== 'STANDALONE' && role !== 'PRIMARY') return true;
  const localDevId = String(status?.localDeviceId ?? '').trim();
  const primaryDevId = String(status?.primaryDeviceId ?? '').trim();
  if (primaryDevId && localDevId && primaryDevId !== localDevId) return true;
  return false;
}

export function isCrossDeviceOrAmbiguousOrigin(
  localPath: string,
  ctx?: MediaPreviewContext,
): boolean {
  if (isFollowerOrRemotePrimaryHost()) return true;
  if (ctx?.sha256 && ctx.sha256.trim()) return true;
  const localDevId = String(clusterStore.status?.localDeviceId ?? '').trim();
  const devId = ctx?.deviceId?.trim() ?? '';
  if (devId && (!localDevId || devId !== localDevId)) return true;
  if (localPath && !isLocalPathCompatibleWithCurrentHost(localPath)) return true;
  const hasClusterArtifactCtx = Boolean(
    ctx?.attachId || ctx?.convId || ctx?.projId || ctx?.botId,
  );
  if (!devId && hasClusterArtifactCtx) {
    const isMultiNodePrimary =
      clusterStore.status?.role === 'PRIMARY' && clusterStore.nodes.length > 1;
    const isAttachmentOrNonImage =
      Boolean(ctx?.attachId) || classifyLocalFile(localPath) !== 'image';
    if (isMultiNodePrimary || isAttachmentOrNonImage) {
      return true;
    }
  }
  return false;
}

function sanitizeDownloadFileName(raw: string): string {
  const base = basenameOfLocalPath(raw.trim()).replace(/[\\/:*?"<>|\x00-\x1f]/g, '_').trim();
  return base || 'download';
}

export function appendDownloadQuery(rawUrl: string, fileName: string): string {
  const trimmed = rawUrl.trim();
  if (!trimmed) return '';
  const cleanName = sanitizeDownloadFileName(fileName);
  try {
    const isRelative = trimmed.startsWith('/');
    const parsed = new URL(trimmed, 'http://127.0.0.1');
    parsed.searchParams.delete('thumb');
    parsed.searchParams.delete('max');
    parsed.searchParams.set('download', '1');
    parsed.searchParams.set('filename', cleanName);
    return isRelative ? `${parsed.pathname}${parsed.search}${parsed.hash}` : parsed.toString();
  } catch {
    const sep = trimmed.includes('?') ? '&' : '?';
    return `${trimmed}${sep}download=1&filename=${encodeURIComponent(cleanName)}`;
  }
}

export async function savePreviewFileToHost(opts: SavePreviewFileOptions): Promise<HostOpResult> {
  const cleanName = sanitizeDownloadFileName(opts.fileName);
  let tokenUrl = opts.tokenUrl.trim();
  if (!tokenUrl && opts.reissueToken) {
    tokenUrl = (await opts.reissueToken())?.trim() ?? '';
  }
  if (!tokenUrl) return { ok: false, error: '无法获取文件下载地址' };
  const downloadUrl = appendDownloadQuery(tokenUrl, cleanName);

  if (isTouchTabletHost()) {
    if (
      typeof window !== 'undefined' &&
      typeof window.bfHost?.downloadAndShareFile === 'function' &&
      typeof hostBridge.downloadAndShareFile === 'function'
    ) {
      return hostBridge.downloadAndShareFile({
        url: downloadUrl,
        fileName: cleanName,
        ...(opts.mimeType ? { mimeType: opts.mimeType } : {}),
      });
    }
    return { ok: false, error: '当前平板宿主不支持原生文件保存' };
  }

  try {
    let resp = await fetch(downloadUrl, { method: 'GET', signal: opts.signal });
    if ((resp.status === 404 || resp.status === 410) && opts.reissueToken) {
      const nextTokenUrl = (await opts.reissueToken())?.trim() ?? '';
      if (nextTokenUrl) {
        resp = await fetch(appendDownloadQuery(nextTokenUrl, cleanName), {
          method: 'GET',
          signal: opts.signal,
        });
      }
    }
    if (!resp.ok) return { ok: false, error: `HTTP ${resp.status}` };
    const blob = await resp.blob();
    if (
      typeof document === 'undefined' ||
      typeof URL === 'undefined' ||
      typeof URL.createObjectURL !== 'function'
    ) {
      return { ok: false, error: '当前运行环境不支持浏览器下载' };
    }
    const objUrl = URL.createObjectURL(blob);
    const anchor = document.createElement('a');
    anchor.href = objUrl;
    anchor.download = cleanName;
    anchor.rel = 'noopener noreferrer';
    anchor.style.display = 'none';
    document.body.appendChild(anchor);
    try {
      anchor.click();
    } finally {
      anchor.remove();
      setTimeout(() => {
        try {
          URL.revokeObjectURL(objUrl);
        } catch {
          // Ignore revoke failure
        }
      }, 1000);
    }
    return { ok: true };
  } catch (err) {
    return { ok: false, error: err instanceof Error ? err.message : '下载文件失败' };
  }
}

export function buildMediaPreviewTarget(
  localPath: string,
  ctx?: MediaPreviewContext,
): MediaPreviewTarget {
  const kind = classifyLocalFile(localPath);
  const crossOrigin = isCrossDeviceOrAmbiguousOrigin(localPath, ctx);
  return {
    path: localPath,
    name: basenameOfLocalPath(localPath),
    kind,
    url: crossOrigin ? '' : toLocalMediaPreviewUrl(localPath),
    ...(ctx?.projId ? { projId: ctx.projId } : {}),
    ...(ctx?.convId ? { convId: ctx.convId } : {}),
    ...(ctx?.botId ? { botId: ctx.botId } : {}),
    ...(ctx?.attachId ? { attachId: ctx.attachId } : {}),
    ...(ctx?.sha256 ? { sha256: ctx.sha256 } : {}),
    ...(ctx?.deviceId ? { deviceId: ctx.deviceId } : {}),
    ...(ctx?.mimeType ? { mimeType: ctx.mimeType } : {}),
  };
}

/**
 * Smart click router for local file links & inline images:
 * - Image -> Fullscreen Lightbox
 * - Follower / iPad / remote-primary / cross-device video & external -> MediaPreviewTab (5696)
 * - Proven local Desktop video / external -> OS default app via openExternalPath
 * - PDF / Audio / HTML / Markdown / Code / Text -> Right Workbench Previewer
 */
export function routeLocalFileClick(
  rawPath: string,
  projectWorkdir?: string | null,
  ctx?: MediaPreviewContext,
): LocalFilePreviewKind | null {
  const normalized =
    normalizeLocalFileHref(rawPath) ?? resolveAttachmentLocalPath(rawPath, projectWorkdir);
  if (!normalized) return null;
  const target = buildMediaPreviewTarget(normalized, ctx);
  if (target.kind === 'image') {
    mediaPreviewStore.openLightbox(target);
    return 'image';
  }
  if (target.kind === 'video' || target.kind === 'external') {
    if (isCrossDeviceOrAmbiguousOrigin(normalized, ctx)) {
      mediaPreviewStore.openWorkbenchFile(target);
      routerStore.openWorkbenchTab('preview');
      return target.kind;
    }
    void hostBridge.openExternalPath(target.path);
    return target.kind;
  }
  mediaPreviewStore.openWorkbenchFile(target);
  routerStore.openWorkbenchTab('preview');
  return target.kind;
}

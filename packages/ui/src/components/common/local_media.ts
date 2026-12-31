import type { FilePreviewKind as LocalFilePreviewKind } from '../../lib/file_types';
import { hostBridge, isControlOnlyHost, isTouchTabletHost, type HostOpResult } from '../../app/host_platform_adapter';
import { clusterStore } from '../../bindings/cluster.svelte';
import { mediaPreviewStore, type MediaPreviewTarget } from '../../bindings/media_preview.svelte';
import { routerStore } from '../../bindings/router.svelte';
import {
  basenameOfLocalPath, classifyLocalFile, isCoreFilePreviewUrl, isLocalPathCompatibleWithCurrentHost,
  isPreviewableImagePath, normalizeDisplayMediaUrl, normalizeLocalFileHref, parseLocalMediaImageUrl,
  resolveAttachmentLocalPath, toCoreImageOriginalUrl, toCoreImageThumbUrl, toEncodedFileUri,
  toLocalMediaPreviewUrl, toSafeLocalMediaPreviewUrl,
  type HostOsFamily, type LocalMediaRef, type MediaPreviewContext, type SavePreviewFileOptions as BaseSavePreviewFileOptions,
} from './local_media_url';
import {
  buildLoopbackFailClosedTarget, detectClusterNodeOsFamily, detectLocalPathOsFamily,
  isCoreLoopbackProxyUrl, isLoopbackBlockedTarget, isLoopbackHttpUrl, isRemoteLoopbackLink,
  isTailscalePlainHttpUrl, LOOPBACK_BLOCKED_MIME, mintRemoteTargetPreviewUrl, PEER_UNMATCHED_MIME,
  resolveDeterministicPeerDeviceId as resolvePeerDeviceBase, routePreviewOrExternalUrl,
  type PathOsFamily, type PeerDeviceRouteResult, type RemotePreviewMintContext, type RemotePreviewMintResult,
} from './preview_link_router';
import { resolveCoreFileTokenUrl } from './markdown_sanitize';

export {
  basenameOfLocalPath, buildLoopbackFailClosedTarget, classifyLocalFile, detectClusterNodeOsFamily,
  detectLocalPathOsFamily, isCoreFilePreviewUrl, isCoreLoopbackProxyUrl, isLocalPathCompatibleWithCurrentHost,
  isLoopbackBlockedTarget, isLoopbackHttpUrl, isPreviewableImagePath, isRemoteLoopbackLink,
  isTailscalePlainHttpUrl, LOOPBACK_BLOCKED_MIME, mintRemoteTargetPreviewUrl, normalizeDisplayMediaUrl,
  normalizeLocalFileHref, parseLocalMediaImageUrl, PEER_UNMATCHED_MIME, resolveAttachmentLocalPath,
  routePreviewOrExternalUrl, toCoreImageOriginalUrl, toCoreImageThumbUrl, toEncodedFileUri,
  toLocalMediaPreviewUrl, toSafeLocalMediaPreviewUrl,
  type HostOsFamily, type LocalMediaRef, type MediaPreviewContext, type PathOsFamily,
  type PeerDeviceRouteResult, type RemotePreviewMintContext, type RemotePreviewMintResult,
};

export function resolveDeterministicPeerDeviceId(opts: Parameters<typeof resolvePeerDeviceBase>[0]): PeerDeviceRouteResult {
  const base = resolvePeerDeviceBase(opts);
  if (base.status === 'matched' || !isControlOnlyHost()) return base;
  const fallbackDev = (opts.explicitDeviceId ?? '').trim()
    || String(clusterStore.status?.primaryDeviceId ?? '').trim()
    || opts.nodes.find((n) => n.isPrimary && n.online && n.deviceId)?.deviceId
    || '';
  return fallbackDev ? { status: 'matched', deviceId: fallbackDev, pathOs: base.pathOs } : base;
}

export const HTTP_DIRECT_DOWNLOAD_MAX_BYTES = 50 * 1024 * 1024;
export interface SavePreviewFileOptions extends BaseSavePreviewFileOptions { sizeBytes?: number; supportsChunkedRangeSave?: boolean; }
export interface SavePreviewFileResult extends HostOpResult { errorCode?: string; }

const DIRECT_DOWNLOAD_50MIB_ERROR = '该文件超过 50 MiB，当前版本暂不支持远程直下保存；请在本机打开原文件或稍后重试';
const DATA_OR_BLOB_URL_RE = /^(?:data:|blob:)/i;
const MD_EXPLICIT_LOCAL_TARGET_RE = /(!?\[[^\]]*\]\()((?:file:\/\/(?:localhost)?\/|\/?[A-Za-z]:[\\/]|\/(?:Users|home|tmp|var|opt|Applications|Volumes)\/)[^)\r\n]+)(\))/g;
const PLAIN_ROOTED_PATH_RE = /(^|[\s(（【「『：:,，;；])((?:[A-Za-z]:[\\/]|\/(?:Users|home|tmp|var|opt|Applications|Volumes)\/)[^\s<>"'`()[\]{}，。；：！？]+)/g;

function transformMarkdownProseSegment(segment: string): string {
  const placeholders: string[] = [];
  const protectedMd = segment.replace(MD_EXPLICIT_LOCAL_TARGET_RE, (full, prefix: string, rawTarget: string, suffix: string) => {
    const normalized = normalizeLocalFileHref(rawTarget);
    if (!normalized) return full;
    const token = `\uE000BFMD${placeholders.length}\uE001`;
    placeholders.push(`${prefix}${toEncodedFileUri(normalized)}${suffix}`);
    return token;
  });
  return protectedMd
    .replace(PLAIN_ROOTED_PATH_RE, (full, lead: string, rawPath: string) => {
      const normalized = normalizeLocalFileHref(rawPath);
      return normalized ? `${lead}[${normalized.replace(/[[\]\\]/g, (ch) => `\\${ch}`)}](${toEncodedFileUri(normalized)})` : full;
    })
    .replace(/\uE000BFMD(\d+)\uE001/g, (_m, idxStr: string) => placeholders[Number.parseInt(idxStr, 10)] ?? '');
}

function transformLineOutsideInlineCode(line: string): string {
  const parts: string[] = [];
  let i = 0, plainStart = 0;
  while (i < line.length) {
    if (line[i] !== '`') {
      i += 1;
      continue;
    }
    if (i > plainStart) parts.push(transformMarkdownProseSegment(line.slice(plainStart, i)));
    let ticks = 0;
    while (i + ticks < line.length && line[i + ticks] === '`') ticks += 1;
    const closeIdx = line.indexOf('`'.repeat(ticks), i + ticks);
    if (closeIdx === -1) return parts.concat(line.slice(i)).join('');
    parts.push(line.slice(i, closeIdx + ticks));
    i = closeIdx + ticks;
    plainStart = i;
  }
  if (plainStart < line.length) parts.push(transformMarkdownProseSegment(line.slice(plainStart)));
  return parts.join('');
}

export function preprocessMarkdownLocalPaths(source: string): string {
  if (!source) return source;
  const lines = source.split('\n');
  let fenceChar: '`' | '~' | null = null, fenceLen = 0;
  for (let i = 0; i < lines.length; i += 1) {
    const line = lines[i]!;
    const m = /^[ ]{0,3}(`{3,}|~{3,})/.exec(line);
    if (m) {
      const ch = m[1]![0] as '`' | '~';
      if (fenceChar === null) {
        fenceChar = ch;
        fenceLen = m[1]!.length;
      } else if (ch === fenceChar && m[1]!.length >= fenceLen && /^[ ]{0,3}(?:`+|~+)[ ]*$/.test(line)) {
        fenceChar = null;
        fenceLen = 0;
      }
      continue;
    }
    if (fenceChar === null) lines[i] = transformLineOutsideInlineCode(line);
  }
  return lines.join('\n');
}

export function isFollowerOrRemotePrimaryHost(): boolean {
  if (isTouchTabletHost() || isControlOnlyHost()) return true;
  const st = clusterStore.status;
  const role = String(st?.role ?? '').trim().toUpperCase();
  if (role && role !== 'STANDALONE' && role !== 'PRIMARY') return true;
  const localDev = String(st?.localDeviceId ?? '').trim();
  const primaryDev = String(st?.primaryDeviceId ?? '').trim();
  return Boolean(primaryDev && localDev && primaryDev !== localDev);
}

export function isCrossDeviceOrAmbiguousOrigin(localPath: string, ctx?: MediaPreviewContext): boolean {
  if (ctx?.isLocal === false || isFollowerOrRemotePrimaryHost() || ctx?.sha256?.trim()) return true;
  const localDevId = String(clusterStore.status?.localDeviceId ?? '').trim();
  const devId = (ctx?.deviceId ?? ctx?.sourceDeviceId)?.trim() ?? '';
  if (devId && (!localDevId || devId !== localDevId)) return true;
  if (localPath && !isLocalPathCompatibleWithCurrentHost(localPath)) return true;
  if (!devId && (ctx?.attachId || ctx?.convId || ctx?.projId || ctx?.botId)) {
    const isMultiPrimary = clusterStore.status?.role === 'PRIMARY' && clusterStore.nodes.length > 1;
    if (isMultiPrimary || Boolean(ctx?.attachId) || classifyLocalFile(localPath) !== 'image') return true;
  }
  return false;
}

const sanitizeDownloadFileName = (raw: string): string =>
  basenameOfLocalPath(raw.trim()).replace(/[\\/:*?"<>|\x00-\x1f]/g, '_').trim() || 'download';

export function appendDownloadQuery(rawUrl: string, fileName: string): string {
  const trimmed = rawUrl.trim();
  if (!trimmed || DATA_OR_BLOB_URL_RE.test(trimmed)) return trimmed;
  const cleanName = sanitizeDownloadFileName(fileName);
  try {
    const parsed = new URL(trimmed, 'http://127.0.0.1');
    parsed.searchParams.delete('thumb');
    parsed.searchParams.delete('max');
    parsed.searchParams.set('download', '1');
    parsed.searchParams.set('filename', cleanName);
    return trimmed.startsWith('/') ? `${parsed.pathname}${parsed.search}${parsed.hash}` : parsed.toString();
  } catch {
    return `${trimmed}${trimmed.includes('?') ? '&' : '?'}download=1&filename=${encodeURIComponent(cleanName)}`;
  }
}

export async function savePreviewFileToHost(opts: SavePreviewFileOptions): Promise<SavePreviewFileResult> {
  const cleanName = sanitizeDownloadFileName(opts.fileName);
  if (!opts.supportsChunkedRangeSave && typeof opts.sizeBytes === 'number' && Number.isFinite(opts.sizeBytes) && opts.sizeBytes > HTTP_DIRECT_DOWNLOAD_MAX_BYTES) {
    return { ok: false, errorCode: 'DIRECT_DOWNLOAD_EXCEEDS_50MIB', error: DIRECT_DOWNLOAD_50MIB_ERROR };
  }
  let tokenUrl = opts.tokenUrl.trim() || (opts.reissueToken ? ((await opts.reissueToken())?.trim() ?? '') : '');
  if (!tokenUrl) return { ok: false, error: '无法获取文件下载地址' };
  tokenUrl = resolveCoreFileTokenUrl(tokenUrl);
  if (isTouchTabletHost() || isControlOnlyHost()) {
    if (typeof window !== 'undefined' && typeof window.bfHost?.downloadAndShareFile === 'function' && typeof hostBridge.downloadAndShareFile === 'function') {
      let effectiveUrl = tokenUrl;
      if (DATA_OR_BLOB_URL_RE.test(effectiveUrl) && opts.reissueToken) {
        const minted = (await opts.reissueToken())?.trim() ?? '';
        if (minted) effectiveUrl = resolveCoreFileTokenUrl(minted);
      }
      if (DATA_OR_BLOB_URL_RE.test(effectiveUrl)) return { ok: false, error: '图片尚未上传完成，暂无法保存原图' };
      const nativeRes = (await hostBridge.downloadAndShareFile({ url: appendDownloadQuery(effectiveUrl, cleanName), fileName: cleanName, ...(opts.mimeType ? { mimeType: opts.mimeType } : {}) })) as SavePreviewFileResult | undefined;
      return nativeRes?.ok === true ? { ok: true } : { ok: false, ...(nativeRes?.errorCode ? { errorCode: nativeRes.errorCode } : {}), error: nativeRes?.error || '原生保存失败，请稍后重试' };
    }
    if (isTouchTabletHost()) return { ok: false, error: '当前平板宿主不支持原生文件保存' };
  }
  try {
    let resp = await fetch(appendDownloadQuery(tokenUrl, cleanName), { method: 'GET', signal: opts.signal });
    if ((resp.status === 404 || resp.status === 410) && opts.reissueToken) {
      const nextTok = (await opts.reissueToken())?.trim() ?? '';
      if (nextTok) resp = await fetch(appendDownloadQuery(resolveCoreFileTokenUrl(nextTok), cleanName), { method: 'GET', signal: opts.signal });
    }
    if (resp.status === 413) return { ok: false, errorCode: 'DIRECT_DOWNLOAD_EXCEEDS_50MIB', error: DIRECT_DOWNLOAD_50MIB_ERROR };
    if (resp.status === 503) return { ok: false, errorCode: 'SERVER_BUSY', error: '服务繁忙，请稍后重试保存' };
    if (!resp.ok) return { ok: false, error: `HTTP ${resp.status}` };
    const len = Number(resp.headers?.get?.('content-length') ?? '');
    if (!opts.supportsChunkedRangeSave && Number.isFinite(len) && len > HTTP_DIRECT_DOWNLOAD_MAX_BYTES) return { ok: false, errorCode: 'DIRECT_DOWNLOAD_EXCEEDS_50MIB', error: DIRECT_DOWNLOAD_50MIB_ERROR };
    const blob = await resp.blob();
    if (!blob || blob.size === 0) return { ok: false, errorCode: 'EMPTY_DOWNLOAD_BODY', error: '下载内容为空，保存未完成' };
    if (typeof document === 'undefined' || typeof URL?.createObjectURL !== 'function') return { ok: false, error: '当前运行环境不支持浏览器下载' };
    const objUrl = URL.createObjectURL(blob);
    const anchor = Object.assign(document.createElement('a'), { href: objUrl, download: cleanName, rel: 'noopener noreferrer' });
    anchor.style.display = 'none';
    document.body.appendChild(anchor);
    try { anchor.click(); } finally {
      anchor.remove();
      setTimeout(() => { try { URL.revokeObjectURL(objUrl); } catch (err) { void err; } }, 1000);
    }
    return { ok: true };
  } catch (err) { return { ok: false, error: err instanceof Error ? err.message : '下载文件失败' }; }
}

export function buildMediaPreviewTarget(localPath: string, ctx?: MediaPreviewContext): MediaPreviewTarget {
  const cleanPath = normalizeLocalFileHref(localPath) ?? localPath;
  const kind = classifyLocalFile(cleanPath);
  const explicitDev = (ctx?.deviceId ?? ctx?.sourceDeviceId)?.trim() || undefined;
  const peer = resolveDeterministicPeerDeviceId({ localPath: cleanPath, explicitDeviceId: explicitDev, nodes: clusterStore.nodes, localDeviceId: clusterStore.status?.localDeviceId });
  const fallbackDev = isControlOnlyHost() ? (String(clusterStore.status?.primaryDeviceId ?? '').trim() || undefined) : undefined;
  const effectiveDeviceId = peer.status === 'matched' ? peer.deviceId : (explicitDev ?? fallbackDev);
  const crossOrigin = peer.status === 'unmatched_os' || isCrossDeviceOrAmbiguousOrigin(cleanPath, effectiveDeviceId ? { ...ctx, deviceId: effectiveDeviceId } : ctx);
  const mimeType = peer.status === 'unmatched_os' ? PEER_UNMATCHED_MIME : ctx?.mimeType;
  const authUrl = ctx?.previewUrl?.trim() ? resolveCoreFileTokenUrl(ctx.previewUrl.trim()) : '';
  return {
    path: cleanPath, name: basenameOfLocalPath(cleanPath), kind, url: authUrl || (crossOrigin ? '' : toLocalMediaPreviewUrl(cleanPath)),
    ...(ctx?.projId ? { projId: ctx.projId } : {}), ...(ctx?.convId ? { convId: ctx.convId } : {}),
    ...(ctx?.botId ? { botId: ctx.botId } : {}), ...(ctx?.attachId ? { attachId: ctx.attachId } : {}),
    ...(ctx?.sha256 ? { sha256: ctx.sha256 } : {}), ...(effectiveDeviceId ? { deviceId: effectiveDeviceId } : {}), ...(mimeType ? { mimeType } : {}),
  };
}

export async function openRemoteTargetPreview(
  targetUrl: string, ctx?: RemotePreviewMintContext, opts?: { title?: string; onOpenPreviewUrl?: (url: string, title?: string) => void },
): Promise<RemotePreviewMintResult | null> {
  const clean = targetUrl.trim();
  const isFile = /^file:\/\//i.test(clean);
  const minted = await mintRemoteTargetPreviewUrl(clean, ctx);
  const scoped = { ...(ctx?.projId ? { projId: ctx.projId } : {}), ...(ctx?.botId ? { botId: ctx.botId } : {}), ...(ctx?.convId ? { convId: ctx.convId } : {}) };
  if (!minted?.url) {
    if (isLoopbackHttpUrl(clean)) {
      mediaPreviewStore.openWorkbenchFile(buildLoopbackFailClosedTarget(clean, opts?.title));
      routerStore.openWorkbenchTab('preview');
    }
    return null;
  }
  if (minted.mode === 'loopback_proxy') {
    if (opts?.onOpenPreviewUrl) opts.onOpenPreviewUrl(minted.url, opts.title);
    else {
      mediaPreviewStore.openWorkbenchFile({ path: '', name: (opts?.title ?? '').trim() || clean, kind: 'html', url: minted.url, ...scoped });
      routerStore.openWorkbenchTab('preview');
    }
    return minted;
  }
  const cleanPath = isFile ? (normalizeLocalFileHref(clean) ?? clean) : clean;
  const kind = classifyLocalFile(cleanPath);
  const name = (opts?.title ?? '').trim() || basenameOfLocalPath(cleanPath);
  if (kind === 'image') mediaPreviewStore.openLightbox({ path: cleanPath, name, kind: 'image', url: minted.url, originalUrl: minted.url, preferOriginal: true, ...scoped });
  else if ((kind === 'html' || kind === 'pdf') && opts?.onOpenPreviewUrl) opts.onOpenPreviewUrl(minted.url, name);
  else {
    mediaPreviewStore.openWorkbenchFile({ path: cleanPath, name, kind, url: minted.url, ...scoped });
    routerStore.openWorkbenchTab('preview');
  }
  return minted;
}

export function routeLocalFileClick(rawPath: string, projectWorkdir?: string | null, ctx?: MediaPreviewContext): LocalFilePreviewKind | null {
  const normalized = normalizeLocalFileHref(rawPath) ?? resolveAttachmentLocalPath(rawPath, projectWorkdir);
  if (!normalized) return null;
  const target = buildMediaPreviewTarget(normalized, ctx);
  if (target.kind === 'image') return (mediaPreviewStore.openLightbox(target), 'image');
  if ((target.kind === 'video' || target.kind === 'external') && !isCrossDeviceOrAmbiguousOrigin(normalized, ctx)) {
    void hostBridge.openExternalPath(target.path);
    return target.kind;
  }
  mediaPreviewStore.openWorkbenchFile(target);
  routerStore.openWorkbenchTab('preview');
  return target.kind;
}

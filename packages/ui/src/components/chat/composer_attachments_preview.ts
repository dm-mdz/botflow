/** Preview-token & URL resolution helpers for ComposerAttachmentsBar (BF-ARCH-19). */
import { getHostApiBaseUrl, mintFilePreviewTokenRpc } from '../../bindings/actions/chat_rpc_actions';
import { mediaPreviewStore, type MediaPreviewTarget } from '../../bindings/media_preview.svelte';
import { isCrossDeviceOrAmbiguousOrigin, isPreviewableImagePath, resolveAttachmentLocalPath, toCoreImageOriginalUrl, toCoreImageThumbUrl, toSafeLocalMediaPreviewUrl, type MediaPreviewContext } from '../common';
import { resolvePreviewUrl } from '../workbench';
import { getAttachmentPreviewUrl, LARGE_FILE_PATH_REF_BYTES, type MsgAttachmentView } from './composer_attachments';
import { clampVideoAspectRatioCss, classifyVideoOrientation, formatVideoDuration, getCachedVideoPoster, type VideoOrientation, type VideoPosterMeta } from './video_poster_cache';

export interface AttachmentPreviewScope {
  effectiveProjId?: number; projId?: number; convId?: number; botId?: number;
  deviceId?: string; effectiveWorkdir: string | null;
}
export type ImageGridLayout = 'single' | 'grid-2' | 'grid-3';
export interface ImageLightboxItem {
  path?: string; src: string; fallbackSrc?: string; name: string; mediaKind?: 'image' | 'video';
  posterSrc?: string; durationSec?: number; width?: number; height?: number;
  mimeType?: string; sizeBytes?: number; needsFullResMint?: boolean;
  sha256?: string; attachId?: number; projId?: number; convId?: number; botId?: number; deviceId?: string;
  reissueToken?: () => Promise<string | null>;
}
export interface ImageLightboxRequest extends ImageLightboxItem {
  items?: readonly ImageLightboxItem[]; initialIndex?: number;
}
export interface VideoCardViewModel {
  posterSrc: string | null; orient: VideoOrientation; aspectCss: string; durText: string; isFallback: boolean;
}

const IMAGE_EXT_RE = /\.(?:jpg|jpeg|png|webp|gif|heic|heif|bmp|svg|avif|ico|tif|tiff)(?:[?#].*)?$/i;
const VIDEO_EXT_RE = /\.(?:mp4|mov|webm|m4v|mkv|avi|ogv|3gp)(?:[?#].*)?$/i;

export function partitionBubbleAttachments(items: readonly MsgAttachmentView[]) {
  const imageItems: MsgAttachmentView[] = [];
  const videoItems: MsgAttachmentView[] = [];
  const fileItems: MsgAttachmentView[] = [];
  for (const att of items) (isImageAttachmentView(att) ? imageItems : isVideoAttachmentView(att) ? videoItems : fileItems).push(att);
  const n = imageItems.length;
  return { imageItems, videoItems, fileItems, gridLayout: (n <= 1 ? 'single' : n === 2 || n === 4 ? 'grid-2' : 'grid-3') as ImageGridLayout };
}

export function hasMintableAttachmentSource(att: MsgAttachmentView, workdir: string | null): boolean {
  const n = Number(att.id);
  return Boolean((resolveAttachmentLocalPath(att.path, workdir) ?? (typeof att.path === 'string' ? att.path.trim() : '')) || (typeof att.sha256 === 'string' && att.sha256.trim()) || (Number.isSafeInteger(n) && n > 0));
}

export const coreAttachmentCacheKey = (att: MsgAttachmentView, absPath: string | null): string =>
  `${att.id}:${absPath ?? att.path ?? ''}:${att.sha256 ?? ''}`;

export function buildAttachmentMediaContext(att: MsgAttachmentView, scope: AttachmentPreviewScope & { projId?: number }): MediaPreviewContext {
  const n = Number((att as MsgAttachmentView & { attachId?: number }).attachId ?? att.id);
  const pid = scope.effectiveProjId || scope.projId || 0;
  return {
    ...(pid > 0 ? { projId: pid } : {}), ...(scope.convId && scope.convId > 0 ? { convId: scope.convId } : {}),
    ...(scope.botId && scope.botId > 0 ? { botId: scope.botId } : {}), ...(Number.isSafeInteger(n) && n > 0 ? { attachId: n } : {}),
    ...(att.sha256 ? { sha256: att.sha256 } : {}), ...(scope.deviceId ? { deviceId: scope.deviceId } : {}), ...(att.mime ? { mimeType: att.mime } : {}),
  };
}

export function isImageFileOrMime(opts: { name?: string; path?: string; mime?: string; kind?: string }): boolean {
  const mime = (opts.mime ?? '').trim().toLowerCase();
  if (opts.kind === 'video' || mime.startsWith('video/')) return false;
  if (opts.kind === 'image' || mime.startsWith('image/')) return true;
  return [opts.name, opts.path].some((c) => typeof c === 'string' && c.trim().length > 0 && (IMAGE_EXT_RE.test(c.trim()) || isPreviewableImagePath(c)));
}

export const isImageAttachmentView = (att: MsgAttachmentView): boolean =>
  isImageFileOrMime({ name: att.name, path: att.path, mime: att.mime, kind: att.kind });

export function resolveCoreAssetUrl(raw?: string): string | null {
  const s = (raw ?? '').trim();
  if (!s || /^(?:javascript|vbscript):/i.test(s) || /^data:(?!image\/)/i.test(s)) return null;
  if (/^(?:https?:\/\/|data:image\/|blob:)/i.test(s)) return s;
  return /^\/?file\//i.test(s) ? (resolvePreviewUrl(getHostApiBaseUrl(), s) || s) : s;
}

function directRenderableMediaUrl(raw?: string, allowDataImage = false): string | null {
  const s = (raw ?? '').trim();
  if (!s) return null;
  if (allowDataImage ? /^(?:https?:\/\/|data:image\/|blob:)/i.test(s) : /^(?:https?:\/\/|blob:)/i.test(s)) return s;
  return /^\/?file\//i.test(s) ? resolveCoreAssetUrl(s) : null;
}

export function isVideoAttachmentView(att: MsgAttachmentView): boolean {
  const mime = (att.mime ?? '').trim().toLowerCase();
  return att.kind === 'video' || mime.startsWith('video/') || [att.name, att.path].some((c) => typeof c === 'string' && VIDEO_EXT_RE.test(c.trim()));
}

export function videoPosterCacheKey(att: MsgAttachmentView, absPath: string | null): string {
  const sha = (att.sha256 ?? '').trim();
  if (sha) return `sha:${sha}`;
  const n = Number(att.id);
  if (Number.isSafeInteger(n) && n > 0) return `att:${n}`;
  const p = (absPath ?? att.path ?? '').trim();
  if (p) return `path:${p}`;
  const u = (att.previewUrl ?? getAttachmentPreviewUrl(att.id, att.sha256, att.path) ?? '').trim();
  return u ? `url:${u}` : `id:${att.id}`;
}

export const isPathRefAttachmentView = (att: MsgAttachmentView): boolean =>
  att.deliveryMode === 'path_ref' || att.size > LARGE_FILE_PATH_REF_BYTES;

export async function mintAttachmentPreviewUrlViaAction(
  att: MsgAttachmentView, scope: AttachmentPreviewScope, opts?: { forVideo?: boolean },
): Promise<{ cacheKey: string; url: string } | null> {
  const absPath = resolveAttachmentLocalPath(att.path, scope.effectiveWorkdir);
  const rawPath = absPath ?? (typeof att.path === 'string' ? att.path.trim() : '');
  const sha256 = typeof att.sha256 === 'string' ? att.sha256.trim() : '';
  const n = Number(att.id);
  const hasId = Number.isSafeInteger(n) && n > 0;
  if (!rawPath && !sha256 && !hasId) return null;
  const forVideo = opts?.forVideo ?? isVideoAttachmentView(att);
  const pid = scope.effectiveProjId ?? scope.projId ?? 0;
  const srcDev = ((att as MsgAttachmentView & { source_device_id?: string }).source_device_id ?? '').trim();
  const preferredDev = srcDev && srcDev !== 'local' ? srcDev : (scope.deviceId ?? '').trim();
  const baseParams: Record<string, unknown> = {
    ...(hasId ? { attach_id: n } : {}), ...(pid > 0 ? { proj_id: pid } : {}),
    ...(scope.convId && scope.convId > 0 ? { conv_id: scope.convId } : {}), ...(scope.botId && scope.botId > 0 ? { bot_id: scope.botId } : {}),
    ...(rawPath ? { file_path: rawPath } : {}), ...(sha256 ? { sha256 } : {}), ...(att.mime ? { mime_type: att.mime } : {}),
    ttl_ms: forVideo ? 600000 : 120000, max_uses: forVideo ? 32 : 6,
  };
  const extract = (res: { url?: string; token?: string } | null | undefined): string => {
    const raw = (typeof res?.url === 'string' && res.url.trim()) || (typeof res?.token === 'string' && res.token.trim() ? `/file/${res.token.trim()}` : '');
    return raw ? resolvePreviewUrl(getHostApiBaseUrl(), raw) : '';
  };
  let resolved = '';
  try { resolved = extract(await mintFilePreviewTokenRpc(preferredDev ? { ...baseParams, device_id: preferredDev } : baseParams)); }
  catch (err) {
    const msg = err instanceof Error ? err.message : String(err ?? '');
    if (!preferredDev || /BF_ERR_OFFLINE|OFFLINE|DISCONNECT|NETWORK/i.test(msg)) throw err;
  }
  if (!resolved && preferredDev) resolved = extract(await mintFilePreviewTokenRpc(baseParams));
  return resolved ? { cacheKey: coreAttachmentCacheKey(att, absPath), url: resolved } : null;
}

export function resolveAttachmentOriginalUrl(att: MsgAttachmentView, scope: AttachmentPreviewScope, coreResolvedUrls: ReadonlyMap<string, string>, opts?: { allowLocalFallback?: boolean }): string | null {
  if (!isImageAttachmentView(att)) return null;
  const absPath = resolveAttachmentLocalPath(att.path, scope.effectiveWorkdir);
  const coreUrl = coreResolvedUrls.get(coreAttachmentCacheKey(att, absPath));
  if (coreUrl) return toCoreImageOriginalUrl(resolveCoreAssetUrl(coreUrl) ?? '') || null;
  const thumbResolved = att.thumbUrl ? resolveCoreAssetUrl(att.thumbUrl) : '';
  for (const cand of [att.previewUrl, getAttachmentPreviewUrl(att.id, att.sha256, att.path)]) {
    if (!cand) continue;
    const orig = toCoreImageOriginalUrl(resolveCoreAssetUrl(cand) ?? '');
    if (orig && orig !== thumbResolved) return orig;
  }
  const directUrl = directRenderableMediaUrl(att.path, true);
  if (directUrl) return toCoreImageOriginalUrl(directUrl);
  return absPath && (opts?.allowLocalFallback || !isCrossDeviceOrAmbiguousOrigin(absPath, buildAttachmentMediaContext(att, scope)))
    ? (toSafeLocalMediaPreviewUrl(absPath) || null)
    : null;
}

export const isLocalPreviewUrl = (raw?: string | null): boolean => /^(?:data:image\/|blob:)/i.test((raw ?? '').trim());
export const resolveLocalPreviewFallbackUrl = (att: MsgAttachmentView): string | null =>
  [att.previewUrl, getAttachmentPreviewUrl(att.id, att.sha256, att.path), att.thumbUrl].find(isLocalPreviewUrl)?.trim() ?? null;
export const appendImageCacheBuster = (url: string, seq: number): string => {
  const clean = url.replace(/([?&])_r=\d+&?/g, '$1').replace(/[?&]$/, '');
  return `${clean}${clean.includes('?') ? '&' : '?'}_r=${seq}`;
};
export interface ResolveThumbOpts { preferOriginal?: boolean; allowLocalFallback?: boolean; skipStaticUrls?: boolean; }

export function resolveAttachmentThumbUrl(
  att: MsgAttachmentView, scope: AttachmentPreviewScope, coreResolvedUrls: ReadonlyMap<string, string>, opts?: ResolveThumbOpts,
): string | null {
  if (!isImageAttachmentView(att)) return null;
  const absPath = resolveAttachmentLocalPath(att.path, scope.effectiveWorkdir);
  const toImgUrl = (raw: string): string | null =>
    (opts?.preferOriginal ? toCoreImageOriginalUrl(raw) : toCoreImageThumbUrl(raw, 640)) || null;
  const coreUrl = coreResolvedUrls.get(coreAttachmentCacheKey(att, absPath));
  if (coreUrl) return toImgUrl(resolveCoreAssetUrl(coreUrl) ?? '');
  if (!opts?.skipStaticUrls) {
    const tUrl = att.thumbUrl ? resolveCoreAssetUrl(att.thumbUrl) : null;
    if (tUrl) return opts?.preferOriginal && !/^data:/i.test(tUrl) ? toCoreImageOriginalUrl(tUrl) : tUrl;
    const pUrl = att.previewUrl ?? getAttachmentPreviewUrl(att.id, att.sha256, att.path);
    if (pUrl) return toImgUrl(resolveCoreAssetUrl(pUrl) ?? '');
  } else {
    const localFb = resolveLocalPreviewFallbackUrl(att);
    if (localFb) return localFb;
  }
  const directUrl = directRenderableMediaUrl(att.path, true);
  if (directUrl) return toImgUrl(directUrl);
  if (att.size > LARGE_FILE_PATH_REF_BYTES) return null;
  return absPath && (opts?.allowLocalFallback || !isCrossDeviceOrAmbiguousOrigin(absPath, buildAttachmentMediaContext(att, scope)))
    ? (toSafeLocalMediaPreviewUrl(absPath) || null)
    : null;
}

export function buildBubbleImageLightboxItem(att: MsgAttachmentView, scope: AttachmentPreviewScope, coreResolvedUrls: ReadonlyMap<string, string>, mintOriginal: (target: MsgAttachmentView) => Promise<string | null>, opts?: { allowLocalFallback?: boolean }): ImageLightboxItem {
  const absPath = resolveAttachmentLocalPath(att.path, scope.effectiveWorkdir);
  const thumbUrl = resolveAttachmentThumbUrl(att, scope, coreResolvedUrls, opts);
  const origUrl = resolveAttachmentOriginalUrl(att, scope, coreResolvedUrls, opts);
  const canMint = hasMintableAttachmentSource(att, scope.effectiveWorkdir);
  return {
    path: absPath ?? att.path ?? att.name, ...buildAttachmentMediaContext(att, scope),
    src: origUrl ?? thumbUrl ?? '', ...(thumbUrl && thumbUrl !== origUrl ? { fallbackSrc: thumbUrl } : {}),
    name: att.name, ...(att.mime ? { mimeType: att.mime } : {}), ...(att.size > 0 ? { sizeBytes: att.size } : {}),
    needsFullResMint: !origUrl && canMint, ...(canMint ? { reissueToken: () => mintOriginal(att) } : {}),
  };
}

export function toImageLightboxMediaTarget(it: ImageLightboxItem): MediaPreviewTarget {
  const isVid = it.mediaKind === 'video';
  const rawSrc = resolveCoreAssetUrl(it.src) ?? '';
  const rawFb = resolveCoreAssetUrl(it.fallbackSrc) ?? '';
  const orig = rawSrc ? (isVid ? rawSrc : toCoreImageOriginalUrl(rawSrc)) : '';
  const preferOrig = isVid ? true : !it.needsFullResMint;
  return {
    path: it.path || it.name || rawSrc || rawFb || '', name: it.name, kind: isVid ? 'video' : 'image',
    url: rawFb || (preferOrig && orig ? orig : rawSrc) || '', ...(orig ? { originalUrl: orig } : {}),
    ...(it.posterSrc ? { posterUrl: resolveCoreAssetUrl(it.posterSrc) ?? it.posterSrc } : {}),
    ...(it.mimeType ? { mimeType: it.mimeType } : {}), ...(it.sizeBytes ? { sizeBytes: it.sizeBytes } : {}),
    preferOriginal: preferOrig,
    ...(it.sha256 ? { sha256: it.sha256 } : {}), ...(it.attachId ? { attachId: it.attachId } : {}),
    ...(it.projId ? { projId: it.projId } : {}), ...(it.convId ? { convId: it.convId } : {}),
    ...(it.botId ? { botId: it.botId } : {}), ...(it.deviceId ? { deviceId: it.deviceId } : {}),
  };
}

export function openUnifiedMediaLightbox(req: ImageLightboxRequest, customHandler?: (img: ImageLightboxRequest) => void): void {
  if (customHandler) return void customHandler(req);
  const list = req.items && req.items.length > 0 ? req.items : [req];
  const idx = Math.max(0, Math.min(list.length - 1, req.initialIndex ?? Math.max(0, list.findIndex((it) => it === req || (Boolean(req.src) && it.src === req.src)))));
  const gallery = list.map(toImageLightboxMediaTarget);
  const primary = gallery[idx] ?? gallery[0];
  if (primary) mediaPreviewStore.openLightbox({ ...primary, ...(gallery.length > 1 ? { gallery, galleryIndex: idx } : {}) });
}

export const buildBubbleDesktopImageTarget = (att: MsgAttachmentView, scope: AttachmentPreviewScope, coreResolvedUrls: ReadonlyMap<string, string>): MediaPreviewTarget =>
  ({ ...toImageLightboxMediaTarget(buildBubbleImageLightboxItem(att, scope, coreResolvedUrls, async () => null)), preferOriginal: true });

export function resolveVideoStreamUrl(att: MsgAttachmentView, scope: AttachmentPreviewScope, coreResolvedUrls: ReadonlyMap<string, string>): string | null {
  if (!isVideoAttachmentView(att)) return null;
  const cached = att.previewUrl ?? getAttachmentPreviewUrl(att.id, att.sha256, att.path);
  if (cached) return directRenderableMediaUrl(cached) ?? resolveCoreAssetUrl(cached);
  const absPath = resolveAttachmentLocalPath(att.path, scope.effectiveWorkdir);
  const coreUrl = coreResolvedUrls.get(coreAttachmentCacheKey(att, absPath));
  if (coreUrl) return resolveCoreAssetUrl(coreUrl);
  const directUrl = directRenderableMediaUrl(att.path);
  if (directUrl) return directUrl;
  return absPath && !isCrossDeviceOrAmbiguousOrigin(absPath, buildAttachmentMediaContext(att, scope)) ? (toSafeLocalMediaPreviewUrl(absPath) || null) : null;
}

export function buildBubbleVideoLightboxItem(att: MsgAttachmentView, scope: AttachmentPreviewScope, coreResolvedUrls: ReadonlyMap<string, string>, posterMeta: VideoPosterMeta | undefined, mintVideoUrl: (target: MsgAttachmentView) => Promise<string | null>): ImageLightboxItem {
  const absPath = resolveAttachmentLocalPath(att.path, scope.effectiveWorkdir);
  const streamUrl = resolveVideoStreamUrl(att, scope, coreResolvedUrls);
  const posterSrc = resolveCoreAssetUrl(posterMeta?.posterUrl || att.thumbUrl) || undefined;
  const canMint = hasMintableAttachmentSource(att, scope.effectiveWorkdir);
  return {
    path: absPath ?? att.path ?? att.name, ...buildAttachmentMediaContext(att, scope), src: streamUrl ?? '', name: att.name, mediaKind: 'video',
    ...(posterSrc ? { posterSrc } : {}), ...(posterMeta?.durationSec !== undefined ? { durationSec: posterMeta.durationSec } : {}),
    ...(posterMeta?.width ? { width: posterMeta.width } : {}), ...(posterMeta?.height ? { height: posterMeta.height } : {}),
    ...(att.mime ? { mimeType: att.mime } : {}), ...(att.size > 0 ? { sizeBytes: att.size } : {}),
    needsFullResMint: !streamUrl && canMint, ...(canMint ? { reissueToken: () => mintVideoUrl(att) } : {}),
  };
}

export function resolveVideoCardViewModel(att: MsgAttachmentView, effectiveWorkdir: string | null, videoPosterByKey: ReadonlyMap<string, VideoPosterMeta>): VideoCardViewModel {
  const pKey = videoPosterCacheKey(att, resolveAttachmentLocalPath(att.path, effectiveWorkdir));
  const pMeta = videoPosterByKey.get(pKey) ?? getCachedVideoPoster(pKey);
  const posterSrc = resolveCoreAssetUrl(pMeta?.posterUrl || att.thumbUrl) || null;
  return {
    posterSrc, orient: pMeta?.orientation ?? classifyVideoOrientation(pMeta?.width, pMeta?.height),
    aspectCss: clampVideoAspectRatioCss(pMeta?.width, pMeta?.height), durText: formatVideoDuration(pMeta?.durationSec),
    isFallback: !posterSrc && (!pMeta?.width || !pMeta?.height),
  };
}

export function shouldAutoMintImageThumb(att: MsgAttachmentView, scope: AttachmentPreviewScope): string | null {
  if (!isImageAttachmentView(att) || att.thumbUrl || att.previewUrl || getAttachmentPreviewUrl(att.id, att.sha256, att.path)) return null;
  const absPath = resolveAttachmentLocalPath(att.path, scope.effectiveWorkdir);
  const rawPath = absPath ?? (typeof att.path === 'string' ? att.path.trim() : '');
  const crossOrigin = isCrossDeviceOrAmbiguousOrigin(rawPath, buildAttachmentMediaContext(att, scope));
  if (!crossOrigin && absPath && att.size <= LARGE_FILE_PATH_REF_BYTES && toSafeLocalMediaPreviewUrl(absPath)) return null;
  return hasMintableAttachmentSource(att, scope.effectiveWorkdir) ? coreAttachmentCacheKey(att, absPath) : null;
}

export function resolveExistingDownloadTokenUrl(att: MsgAttachmentView, effectiveWorkdir: string | null, coreResolvedUrls: ReadonlyMap<string, string>): string {
  const absPath = resolveAttachmentLocalPath(att.path, effectiveWorkdir);
  const existingUrl = (att.previewUrl ? toCoreImageOriginalUrl(resolveCoreAssetUrl(att.previewUrl) ?? '') : '')
    || resolveCoreAssetUrl(coreResolvedUrls.get(coreAttachmentCacheKey(att, absPath))) || '';
  return existingUrl.includes('/file/') ? existingUrl : '';
}

export const buildBubbleDesktopVideoTarget = (att: MsgAttachmentView, scope: AttachmentPreviewScope, coreResolvedUrls: ReadonlyMap<string, string>, posterMeta: VideoPosterMeta | undefined): MediaPreviewTarget =>
  toImageLightboxMediaTarget(buildBubbleVideoLightboxItem(att, scope, coreResolvedUrls, posterMeta, async () => null));

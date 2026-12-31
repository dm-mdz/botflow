/** Unified compact lightbox opener & native media pick helper (T4-ISS-04 / BF-1051). */
import { hostBridge } from '../../app/host_platform_adapter';
import { getHostApiBaseUrl } from '../../bindings/actions/chat_rpc_actions';
import { buildNativeMediaDraftAttachment, pickAndUploadNativeMedia, type MediaPickUploadReceipt, type MobileBridgeResult } from '../../bindings/actions/mobile_bridge_actions';
import { draftsStore } from '../../bindings/drafts.svelte';
import { mediaPreviewStore, type MediaPreviewTarget } from '../../bindings/media_preview.svelte';
import type { BotItem } from '../../bindings/workspace.svelte';
import { inferAttachmentMime, type ImageLightboxItem, type ImageLightboxRequest } from '../../components/chat';
import { toCoreImageOriginalUrl } from '../../components/common';
import { resolvePreviewUrl } from '../../components/workbench';
import { MAX_MOBILE_INLINE_UPLOAD_BYTES, resolveConfirmedExecutorDeviceId, resolveMobilePickDeliveryTarget } from './compact_chat_perspective';
const qualifyAsset = (raw?: string): string => {
  const s = (raw ?? '').trim();
  return !s || /^(?:javascript|vbscript):/i.test(s) || /^data:(?!image\/)/i.test(s) ? '' : (/^\/?file\//i.test(s) ? (resolvePreviewUrl(getHostApiBaseUrl(), s) || s) : s);
};
const mapSlide = (it: ImageLightboxItem): MediaPreviewTarget => {
  const isVid = it.mediaKind === 'video', src = qualifyAsset(it.src), fb = qualifyAsset(it.fallbackSrc), thumbUrl = fb || src || '';
  const orig = src ? (isVid ? src : toCoreImageOriginalUrl(src)) : '', canMintFull = Boolean(it.sha256 || it.attachId || it.path);
  return {
    path: it.path || it.name || src || fb || '', name: it.name, kind: isVid ? 'video' : 'image', url: thumbUrl, ...(orig ? { originalUrl: orig } : {}), ...(it.posterSrc ? { posterUrl: qualifyAsset(it.posterSrc) || it.posterSrc } : {}),
    ...(it.mimeType ? { mimeType: it.mimeType } : {}), ...(it.sizeBytes ? { sizeBytes: it.sizeBytes } : {}), preferOriginal: isVid ? true : (!it.needsFullResMint && Boolean(orig && (!canMintFull || orig === thumbUrl))),
    ...(it.sha256 ? { sha256: it.sha256 } : {}), ...(it.attachId ? { attachId: it.attachId } : {}), ...(it.projId ? { projId: it.projId } : {}), ...(it.convId ? { convId: it.convId } : {}), ...(it.botId ? { botId: it.botId } : {}), ...(it.deviceId ? { deviceId: it.deviceId } : {}),
  };
};
export function openCompactMediaLightbox(req: ImageLightboxRequest): void {
  const list = req.items && req.items.length > 0 ? req.items : [req];
  const idx = Math.max(0, Math.min(list.length - 1, req.initialIndex ?? Math.max(0, list.findIndex((it) => it === req || (Boolean(req.src) && it.src === req.src)))));
  const gallery = list.map(mapSlide);
  const primary = gallery[idx] ?? gallery[0];
  if (primary) mediaPreviewStore.openLightbox({ ...primary, ...(gallery.length > 1 ? { gallery, galleryIndex: idx } : {}) });
}
export async function runCompactNativeMediaPick(opts: { kind: 'image' | 'file' | 'audio'; projId: number; convId: number; bot?: BotItem; primaryDeviceId: string }): Promise<MobileBridgeResult<MediaPickUploadReceipt>> {
  const pickPrimary = opts.primaryDeviceId.trim();
  const deliveryTarget = resolveMobilePickDeliveryTarget(resolveConfirmedExecutorDeviceId(opts.bot), pickPrimary);
  const req = { projId: opts.projId, accept: opts.kind === 'image' ? 'image' : 'file', deliveryTarget, ...(deliveryTarget === 'inline_base64' ? { maxInlineBytes: MAX_MOBILE_INLINE_UPLOAD_BYTES } : {}) } as Parameters<typeof pickAndUploadNativeMedia>[0];
  const res = await pickAndUploadNativeMedia(req);
  if (res.ok && opts.convId > 0) {
    const built = buildNativeMediaDraftAttachment(res.data, deliveryTarget === 'primary_http' ? pickPrimary : undefined);
    const normMime = inferAttachmentMime(res.data.name || res.data.path, res.data.mimeType);
    const rawData = res.data as MediaPickUploadReceipt & { dataBase64?: string };
    const inlineB64 = typeof rawData.dataBase64 === 'string' && rawData.dataBase64.trim() ? rawData.dataBase64 : undefined;
    draftsStore.addAttachment(opts.convId, inlineB64 ? { ...built, mime: normMime, origin: 'inline_memory', localPath: undefined, uploadedHostDeviceId: undefined, deliveryMode: 'inline', dataBase64: built.dataBase64 || inlineB64 } : { ...built, mime: normMime });
    void hostBridge.triggerHaptic?.('light')?.catch(() => undefined);
  }
  return res;
}

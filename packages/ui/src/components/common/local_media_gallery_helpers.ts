/** Token-minting, full-res URL, gallery nav, phone-back, gestures, M4 save-error & zoom/share helpers for LocalMediaGallery. */
import { getCoreEndpoints, hostBridge, isControlOnlyHost } from '../../app/host_platform_adapter';
import { callFilesRpc } from '../../bindings/actions/files_rpc_actions';
import { shareNativeSystem } from '../../bindings/actions/mobile_bridge_actions';
import { isRpcError } from '../../bindings/actions/rpc_error_helper';
import type { FileAttachmentItem } from '../../bindings/files.svelte';
import type { MediaPreviewTarget } from '../../bindings/media_preview.svelte';
import { resolvePreviewUrl } from '../workbench';
import { classifyLocalFile, isCoreFilePreviewUrl, normalizeDisplayMediaUrl, toCoreImageOriginalUrl, toCoreImageThumbUrl } from './local_media';

export type ZoomLevel = 0.5 | 0.75 | 1 | 1.25 | 1.5 | 2 | 2.5 | 3;
export const GALLERY_ZOOM_STEPS: readonly ZoomLevel[] = [0.5, 0.75, 1, 1.25, 1.5, 2, 2.5, 3] as const;
export interface LightboxSaveErrorBanner { readonly message: string; readonly showLocalOpenAction: boolean; }
export interface LightboxGestureHooks {
  isDisabled: () => boolean;
  getState: () => { zoom: number; panX: number; panY: number; dragX: number; dragY: number; dragging: boolean; index: number; count: number };
  getBounds: (zoom: number) => { maxX: number; maxY: number };
  patch: (next: Partial<{ zoom: number; panX: number; panY: number; dragX: number; dragY: number; dragging: boolean }>) => void;
  onStepSlide: (delta: -1 | 1) => void;
  onDismiss: () => void;
}

const RAW_CODE_RE = /\b(?:DM|BF)_[A-Z0-9_]+\b/g;
const LIGHTBOX_BACK_KEY = Symbol.for('bf.lightbox.phoneBack');
const MOBILE_LIGHTBOX_HOSTS = new Set(['android', 'android_tablet', 'ios', 'ipad', 'harmonyos']);
export function isMobileTouchLightboxHost(): boolean {
  const domPlat = typeof document !== 'undefined' ? (document.documentElement?.dataset?.hostPlatform ?? '').toLowerCase() : '';
  const bridgePlat = String(hostBridge.hostPlatform ?? '').toLowerCase();
  return MOBILE_LIGHTBOX_HOSTS.has(domPlat) || MOBILE_LIGHTBOX_HOSTS.has(bridgePlat) || hostBridge.formFactor === 'phone' || hostBridge.formFactor === 'tablet' || isControlOnlyHost();
}
type LightboxBackFn = (ev: Event) => boolean;
const clampNum = (v: number, lo: number, hi: number): number => Math.max(lo, Math.min(hi, v));
const twoTouchDist = (a: Touch, b: Touch): number => Math.hypot(b.clientX - a.clientX, b.clientY - a.clientY);

export const isInlineReadyMediaUrl = (raw?: string): boolean => {
  const s = (raw ?? '').trim().toLowerCase();
  return s.startsWith('data:') || s.startsWith('blob:') || isCoreFilePreviewUrl(s);
};
export const isCompressedThumbDataUrl = (raw?: string): boolean => (raw ?? '').trim().toLowerCase().startsWith('data:image/');
export const hasMintableRemoteIdentifier = (target: MediaPreviewTarget): boolean =>
  Boolean(target.path?.trim() || target.sha256?.trim() || (target.attachId && target.attachId > 0));

export function buildFileItemPreviewTarget(item: FileAttachmentItem, origUrl: string): MediaPreviewTarget {
  const isImg = item.category === 'image';
  const isVid = !isImg && classifyLocalFile(item.filePath || item.name) === 'video';
  return {
    path: item.filePath || item.name, name: item.name, kind: isImg ? 'image' : isVid ? 'video' : 'external',
    url: isImg && origUrl ? toCoreImageThumbUrl(origUrl, 640) : origUrl,
    ...(isImg && origUrl ? { originalUrl: origUrl } : {}), sizeBytes: item.sizeBytes, attachId: item.id, projId: item.projId,
  };
}

export function shouldAutoMintFullResToken(target: MediaPreviewTarget, isCrossOrigin: boolean): boolean {
  if (!hasMintableRemoteIdentifier(target)) return false;
  if (!(isInlineReadyMediaUrl(target.url) || isInlineReadyMediaUrl(target.originalUrl))) return isCrossOrigin || !target.url;
  const onlyThumb = target.kind === 'image' && isCompressedThumbDataUrl(target.url) && (!target.originalUrl || target.originalUrl === target.url);
  return onlyThumb && Boolean(target.sha256?.trim() || (target.attachId && target.attachId > 0) || target.preferOriginal === true || (isCrossOrigin && target.path?.trim()));
}

export function resolveLightboxUrls(target: MediaPreviewTarget | null, mintedTokenUrl: string, isCrossOrigin: boolean): { thumbUrl: string; originalUrl: string } {
  if (!target) return { thumbUrl: '', originalUrl: '' };
  let thumbUrl = '';
  if (isCompressedThumbDataUrl(target.url)) thumbUrl = normalizeDisplayMediaUrl(target.url);
  else if (mintedTokenUrl) thumbUrl = target.kind === 'image' ? toCoreImageThumbUrl(mintedTokenUrl, 640) : mintedTokenUrl;
  else if (!isCrossOrigin || isInlineReadyMediaUrl(target.url)) {
    const d = normalizeDisplayMediaUrl(target.url);
    thumbUrl = target.kind === 'image' ? toCoreImageThumbUrl(d, 640) : d;
  }
  const rawOrig = mintedTokenUrl ? toCoreImageOriginalUrl(mintedTokenUrl) : (target.originalUrl || toCoreImageOriginalUrl(target.url));
  const originalUrl = mintedTokenUrl ? rawOrig : (!isCrossOrigin || isInlineReadyMediaUrl(rawOrig) ? normalizeDisplayMediaUrl(rawOrig) : '');
  return { thumbUrl, originalUrl };
}

export async function requestLightboxTokenUrl(target: MediaPreviewTarget, signal?: AbortSignal): Promise<string | null> {
  if (!hasMintableRemoteIdentifier(target)) return null;
  const isVideo = target.kind === 'video';
  const res = await callFilesRpc<{ token?: string; url?: string }>('tool.file.preview_token', {
    ...(target.projId && target.projId > 0 ? { proj_id: target.projId } : {}),
    ...(target.convId && target.convId > 0 ? { conv_id: target.convId } : {}),
    ...(target.botId && target.botId > 0 ? { bot_id: target.botId } : {}),
    ...(target.attachId && target.attachId > 0 ? { attach_id: target.attachId } : {}),
    ...(target.sha256 ? { sha256: target.sha256 } : {}),
    ...(target.deviceId ? { device_id: target.deviceId } : {}),
    ...(target.path ? { file_path: target.path } : {}),
    ...(target.mimeType ? { mime_type: target.mimeType } : {}),
    ttl_ms: isVideo ? 600000 : 120000, max_uses: isVideo ? 32 : 6,
  }, signal ? { signal } : undefined);
  const rel = res?.url || (res?.token ? `/file/${encodeURIComponent(res.token)}` : '');
  return rel ? resolvePreviewUrl(getCoreEndpoints().apiBaseUrl, rel) : null;
}

export function formatLightboxTokenError(err: unknown, isVideo = false): string {
  const isTimeout = (isRpcError(err) && (err.code === -1001 || err.errorName === 'RPC_TIMEOUT')) || (err instanceof Error && /timeout|超时/i.test(err.message));
  if (isVideo) return isTimeout ? '视频准备超时，请重试' : '视频预览加载失败，请重试';
  return isTimeout ? '预览准备超时，请重试' : '图片预览加载失败，请重试';
}

export const formatVideoPlaybackError = (isCrossOrigin = false): string =>
  isCrossOrigin ? '视频暂无法在当前播放器中播放，可点击下载查看原文件' : '视频暂无法在当前播放器中播放，可点击下载或用系统程序打开查看原文件';

export function formatLightboxSaveError(res: { readonly errorCode?: string; readonly error?: string }, canOpenLocalExternal: boolean): LightboxSaveErrorBanner {
  const rawErr = (res.error ?? '').trim();
  if (res.errorCode === 'DIRECT_DOWNLOAD_EXCEEDS_50MIB' || /\b413\b|50\s*MiB/i.test(rawErr)) {
    return { message: '该文件超过 50 MiB，当前版本暂不支持远程直下保存；请在本机打开原文件或稍后重试', showLocalOpenAction: canOpenLocalExternal };
  }
  if (res.errorCode === 'SERVER_BUSY' || /\b503\b/.test(rawErr)) return { message: '服务繁忙，请稍后重试保存', showLocalOpenAction: false };
  if (res.errorCode === 'EMPTY_DOWNLOAD_BODY') return { message: '下载内容为空，保存未完成', showLocalOpenAction: canOpenLocalExternal };
  return { message: rawErr.replace(RAW_CODE_RE, '').replace(/\s+/g, ' ').trim() || '保存图片失败，请稍后重试', showLocalOpenAction: canOpenLocalExternal };
}

export const clampGalleryIndex = (index: number, length: number): number =>
  length <= 0 || !Number.isFinite(index) ? 0 : Math.max(0, Math.min(Math.trunc(index), length - 1));

export function registerLightboxPhoneBack(isActive: () => boolean, onDismiss: () => void): () => void {
  if (typeof window === 'undefined') return () => undefined;
  const handle: LightboxBackFn = (ev) => {
    if (ev.defaultPrevented || !isActive()) return false;
    ev.preventDefault();
    ev.stopImmediatePropagation?.();
    const detail = (ev as CustomEvent<{ handled?: boolean; layer?: string }>).detail;
    if (detail && typeof detail === 'object') Object.assign(detail, { handled: true, layer: 'image_lightbox' });
    onDismiss();
    return true;
  };
  const win = window as unknown as Record<symbol, Set<LightboxBackFn> | undefined>;
  const set = (win[LIGHTBOX_BACK_KEY] ??= new Set());
  set.add(handle);
  const onBack = (ev: Event): void => { handle(ev); };
  window.addEventListener('bf:phone-back', onBack, true);
  return () => {
    set.delete(handle);
    window.removeEventListener('bf:phone-back', onBack, true);
  };
}

export function releaseVideoElement(el: HTMLVideoElement | null | undefined): void {
  if (!el) return;
  try {
    el.pause();
    el.removeAttribute('src');
    el.load();
  } catch (err) { void err; }
}

export function stepGalleryZoom(current: number, dir: -1 | 1): ZoomLevel {
  const idx = GALLERY_ZOOM_STEPS.findIndex((z) => Math.abs(z - current) < 0.01);
  return GALLERY_ZOOM_STEPS[clampNum((idx >= 0 ? idx : GALLERY_ZOOM_STEPS.indexOf(1)) + dir, 0, GALLERY_ZOOM_STEPS.length - 1)] ?? 1;
}

export const formatOriginalSizeLabel = (bytes?: number): string =>
  !bytes || !Number.isFinite(bytes) || bytes <= 0 ? '' : bytes >= 1048576 ? `${(bytes / 1048576).toFixed(1)} MB` : bytes >= 1024 ? `${Math.max(1, Math.round(bytes / 1024))} KB` : `${Math.round(bytes)} B`;

export const readLightboxCompactViewport = (formFactor: string | undefined): boolean =>
  typeof window !== 'undefined' && ((typeof window.matchMedia === 'function' && window.matchMedia('(max-width: 640px)').matches) || Boolean(typeof document !== 'undefined' && document.querySelector('[data-shell-mode="phone_portrait"]')) || (formFactor === 'tablet' && window.innerHeight > window.innerWidth));
export function formatLightboxTransform(ui: { zoom: number; panX: number; panY: number; dragX: number; dragY: number; rotation: number }): string | undefined {
  const tx = ui.zoom > 1 ? ui.panX : ui.dragX, ty = ui.zoom > 1 ? ui.panY : ui.dragY;
  const sc = ui.dragY > 0 && ui.zoom <= 1 ? Math.max(0.86, +(1 - ui.dragY / 900).toFixed(3)) : ui.zoom;
  return tx === 0 && ty === 0 && sc === 1 && ui.rotation === 0 ? undefined : `transform: translate3d(${tx}px, ${ty}px, 0) scale(${sc}) rotate(${ui.rotation}deg);`;
}
export const formatLightboxDismissStyle = (dragY: number): string | undefined =>
  dragY > 0 ? `--lm-dismiss-alpha: ${Math.max(0.25, +(1 - dragY / 360).toFixed(3))};` : undefined;

export const resolveLightboxDownloadBaseUrl = (originalUrl: string, mintedTokenUrl: string): string =>
  isCoreFilePreviewUrl(originalUrl) ? originalUrl : isCoreFilePreviewUrl(mintedTokenUrl) ? toCoreImageOriginalUrl(mintedTokenUrl) : '';

export async function shareLightboxTarget(target: MediaPreviewTarget, url: string, isCrossOrigin: boolean): Promise<{ ok: boolean; error?: string }> {
  if (!url) return { ok: false, error: '暂无可分享的媒体链接' };
  try {
    const res = await shareNativeSystem({ kind: 'file', title: target.name, url, ...(isCrossOrigin ? {} : { filePath: target.path }) });
    if (res && typeof res === 'object' && 'ok' in res && !res.ok) {
      const msg = ('message' in res && typeof res.message === 'string' && res.message)
        || ('error' in res && typeof res.error === 'string' && res.error)
        || undefined;
      return { ok: false, error: msg };
    }
    return { ok: true };
  } catch (err) {
    return { ok: false, error: err instanceof Error ? err.message : undefined };
  }
}

export function createLightboxGestureController(h: LightboxGestureHooks) {
  let mode: 'idle' | 'pending' | 'swipe' | 'dismiss' | 'pan' | 'pinch' = 'idle';
  const g = { sx: 0, sy: 0, st: 0, spX: 0, spY: 0, pDist: 0, pZoom: 1, suppressUntil: 0 };
  const reset = (): void => { mode = 'idle'; };
  const shouldSuppressClick = (): boolean => Date.now() < g.suppressUntil;
  const onTouchStart = (ev: TouchEvent): void => {
    if (h.isDisabled() || (ev.target as HTMLElement | null)?.closest('button')) return;
    const s = h.getState();
    if (ev.touches.length === 2) {
      Object.assign(g, { pDist: twoTouchDist(ev.touches[0]!, ev.touches[1]!), pZoom: s.zoom });
      mode = 'pinch';
      h.patch({ dragging: true, dragX: 0, dragY: 0 });
    } else if (ev.touches.length === 1) {
      Object.assign(g, { sx: ev.touches[0]!.clientX, sy: ev.touches[0]!.clientY, st: Date.now(), spX: s.panX, spY: s.panY });
      mode = s.zoom > 1 ? 'pan' : 'pending';
    }
  };
  const onTouchMove = (ev: TouchEvent): void => {
    if (h.isDisabled() || mode === 'idle') return;
    const s = h.getState();
    if (ev.touches.length === 2) {
      const d = twoTouchDist(ev.touches[0]!, ev.touches[1]!);
      if (mode !== 'pinch') {
        Object.assign(g, { pDist: d, pZoom: s.zoom });
        mode = 'pinch';
      }
      const nextZoom = clampNum(Math.round((g.pZoom * (d / Math.max(10, g.pDist))) * 100) / 100, 1, 4);
      const b = h.getBounds(nextZoom);
      h.patch({ dragging: true, dragX: 0, dragY: 0, zoom: nextZoom, panX: nextZoom <= 1.01 ? 0 : clampNum(s.panX, -b.maxX, b.maxX), panY: nextZoom <= 1.01 ? 0 : clampNum(s.panY, -b.maxY, b.maxY) });
      ev.preventDefault();
      return;
    }
    if (ev.touches.length !== 1 || mode === 'pinch') return;
    const dx = ev.touches[0]!.clientX - g.sx;
    const dy = ev.touches[0]!.clientY - g.sy;
    if (mode === 'pending' && Math.hypot(dx, dy) > 8) {
      mode = Math.abs(dx) >= Math.abs(dy) ? 'swipe' : (dy > 0 ? 'dismiss' : 'idle');
      if (mode !== 'idle') h.patch({ dragging: true });
    }
    if (mode === 'pan') {
      const b = h.getBounds(s.zoom);
      h.patch({ dragging: true, panX: clampNum(Math.round(g.spX + dx), -b.maxX, b.maxX), panY: clampNum(Math.round(g.spY + dy), -b.maxY, b.maxY) });
      ev.preventDefault();
    } else if (mode === 'swipe') {
      const atEdge = s.count <= 1 || (dx > 0 && s.index <= 0) || (dx < 0 && s.index >= s.count - 1);
      h.patch({ dragX: Math.round(atEdge ? dx * 0.32 : dx) });
      ev.preventDefault();
    } else if (mode === 'dismiss') {
      h.patch({ dragY: Math.max(0, Math.round(dy)) });
      ev.preventDefault();
    }
  };
  const onTouchEnd = (ev: TouchEvent): void => {
    const cur = mode;
    if (cur === 'idle') return;
    const s = h.getState();
    if (cur === 'pinch') {
      if (ev.touches.length === 1 && s.zoom > 1) {
        Object.assign(g, { sx: ev.touches[0]!.clientX, sy: ev.touches[0]!.clientY, spX: s.panX, spY: s.panY });
        mode = 'pan';
        return;
      }
      if (s.zoom < 1.05) h.patch({ zoom: 1, panX: 0, panY: 0 });
      g.suppressUntil = Date.now() + 350;
    } else if (cur === 'swipe') {
      const endX = ev.changedTouches?.[0]?.clientX;
      const dx = endX !== undefined ? endX - g.sx : s.dragX;
      const vx = Math.abs(dx) / Math.max(1, Date.now() - g.st);
      if (s.count > 1 && (Math.abs(dx) > 56 || (Math.abs(dx) > 24 && vx > 0.45))) {
        if (dx < 0 && s.index < s.count - 1) h.onStepSlide(1);
        else if (dx > 0 && s.index > 0) h.onStepSlide(-1);
      }
      g.suppressUntil = Date.now() + 350;
    } else if (cur === 'dismiss') {
      const endY = ev.changedTouches?.[0]?.clientY;
      const dy = Math.max(s.dragY, endY !== undefined ? endY - g.sy : 0);
      h.patch({ dragY: 0, dragging: false });
      mode = 'idle';
      g.suppressUntil = Date.now() + 350;
      if (dy > 90) h.onDismiss();
      return;
    } else if (cur === 'pan' && s.dragging) {
      g.suppressUntil = Date.now() + 350;
    }
    h.patch({ dragX: 0, dragY: 0, dragging: false });
    mode = 'idle';
  };
  return { onTouchStart, onTouchMove, onTouchEnd, reset, shouldSuppressClick };
}

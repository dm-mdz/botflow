/**
 * BF-850 Zero-Idle-CPU single-shot offscreen <video> poster & metadata extractor.
 * Pure TS (0 Svelte runes, 0 setInterval, 0 DOM attachment of <video>, 0 direct RPC imports).
 */
export const MAX_VIDEO_POSTER_CACHE = 48;
export const MAX_CONCURRENT_VIDEO_PROBES = 1;
export const VIDEO_PROBE_TIMEOUT_MS = 6000;
const VIDEO_POSTER_MAX_EDGE = 480;
const VIDEO_POSTER_JPEG_QUALITY = 0.78;

export type VideoOrientation = 'landscape' | 'portrait' | 'square';
export interface VideoPosterMeta {
  readonly status: 'ready' | 'failed';
  readonly posterUrl?: string;
  readonly width?: number;
  readonly height?: number;
  readonly durationSec?: number;
  readonly orientation?: VideoOrientation;
}

const posterCache = new Map<string, VideoPosterMeta>();
const inFlightProbes = new Map<string, Promise<VideoPosterMeta>>();
const probeQueue: Array<() => void> = [];
let activeProbes = 0;

const pad2 = (n: number): string => (n < 10 ? `0${n}` : String(n));
export function formatVideoDuration(sec?: number | null): string {
  if (typeof sec !== 'number' || !Number.isFinite(sec) || sec < 0) return '';
  const total = Math.round(sec);
  const hours = Math.floor(total / 3600);
  const mins = Math.floor((total % 3600) / 60);
  const secs = total % 60;
  return hours > 0 ? `${hours}:${pad2(mins)}:${pad2(secs)}` : `${pad2(mins)}:${pad2(secs)}`;
}
export function classifyVideoOrientation(width?: number, height?: number): VideoOrientation {
  if (!width || !height || !Number.isFinite(width) || !Number.isFinite(height) || width <= 0 || height <= 0) {
    return 'landscape';
  }
  if (width / height >= 1.15) return 'landscape';
  if (height / width >= 1.15) return 'portrait';
  return 'square';
}
export function clampVideoAspectRatioCss(width?: number, height?: number): string {
  if (!width || !height || !Number.isFinite(width) || !Number.isFinite(height) || width <= 0 || height <= 0) {
    return '16 / 9';
  }
  const ar = Math.min(2.2, Math.max(0.5, width / height));
  return `${Number(ar.toFixed(4))} / 1`;
}
export function releaseVideoElement(video: HTMLVideoElement | null | undefined): void {
  if (!video) return;
  try { video.pause(); } catch (err) { void err; }
  try { video.removeAttribute('src'); } catch (err) { void err; }
  try { video.load(); } catch (err) { void err; }
}
export function getCachedVideoPoster(key: string): VideoPosterMeta | undefined {
  const hit = posterCache.get(key);
  if (!hit) return undefined;
  posterCache.delete(key);
  posterCache.set(key, hit);
  return hit;
}
export function seedVideoPosterCache(key: string, meta: VideoPosterMeta): void {
  if (!key) return;
  if (posterCache.has(key)) posterCache.delete(key);
  posterCache.set(key, meta);
  while (posterCache.size > MAX_VIDEO_POSTER_CACHE) {
    const oldest = posterCache.keys().next().value;
    if (oldest === undefined) break;
    posterCache.delete(oldest);
  }
}
export function clearFailedVideoPosterCache(): number {
  let cleared = 0;
  for (const [key, meta] of Array.from(posterCache.entries())) {
    if (meta.status === 'failed') { posterCache.delete(key); cleared += 1; }
  }
  return cleared;
}
export function clearVideoPosterCache(): void { posterCache.clear(); }

function acquireProbeSlot(): Promise<void> {
  if (activeProbes < MAX_CONCURRENT_VIDEO_PROBES) { activeProbes += 1; return Promise.resolve(); }
  return new Promise<void>((resolve) => { probeQueue.push(() => { activeProbes += 1; resolve(); }); });
}
function releaseProbeSlot(): void {
  activeProbes = Math.max(0, activeProbes - 1);
  probeQueue.shift()?.();
}
function capturePosterDataUrl(video: HTMLVideoElement, width: number, height: number): string | undefined {
  if (typeof document === 'undefined' || width <= 0 || height <= 0) return undefined;
  const scale = Math.min(1, VIDEO_POSTER_MAX_EDGE / Math.max(width, height));
  const canvas = document.createElement('canvas');
  canvas.width = Math.max(1, Math.round(width * scale));
  canvas.height = Math.max(1, Math.round(height * scale));
  try {
    const ctx = canvas.getContext('2d');
    if (!ctx) return undefined;
    ctx.drawImage(video, 0, 0, canvas.width, canvas.height);
    const dataUrl = canvas.toDataURL('image/jpeg', VIDEO_POSTER_JPEG_QUALITY);
    return dataUrl.startsWith('data:image/') ? dataUrl : undefined;
  } catch (err) { void err; return undefined; }
}
function runSingleVideoProbe(streamUrl: string, timeoutMs: number): Promise<VideoPosterMeta> {
  return new Promise<VideoPosterMeta>((resolve) => {
    const video = document.createElement('video');
    video.muted = true; video.playsInline = true; video.preload = 'metadata'; video.crossOrigin = 'anonymous';
    let settled = false;
    let seekIssued = false;
    let metaWidth: number | undefined;
    let metaHeight: number | undefined;
    let metaDuration: number | undefined;
    const finish = (meta: VideoPosterMeta): void => {
      if (settled) return;
      settled = true;
      clearTimeout(timer);
      video.onloadedmetadata = null; video.onseeked = null; video.onloadeddata = null; video.onerror = null;
      releaseVideoElement(video);
      resolve(meta);
    };
    const captureAndFinish = (): void => {
      const w = video.videoWidth > 0 ? video.videoWidth : metaWidth;
      const h = video.videoHeight > 0 ? video.videoHeight : metaHeight;
      const d = Number.isFinite(video.duration) && video.duration >= 0 ? video.duration : metaDuration;
      const posterUrl = w && h ? capturePosterDataUrl(video, w, h) : undefined;
      const orientation = classifyVideoOrientation(w, h);
      finish({ status: 'ready', orientation, ...(posterUrl ? { posterUrl } : {}), ...(w ? { width: w } : {}), ...(h ? { height: h } : {}), ...(d !== undefined ? { durationSec: d } : {}) });
    };
    const timer = setTimeout(() => finish({ status: 'failed' }), Math.max(1, timeoutMs));
    video.onerror = () => finish({ status: 'failed' });
    video.onseeked = () => captureAndFinish();
    video.onloadeddata = () => { if (!seekIssued) captureAndFinish(); };
    video.onloadedmetadata = () => {
      if (video.videoWidth > 0) metaWidth = video.videoWidth;
      if (video.videoHeight > 0) metaHeight = video.videoHeight;
      if (Number.isFinite(video.duration) && video.duration >= 0) metaDuration = video.duration;
      const seekTarget = metaDuration && metaDuration > 0 ? Math.min(0.1, metaDuration * 0.05) : 0;
      if (seekTarget > 0) {
        seekIssued = true;
        try { video.currentTime = seekTarget; } catch (err) { void err; seekIssued = false; captureAndFinish(); }
      } else { captureAndFinish(); }
    };
    video.src = streamUrl;
  });
}
export function probeVideoPoster(key: string, streamUrl: string, opts?: { timeoutMs?: number }): Promise<VideoPosterMeta> {
  const cacheKey = key.trim() || streamUrl.trim();
  const cached = getCachedVideoPoster(cacheKey);
  if (cached) return Promise.resolve(cached);
  const existing = inFlightProbes.get(cacheKey);
  if (existing) return existing;
  if (!streamUrl.trim() || typeof document === 'undefined') {
    const failed: VideoPosterMeta = { status: 'failed' };
    seedVideoPosterCache(cacheKey, failed);
    return Promise.resolve(failed);
  }
  const job = (async (): Promise<VideoPosterMeta> => {
    await acquireProbeSlot();
    try {
      const meta = await runSingleVideoProbe(streamUrl.trim(), opts?.timeoutMs ?? VIDEO_PROBE_TIMEOUT_MS);
      seedVideoPosterCache(cacheKey, meta);
      return meta;
    } finally { inFlightProbes.delete(cacheKey); releaseProbeSlot(); }
  })();
  inFlightProbes.set(cacheKey, job);
  return job;
}

export function observeVideoPosterElement(el: Element, onVisible: () => void): () => void {
  if (typeof IntersectionObserver !== 'function') { onVisible(); return () => {}; }
  let triggered = false;
  const observer = new IntersectionObserver((entries) => {
    if (triggered || !entries.some((e) => e.isIntersecting || e.intersectionRatio > 0)) return;
    triggered = true; observer.disconnect(); onVisible();
  }, { rootMargin: '160px' });
  observer.observe(el);
  return () => { triggered = true; observer.disconnect(); };
}

import { PLUSH_VIEWBOX_SIZE, type PlushEyeCoord } from './plush_geometry';
import type { PlushEyeId } from './plush_presets';

export { PLUSH_VIEWBOX_SIZE, type PlushEyeCoord };
export type EyeExpressionMode = 'open' | 'round' | 'sparkle' | 'smile' | 'thinking' | 'focus' | 'bewildered';
export interface BotMotionTiming { blinkDurationSec: number; blinkDelaySec: number; glanceDurationSec: number; glanceDelaySec: number; breatheDelaySec: number; }
export interface BotPokeFxState { pokeText: string | null; poked: boolean; squishing: boolean; smiling: boolean; glowing: boolean; combo: boolean; celebrating: boolean; }
export interface BotPokeTimers { arm: (key: string, ms: number, fn: () => void) => void; clearAll: () => void; }
export interface PlushCanvasTargets { body: HTMLCanvasElement | null; neck: HTMLCanvasElement | null; head: HTMLCanvasElement | null; glasses: HTMLCanvasElement | null; }

export const POKE_SMILE_MS = 950;
export const POKE_GLOW_MS = 680;
export const POKE_BUBBLE_MS = 2200;
export const POKE_COMBO_WINDOW_MS = 1500;
export const POKE_COMBO_THRESHOLD = 3;
export const POKE_COMBO_SPARKLE_MS = 1400;
export const PLUSH_MAX_DPR = 3;
export const PLUSH_STATIC_MIN_PX = 16;
export const STATIC_SPRITE_CACHE_LIMIT = 256;
const staticSpriteCache = new Map<string, string>();

export function hashMotionSeed(seedKey: string): number {
  let h = 2166136261;
  for (let i = 0; i < seedKey.length; i += 1) {
    h ^= seedKey.charCodeAt(i);
    h = Math.imul(h, 16777619) >>> 0;
  }
  return h >>> 0;
}

export function computeBotMotionTiming(seedKey: string): BotMotionTiming {
  const h = hashMotionSeed(seedKey || 'bot');
  const u1 = (h & 0xff) / 255;
  const u2 = ((h >>> 8) & 0xff) / 255;
  const u3 = ((h >>> 16) & 0xff) / 255;
  const u4 = ((h >>> 24) & 0xff) / 255;
  const blinkDurationSec = Number((3.4 + u1 * 2.2).toFixed(2));
  const glanceDurationSec = Number((6.4 + u3 * 3.4).toFixed(2));
  return {
    blinkDurationSec,
    blinkDelaySec: Number((-u2 * blinkDurationSec).toFixed(2)),
    glanceDurationSec,
    glanceDelaySec: Number((-u4 * glanceDurationSec).toFixed(2)),
    breatheDelaySec: Number((-((u1 + u3) * 0.5) * 4.2).toFixed(2)),
  };
}

export function resolveEyeExpression(animState: string, baseStyle: PlushEyeId): EyeExpressionMode {
  if (animState === 'done') return 'smile';
  if (animState === 'error') return 'bewildered';
  if (animState === 'thinking') return 'thinking';
  if (animState === 'busy') return 'focus';
  return baseStyle === 'smile' ? 'smile' : 'sparkle';
}

export const prefersReducedMotion = (): boolean =>
  typeof window !== 'undefined' && typeof window.matchMedia === 'function' && window.matchMedia('(prefers-reduced-motion: reduce)').matches;

export function computePointerEyeOffset(
  rect: Pick<DOMRect, 'left' | 'top' | 'width' | 'height'>,
  clientX: number,
  clientY: number,
  maxRadius = 260,
): { tx: number; ty: number } {
  if (rect.width <= 0 || rect.height <= 0) return { tx: 0, ty: 0 };
  const dx = clientX - (rect.left + rect.width / 2);
  const dy = clientY - (rect.top + rect.height / 2);
  const dist = Math.hypot(dx, dy);
  if (dist < 1 || dist > maxRadius) return { tx: 0, ty: 0 };
  const norm = Math.min(1, dist / 95) * (1 - (dist / maxRadius) * 0.35);
  return { tx: Number(((dx / dist) * 11 * norm).toFixed(2)), ty: Number(((dy / dist) * 8 * norm).toFixed(2)) };
}

export function attachHeroEyeTracking(el: HTMLElement, onOffset: (tx: number, ty: number) => void): () => void {
  if (typeof window === 'undefined' || prefersReducedMotion()) {
    onOffset(0, 0);
    return () => undefined;
  }
  let rafId: number | null = null;
  let lastX = 0;
  let lastY = 0;
  const flush = (): void => {
    rafId = null;
    const { tx, ty } = computePointerEyeOffset(el.getBoundingClientRect(), lastX, lastY);
    onOffset(tx, ty);
  };
  const onMove = (ev: PointerEvent): void => {
    lastX = ev.clientX;
    lastY = ev.clientY;
    if (rafId === null) rafId = window.requestAnimationFrame(flush);
  };
  const onReset = (): void => {
    if (rafId !== null) {
      window.cancelAnimationFrame(rafId);
      rafId = null;
    }
    onOffset(0, 0);
  };
  window.addEventListener('pointermove', onMove, { passive: true });
  window.addEventListener('pointerleave', onReset, { passive: true });
  window.addEventListener('blur', onReset);
  return () => {
    onReset();
    window.removeEventListener('pointermove', onMove);
    window.removeEventListener('pointerleave', onReset);
    window.removeEventListener('blur', onReset);
  };
}

export function recordPokeCombo(history: number[], now = Date.now(), windowMs = POKE_COMBO_WINDOW_MS, threshold = POKE_COMBO_THRESHOLD): boolean {
  const cutoff = now - windowMs;
  let keep = 0;
  for (let i = 0; i < history.length; i += 1) {
    if (history[i]! >= cutoff) {
      history[keep] = history[i]!;
      keep += 1;
    }
  }
  history.length = keep;
  history.push(now);
  if (history.length >= threshold) {
    history.length = 0;
    return true;
  }
  return false;
}

export const createInitialPokeFx = (): BotPokeFxState => ({
  pokeText: null, poked: false, squishing: false, smiling: false, glowing: false, combo: false, celebrating: false,
});

export function createBotPokeTimers(): BotPokeTimers {
  const timers: Record<string, ReturnType<typeof setTimeout> | null> = Object.create(null);
  return {
    arm(key: string, ms: number, fn: () => void): void {
      if (timers[key]) clearTimeout(timers[key]!);
      timers[key] = setTimeout(() => {
        timers[key] = null;
        fn();
      }, ms);
    },
    clearAll(): void {
      for (const key of Object.keys(timers)) {
        if (timers[key]) clearTimeout(timers[key]!);
        timers[key] = null;
      }
    },
  };
}

export function triggerAvatarSquishFx(fx: BotPokeFxState, timers: BotPokeTimers, withPatFeedback: boolean): void {
  fx.squishing = false;
  requestAnimationFrame(() => (fx.squishing = true));
  timers.arm('squish', 460, () => (fx.squishing = false));
  if (withPatFeedback) {
    fx.smiling = true;
    timers.arm('smile', POKE_SMILE_MS, () => (fx.smiling = false));
    fx.glowing = false;
    requestAnimationFrame(() => (fx.glowing = true));
    timers.arm('glow', POKE_GLOW_MS, () => (fx.glowing = false));
  }
}

export function triggerAvatarPokeFx(fx: BotPokeFxState, timers: BotPokeTimers, comboHits: number[], pickLine: (isCombo: boolean) => string): void {
  const isCombo = recordPokeCombo(comboHits);
  fx.poked = false;
  requestAnimationFrame(() => (fx.poked = true));
  if (isCombo) {
    fx.combo = false;
    requestAnimationFrame(() => (fx.combo = true));
    timers.arm('combo', POKE_COMBO_SPARKLE_MS, () => (fx.combo = false));
  }
  fx.pokeText = pickLine(isCombo);
  timers.arm('poke', POKE_BUBBLE_MS, () => {
    fx.pokeText = null;
    fx.poked = false;
  });
}

export function resolveAvatarAnimState(opts: { animated: boolean; paused: boolean; status: string | null; celebrating: boolean }): string {
  if (!opts.animated) return 'still';
  if (opts.paused) return 'paused';
  if (opts.status === 'offline' || opts.status === 'busy' || opts.status === 'thinking' || opts.status === 'waiting' || opts.status === 'error') return opts.status;
  return opts.status === 'done' || opts.celebrating ? 'done' : 'idle';
}

export const clearPlushStaticSpriteCache = (): void => { staticSpriteCache.clear(); };
export function evictPlushStaticSpriteLook(lookKey: string): void {
  const prefix = `${lookKey}@`;
  for (const key of Array.from(staticSpriteCache.keys())) if (key.startsWith(prefix)) staticSpriteCache.delete(key);
}
export function cachePlushStaticDataUrl(lookKey: string, px: number, minDpr: number, url: string): void {
  if (!url || url === 'data:,') return;
  const key = `${lookKey}@${computePlushStaticDrawPx(px, PLUSH_VIEWBOX_SIZE, Math.max(minDpr, resolvePlushDpr()))}`;
  staticSpriteCache.delete(key);
  staticSpriteCache.set(key, url);
  while (staticSpriteCache.size > STATIC_SPRITE_CACHE_LIMIT) {
    const oldest = staticSpriteCache.keys().next().value;
    if (oldest === undefined) break;
    staticSpriteCache.delete(oldest);
  }
}

export function resolvePlushDpr(): number {
  if (typeof window === 'undefined') return 1;
  const raw = Number(window.devicePixelRatio);
  return Math.max(1, Math.min(Number.isFinite(raw) && raw > 0 ? raw : 1, PLUSH_MAX_DPR));
}

export function computePlushLayerPx(size: number): number {
  const base = Math.max(1, Math.round(size));
  const raw = Math.max(base, Math.round(size * 1.38));
  return raw % 2 === base % 2 ? raw : raw + 1;
}

export const computePlushStaticDrawPx = (px: number, sourcePx: number, dpr = resolvePlushDpr()): number =>
  Math.min(Math.max(16, Math.round(sourcePx || PLUSH_VIEWBOX_SIZE)), Math.max(PLUSH_STATIC_MIN_PX, Math.round(computePlushLayerPx(px) * dpr)));
export const computePlushRigDrawPx = (px: number, sourcePx: number, dpr = resolvePlushDpr()): number =>
  Math.min(Math.max(16, Math.round(sourcePx || PLUSH_VIEWBOX_SIZE)), Math.max(16, Math.round(computePlushLayerPx(px) * dpr)));

export function drawCanvasMipmap(source: HTMLCanvasElement, targetCtx: CanvasRenderingContext2D, targetW: number, targetH: number): number {
  const srcW = source.width;
  const srcH = source.height;
  if (srcW <= 0 || srcH <= 0 || targetW <= 0 || targetH <= 0) return 0;
  let cur: HTMLCanvasElement = source;
  let curW = srcW;
  let curH = srcH;
  const scratch: HTMLCanvasElement[] = [];
  let passes = 0;
  try {
    if (typeof document !== 'undefined') {
      while (curW > targetW * 2 || curH > targetH * 2) {
        const nextW = curW > targetW * 2 ? Math.max(targetW, Math.round(curW / 2)) : curW;
        const nextH = curH > targetH * 2 ? Math.max(targetH, Math.round(curH / 2)) : curH;
        if (nextW === curW && nextH === curH) break;
        const stepCanvas = document.createElement('canvas');
        stepCanvas.width = nextW;
        stepCanvas.height = nextH;
        const stepCtx = stepCanvas.getContext('2d');
        if (!stepCtx) break;
        stepCtx.imageSmoothingEnabled = true;
        stepCtx.imageSmoothingQuality = 'high';
        stepCtx.drawImage(cur, 0, 0, curW, curH, 0, 0, nextW, nextH);
        scratch.push(stepCanvas);
        cur = stepCanvas;
        curW = nextW;
        curH = nextH;
        passes += 1;
      }
    }
    targetCtx.imageSmoothingEnabled = true;
    targetCtx.imageSmoothingQuality = 'high';
    targetCtx.drawImage(cur, 0, 0, curW, curH, 0, 0, targetW, targetH);
    return passes + 1;
  } finally {
    for (const c of scratch) {
      c.width = 0;
      c.height = 0;
    }
  }
}

export function getCachedPlushStaticDataUrl(lookKey: string, px: number, minDpr = 1): string | null {
  const key = `${lookKey}@${computePlushStaticDrawPx(px, PLUSH_VIEWBOX_SIZE, Math.max(minDpr, resolvePlushDpr()))}`;
  const hit = staticSpriteCache.get(key);
  if (!hit) return null;
  staticSpriteCache.delete(key);
  staticSpriteCache.set(key, hit);
  return hit;
}

export function getPlushStaticDataUrl(lookKey: string, combined: HTMLCanvasElement, px: number, minDpr = 1): string | null {
  if (combined.width <= 0 || combined.height <= 0) return null;
  const drawPx = computePlushStaticDrawPx(px, Math.min(combined.width, combined.height), Math.max(minDpr, resolvePlushDpr()));
  const key = `${lookKey}@${drawPx}`;
  const hit = staticSpriteCache.get(key);
  if (hit) {
    staticSpriteCache.delete(key);
    staticSpriteCache.set(key, hit);
    return hit;
  }
  if (typeof document === 'undefined') return null;
  const tmp = document.createElement('canvas');
  try {
    tmp.width = drawPx;
    tmp.height = drawPx;
    const ctx = tmp.getContext('2d');
    if (!ctx || drawCanvasMipmap(combined, ctx, drawPx, drawPx) === 0) return null;
    const url = tmp.toDataURL('image/png');
    if (!url || url === 'data:,') return null;
    staticSpriteCache.set(key, url);
    while (staticSpriteCache.size > STATIC_SPRITE_CACHE_LIMIT) {
      const oldest = staticSpriteCache.keys().next().value;
      if (oldest === undefined) break;
      staticSpriteCache.delete(oldest);
    }
    return url;
  } catch { return null; } finally {
    tmp.width = 0;
    tmp.height = 0;
  }
}

export function paintPlushRigTargets(
  rig: { body: HTMLCanvasElement; neck: HTMLCanvasElement | null; head: HTMLCanvasElement | null; glasses: HTMLCanvasElement | null },
  targets: PlushCanvasTargets,
  px: number,
): { ready: boolean; neck: boolean; head: boolean; glasses: boolean } {
  return {
    ready: drawPlushRigLayer(rig.body, targets.body, px),
    neck: drawPlushRigLayer(rig.neck, targets.neck, px),
    head: drawPlushRigLayer(rig.head, targets.head, px),
    glasses: drawPlushRigLayer(rig.glasses, targets.glasses, px),
  };
}

export function drawPlushRigLayer(source: HTMLCanvasElement | null, target: HTMLCanvasElement | null, px: number): boolean {
  if (!target) return false;
  if (!source || source.width <= 0 || source.height <= 0) {
    target.width = 0;
    target.height = 0;
    return false;
  }
  const drawPx = computePlushRigDrawPx(px, Math.min(source.width, source.height), resolvePlushDpr());
  target.width = drawPx;
  target.height = drawPx;
  const ctx = target.getContext('2d');
  if (!ctx) return false;
  ctx.clearRect(0, 0, drawPx, drawPx);
  return drawCanvasMipmap(source, ctx, drawPx, drawPx) > 0;
}

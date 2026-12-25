import { PLUSH_VIEWBOX_SIZE, type PlushEyeCoord } from './plush-geometry';
import type { PlushEyeId } from './plush-presets.js';

export { PLUSH_VIEWBOX_SIZE, type PlushEyeCoord };

export type EyeExpressionMode =
  'open' | 'round' | 'sparkle' | 'smile' | 'thinking' | 'focus' | 'bewildered';

export interface BotMotionTiming {
  blinkDurationSec: number;
  blinkDelaySec: number;
  glanceDurationSec: number;
  glanceDelaySec: number;
  breatheDelaySec: number;
}

export function hashMotionSeed(seedKey: string): number {
  let h = 2166136261;
  for (let i = 0; i < seedKey.length; i += 1) {
    h ^= seedKey.charCodeAt(i);
    h = Math.imul(h, 16777619) >>> 0;
  }
  return h >>> 0;
}

/**
 * Deterministic per-bot timing offsets so sibling bots in sidebars and grids
 * blink, glance, and breathe naturally out-of-phase (zero idle JS timers).
 */
export function computeBotMotionTiming(seedKey: string): BotMotionTiming {
  const h = hashMotionSeed(seedKey || 'bot');
  const u1 = (h & 0xff) / 255;
  const u2 = ((h >>> 8) & 0xff) / 255;
  const u3 = ((h >>> 16) & 0xff) / 255;
  const u4 = ((h >>> 24) & 0xff) / 255;

  const blinkDurationSec = Number((3.4 + u1 * 2.2).toFixed(2)); // 3.4s - 5.6s
  const blinkDelaySec = Number((-u2 * blinkDurationSec).toFixed(2));
  const glanceDurationSec = Number((6.4 + u3 * 3.4).toFixed(2)); // 6.4s - 9.8s
  const glanceDelaySec = Number((-u4 * glanceDurationSec).toFixed(2));
  const breatheDelaySec = Number((-((u1 + u3) * 0.5) * 4.2).toFixed(2));

  return {
    blinkDurationSec,
    blinkDelaySec,
    glanceDurationSec,
    glanceDelaySec,
    breatheDelaySec,
  };
}

export function resolveEyeExpression(animState: string, baseStyle: PlushEyeId): EyeExpressionMode {
  if (animState === 'done') return 'smile';
  if (animState === 'error') return 'bewildered';
  if (animState === 'thinking') return 'thinking';
  if (animState === 'busy') return 'focus';
  if (baseStyle === 'smile') return 'smile';
  return 'sparkle';
}

export function prefersReducedMotion(): boolean {
  if (typeof window === 'undefined' || typeof window.matchMedia !== 'function') return false;
  return window.matchMedia('(prefers-reduced-motion: reduce)').matches;
}

/**
 * Computes clamped eye tracking offset in 448-unit SVG space toward a pointer
 * position relative to an avatar element bounding rect.
 */
export function computePointerEyeOffset(
  rect: Pick<DOMRect, 'left' | 'top' | 'width' | 'height'>,
  clientX: number,
  clientY: number,
  maxRadius = 260,
): { tx: number; ty: number } {
  if (rect.width <= 0 || rect.height <= 0) return { tx: 0, ty: 0 };
  const cx = rect.left + rect.width / 2;
  const cy = rect.top + rect.height / 2;
  const dx = clientX - cx;
  const dy = clientY - cy;
  const dist = Math.hypot(dx, dy);
  if (dist < 1 || dist > maxRadius) return { tx: 0, ty: 0 };
  const falloff = 1 - (dist / maxRadius) * 0.35;
  const norm = Math.min(1, dist / 95) * falloff;
  const maxX = 11; // ~1.7px on a 56px hero avatar (448-unit viewBox)
  const maxY = 8; // ~1.2px vertically
  return {
    tx: Number(((dx / dist) * maxX * norm).toFixed(2)),
    ty: Number(((dy / dist) * maxY * norm).toFixed(2)),
  };
}

/**
 * Lightweight pointer-tracking listener for large avatars (size >= 48).
 * Schedules rAF strictly on pointermove events (zero idle CPU / zero timers).
 */
export function attachHeroEyeTracking(
  el: HTMLElement,
  onOffset: (tx: number, ty: number) => void,
): () => void {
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

export const POKE_SMILE_MS = 950;
export const POKE_GLOW_MS = 680;
export const POKE_BUBBLE_MS = 2200;
export const POKE_COMBO_WINDOW_MS = 1500;
export const POKE_COMBO_THRESHOLD = 3;
export const POKE_COMBO_SPARKLE_MS = 1400;

/**
 * Tracks rapid poke timestamps inside a sliding window and returns true
 * when the threshold (default: 3 hits within 1.5s) is reached, resetting the window.
 */
export function recordPokeCombo(
  history: number[],
  now = Date.now(),
  windowMs = POKE_COMBO_WINDOW_MS,
  threshold = POKE_COMBO_THRESHOLD,
): boolean {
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

export interface BotPokeFxState {
  pokeText: string | null;
  poked: boolean;
  squishing: boolean;
  smiling: boolean;
  glowing: boolean;
  combo: boolean;
  celebrating: boolean;
}

export function createInitialPokeFx(): BotPokeFxState {
  return {
    pokeText: null,
    poked: false,
    squishing: false,
    smiling: false,
    glowing: false,
    combo: false,
    celebrating: false,
  };
}

export interface BotPokeTimers {
  arm: (key: string, ms: number, fn: () => void) => void;
  clearAll: () => void;
}

export function createBotPokeTimers(): BotPokeTimers {
  const timers: Record<string, ReturnType<typeof setTimeout> | null> = Object.create(null);
  return {
    arm(key: string, ms: number, fn: () => void): void {
      const prev = timers[key];
      if (prev) clearTimeout(prev);
      timers[key] = setTimeout(() => {
        timers[key] = null;
        fn();
      }, ms);
    },
    clearAll(): void {
      for (const key of Object.keys(timers)) {
        if (timers[key]) clearTimeout(timers[key]);
        timers[key] = null;
      }
    },
  };
}

export function triggerAvatarSquishFx(
  fx: BotPokeFxState,
  timers: BotPokeTimers,
  withPatFeedback: boolean,
): void {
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

export function triggerAvatarPokeFx(
  fx: BotPokeFxState,
  timers: BotPokeTimers,
  comboHits: number[],
  pickLine: (isCombo: boolean) => string,
): void {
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

export function resolveAvatarAnimState(opts: {
  animated: boolean;
  paused: boolean;
  status: string | null;
  celebrating: boolean;
}): string {
  if (!opts.animated) return 'still';
  if (opts.paused) return 'paused';
  if (opts.status === 'offline') return 'offline';
  if (opts.status === 'busy') return 'busy';
  if (opts.status === 'thinking') return 'thinking';
  if (opts.status === 'waiting') return 'waiting';
  if (opts.status === 'done' || opts.celebrating) return 'done';
  if (opts.status === 'error') return 'error';
  return 'idle';
}

export const PLUSH_MAX_DPR = 3;
export const PLUSH_STATIC_MIN_PX = 16;
export const STATIC_SPRITE_CACHE_LIMIT = 64;
const staticSpriteCache = new Map<string, string>();

export function clearPlushStaticSpriteCache(): void {
  staticSpriteCache.clear();
}

export function resolvePlushDpr(): number {
  if (typeof window === 'undefined') return 1;
  const raw = Number(window.devicePixelRatio);
  return Math.max(1, Math.min(Number.isFinite(raw) && raw > 0 ? raw : 1, PLUSH_MAX_DPR));
}

/**
 * Computes the CSS plush layer box (~1.38x avatar size) with matching integer
 * parity to Math.round(size), ensuring centered placement lands on exact CSS pixels.
 */
export function computePlushLayerPx(size: number): number {
  const base = Math.max(1, Math.round(size));
  const raw = Math.max(base, Math.round(size * 1.38));
  return raw % 2 === base % 2 ? raw : raw + 1;
}

export function computePlushStaticDrawPx(
  px: number,
  sourcePx: number,
  dpr = resolvePlushDpr(),
): number {
  const srcCap = Math.max(16, Math.round(sourcePx || PLUSH_VIEWBOX_SIZE));
  const desired = Math.max(PLUSH_STATIC_MIN_PX, Math.round(computePlushLayerPx(px) * dpr));
  return Math.min(srcCap, desired);
}

export function computePlushRigDrawPx(
  px: number,
  sourcePx: number,
  dpr = resolvePlushDpr(),
): number {
  const srcCap = Math.max(16, Math.round(sourcePx || PLUSH_VIEWBOX_SIZE));
  const desired = Math.max(16, Math.round(computePlushLayerPx(px) * dpr));
  return Math.min(srcCap, desired);
}

/**
 * Progressive 2x mipmap downsampler: repeatedly halves source dimensions until
 * within 2x of target size, then executes a final high-quality draw onto targetCtx.
 * Prevents single-step multi-fold downsampling blur on detailed plush textures.
 */
export function drawCanvasMipmap(
  source: HTMLCanvasElement,
  targetCtx: CanvasRenderingContext2D,
  targetW: number,
  targetH: number,
): number {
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
        const stepCtx = stepCanvas.getContext('2d', { willReadFrequently: true });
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
    passes += 1;
    return passes;
  } finally {
    for (const c of scratch) {
      c.width = 0;
      c.height = 0;
    }
  }
}

export function getCachedPlushStaticDataUrl(lookKey: string, px: number): string | null {
  const drawPx = computePlushStaticDrawPx(px, PLUSH_VIEWBOX_SIZE, resolvePlushDpr());
  const key = `${lookKey}@${drawPx}`;
  const hit = staticSpriteCache.get(key);
  if (!hit) return null;
  staticSpriteCache.delete(key);
  staticSpriteCache.set(key, hit);
  return hit;
}

export function getPlushStaticDataUrl(
  lookKey: string,
  combined: HTMLCanvasElement,
  px: number,
): string | null {
  if (combined.width <= 0 || combined.height <= 0) return null;
  const srcPx = Math.min(combined.width, combined.height);
  const dpr = resolvePlushDpr();
  const drawPx = computePlushStaticDrawPx(px, srcPx, dpr);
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
    const ctx = tmp.getContext('2d', { willReadFrequently: true });
    if (!ctx) return null;
    if (drawCanvasMipmap(combined, ctx, drawPx, drawPx) === 0) return null;
    const url = tmp.toDataURL('image/png');
    if (!url || url === 'data:,') return null;
    staticSpriteCache.set(key, url);
    while (staticSpriteCache.size > STATIC_SPRITE_CACHE_LIMIT) {
      const oldest = staticSpriteCache.keys().next().value;
      if (oldest === undefined) break;
      staticSpriteCache.delete(oldest);
    }
    return url;
  } catch {
    return null;
  } finally {
    tmp.width = 0;
    tmp.height = 0;
  }
}

export interface PlushCanvasTargets {
  body: HTMLCanvasElement | null;
  neck: HTMLCanvasElement | null;
  head: HTMLCanvasElement | null;
  glasses: HTMLCanvasElement | null;
}

export function paintPlushRigTargets(
  rig: {
    body: HTMLCanvasElement;
    neck: HTMLCanvasElement | null;
    head: HTMLCanvasElement | null;
    glasses: HTMLCanvasElement | null;
  },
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

export function drawPlushRigLayer(
  source: HTMLCanvasElement | null,
  target: HTMLCanvasElement | null,
  px: number,
): boolean {
  if (!target) return false;
  if (!source || source.width <= 0 || source.height <= 0) {
    target.width = 0;
    target.height = 0;
    return false;
  }
  const srcPx = Math.min(source.width, source.height);
  const dpr = resolvePlushDpr();
  const drawPx = computePlushRigDrawPx(px, srcPx, dpr);
  target.width = drawPx;
  target.height = drawPx;
  const ctx = target.getContext('2d');
  if (!ctx) return false;
  ctx.clearRect(0, 0, drawPx, drawPx);
  return drawCanvasMipmap(source, ctx, drawPx, drawPx) > 0;
}

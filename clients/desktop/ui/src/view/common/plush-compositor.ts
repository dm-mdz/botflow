import plushMetaRaw from '../../assets/plush/meta.json';
import {
  computePlushStaticDrawPx,
  getCachedPlushStaticDataUrl,
  getPlushStaticDataUrl,
  resolvePlushDpr,
} from './plush-motion';
import {
  ACCESSORY_SLOTS,
  DEFAULT_ACCESSORY_COLORS,
  plushLookKey,
  type PlushAccessoryId,
  type PlushEyeId,
  type PlushLook,
} from './plush-presets.js';

interface ShapeMeta {
  body: readonly [number, number, number, number];
  eyes: readonly (readonly [number, number, number, number])[];
  layers: Readonly<Record<string, readonly [number, number, number, number]>>;
}

interface PlushMeta {
  size: number;
  shadow: readonly [number, number, number];
  shapes: Readonly<Record<string, ShapeMeta>>;
}

interface Strip {
  x: number;
  y: number;
  w: number;
  h: number;
  panels: Uint8ClampedArray[];
}

export interface PlushRigLayers {
  size: number;
  eyes: readonly (readonly [number, number, number, number])[];
  body: HTMLCanvasElement;
  neck: HTMLCanvasElement | null;
  head: HTMLCanvasElement | null;
  glasses: HTMLCanvasElement | null;
  combined: HTMLCanvasElement;
}

const PACK = plushMetaRaw as unknown as PlushMeta;
const STRIP_URLS = import.meta.glob('../../assets/plush/*/*.webp', {
  eager: true,
  query: '?url',
  import: 'default',
}) as Record<string, string>;

const EYE_INK = '#16161B';
const GLASSES_INK = '#23262B';
const BODY_BASE: readonly [number, number, number] = [247, 117, 37];
export const PLUSH_RIG_CACHE_LIMIT = 4;
export const PLUSH_STRIP_CACHE_LIMIT = 32;

const CLEAN_ALPHA = (() => {
  const lut = new Float32Array(256);
  for (let i = 0; i < 256; i += 1) lut[i] = i < 9 ? 0 : i > 247 ? 1 : i / 255;
  return lut;
})();

function hexRgb(hex: string): [number, number, number] {
  return [
    Number.parseInt(hex.slice(1, 3), 16) || 0,
    Number.parseInt(hex.slice(3, 5), 16) || 0,
    Number.parseInt(hex.slice(5, 7), 16) || 0,
  ];
}

function luma(rgb: readonly [number, number, number]): number {
  return 0.2126 * rgb[0] + 0.7152 * rgb[1] + 0.0722 * rgb[2];
}

function clamp(v: number, lo: number, hi: number): number {
  return Math.max(lo, Math.min(hi, v));
}

function interp(x: number, xs: readonly number[], ys: readonly number[]): number {
  if (x <= xs[0]!) return ys[0]!;
  for (let i = 1; i < xs.length; i += 1) {
    if (x <= xs[i]!) {
      return ys[i - 1]! + ((ys[i]! - ys[i - 1]!) * (x - xs[i - 1]!)) / (xs[i]! - xs[i - 1]!);
    }
  }
  return ys[ys.length - 1]!;
}

export function listPlushAssetUrls(): Readonly<Record<string, string>> {
  return STRIP_URLS;
}

export { getShapeEyeCoords } from './plush-geometry';

export function buildBodyLut(hex: string): Uint8ClampedArray {
  return bodyLut(hex);
}

function bodyLut(hex: string): Uint8ClampedArray {
  const c = hexRgb(hex);
  const lb = luma(BODY_BASE);
  const out = new Uint8ClampedArray(768);
  for (let v = 0; v < 256; v += 1) {
    const g = v / lb;
    for (let ch = 0; ch < 3; ch += 1) {
      out[v * 3 + ch] =
        g <= 1 ? c[ch]! * g : c[ch]! + (255 - c[ch]!) * clamp(((g - 1) * lb) / (255 - lb), 0, 1);
    }
  }
  return out;
}

function accessoryLut(hex: string): Uint8ClampedArray {
  const c = hexRgb(hex);
  const lc = luma(c);
  const gamma = clamp(1.6 - lc / 200, 0.5, 1.5);
  const k = interp(lc, [0, 55, 105, 205, 255], [0.4, 0.45, 1.3, 1.6, 1.7]);
  const out = new Uint8ClampedArray(768);
  for (let v = 0; v < 256; v += 1) {
    const g = v / 150;
    for (let ch = 0; ch < 3; ch += 1) {
      out[v * 3 + ch] =
        g <= 1
          ? c[ch]! * Math.pow(Math.max(g, 1e-4), gamma)
          : c[ch]! + (255 - c[ch]!) * clamp((g - 1) * k, 0, 1);
    }
  }
  return out;
}

const stripCache = new Map<string, Promise<Strip | null>>();

function loadStrip(shape: string, layer: string, count: number): Promise<Strip | null> {
  const key = `${shape}/${layer}`;
  const cached = stripCache.get(key);
  if (cached) {
    // True LRU promotion on hit
    stripCache.delete(key);
    stripCache.set(key, cached);
    return cached;
  }
  const pending = (async (): Promise<Strip | null> => {
    if (typeof document === 'undefined' || typeof Image === 'undefined') return null;
    const box = PACK.shapes[shape]?.layers[layer];
    const url = STRIP_URLS[`../../assets/plush/${shape}/${layer}.webp`];
    if (!box || !url) return null;
    const img = new Image();
    img.src = url;
    try {
      await img.decode();
    } catch {
      return null;
    }
    const [x, y, w, h] = box;
    const canvas = document.createElement('canvas');
    canvas.width = w * count;
    canvas.height = h;
    const ctx = canvas.getContext('2d', { willReadFrequently: true });
    if (!ctx) return null;
    ctx.drawImage(img, 0, 0);
    const data = ctx.getImageData(0, 0, w * count, h).data;
    const panels: Uint8ClampedArray[] = [];
    for (let p = 0; p < count; p += 1) {
      const out = new Uint8ClampedArray(w * h);
      for (let r = 0; r < h; r += 1) {
        for (let c = 0; c < w; c += 1) {
          out[r * w + c] = data[(r * w * count + p * w + c) * 4] ?? 0;
        }
      }
      panels.push(out);
    }
    canvas.width = 0;
    canvas.height = 0;
    return { x, y, w, h, panels };
  })().catch(() => null);
  stripCache.set(key, pending);
  while (stripCache.size > PLUSH_STRIP_CACHE_LIMIT) {
    const oldest = stripCache.keys().next().value;
    if (oldest === undefined) break;
    stripCache.delete(oldest);
  }
  return pending;
}

function drawEyes(ctx: CanvasRenderingContext2D, shape: ShapeMeta, style: PlushEyeId): void {
  ctx.save();
  ctx.fillStyle = EYE_INK;
  ctx.strokeStyle = EYE_INK;
  ctx.lineCap = 'round';
  for (const [cx, cy, rx, ry] of shape.eyes) {
    if (style === 'smile') {
      ctx.lineWidth = Math.max(5, rx * 0.7);
      ctx.beginPath();
      ctx.arc(cx, cy + ry * 0.2, rx * 1.15, Math.PI * 1.12, Math.PI * 1.88);
      ctx.stroke();
    } else {
      ctx.beginPath();
      ctx.ellipse(cx, cy, rx, ry, 0, 0, Math.PI * 2);
      ctx.fill();
      ctx.fillStyle = '#FFFFFF';
      ctx.beginPath();
      ctx.arc(cx - rx * 0.28, cy - ry * 0.3, Math.max(2.5, rx * 0.36), 0, Math.PI * 2);
      ctx.fill();
      ctx.fillStyle = EYE_INK;
    }
  }
  ctx.restore();
}

function floatToCanvas(px: Float32Array, size: number): HTMLCanvasElement | null {
  const bytes = new Uint8ClampedArray(px.length);
  for (let i = 0; i < px.length; i += 4) {
    bytes[i] = px[i] ?? 0;
    bytes[i + 1] = px[i + 1] ?? 0;
    bytes[i + 2] = px[i + 2] ?? 0;
    bytes[i + 3] = Math.round((px[i + 3] ?? 0) * 255);
  }
  const canvas = document.createElement('canvas');
  canvas.width = size;
  canvas.height = size;
  const ctx = canvas.getContext('2d', { willReadFrequently: true });
  if (!ctx) return null;
  ctx.putImageData(new ImageData(bytes, size, size), 0, 0);
  return canvas;
}

function eachPx(s: Strip, size: number, fn: (j: number, i: number) => void): void {
  for (let r = 0; r < s.h; r += 1) {
    for (let c = 0; c < s.w; c += 1) {
      fn(r * s.w + c, ((s.y + r) * size + s.x + c) * 4);
    }
  }
}

function compositeOver(px: Float32Array, size: number, s: Strip, hex: string): void {
  const lut = accessoryLut(hex);
  const [gray, alpha] = s.panels;
  eachPx(s, size, (j, i) => {
    const sa = CLEAN_ALPHA[alpha![j] ?? 0] ?? 0;
    if (sa === 0) return;
    const da = px[i + 3] ?? 0;
    const oa = sa + da * (1 - sa);
    const v = (gray![j] ?? 0) * 3;
    for (let ch = 0; ch < 3; ch += 1) {
      px[i + ch] = ((lut[v + ch] ?? 0) * sa + (px[i + ch] ?? 0) * da * (1 - sa)) / oa;
    }
    px[i + 3] = oa;
  });
}

const rigCache = new Map<string, Promise<PlushRigLayers | null>>();
const rigReady = new Map<string, PlushRigLayers>();

function releaseCanvasBacking(canvas: HTMLCanvasElement | null | undefined): void {
  if (!canvas) return;
  canvas.width = 0;
  canvas.height = 0;
}

function releasePlushRig(rig: PlushRigLayers | undefined): void {
  if (!rig) return;
  releaseCanvasBacking(rig.body);
  releaseCanvasBacking(rig.neck);
  releaseCanvasBacking(rig.head);
  releaseCanvasBacking(rig.glasses);
  releaseCanvasBacking(rig.combined);
}

function scheduleRigRelease(rig: PlushRigLayers | undefined): void {
  if (!rig) return;
  setTimeout(() => releasePlushRig(rig), 0);
}

export function getCachedPlushLayers(look: PlushLook): PlushRigLayers | null {
  const key = plushLookKey(look);
  const hit = rigReady.get(key);
  if (!hit) return null;
  // Promote in LRU order
  const pending = rigCache.get(key);
  if (pending) {
    rigCache.delete(key);
    rigCache.set(key, pending);
  }
  rigReady.delete(key);
  rigReady.set(key, hit);
  return hit;
}

export function bakePlushLayers(look: PlushLook): Promise<PlushRigLayers | null> {
  const key = plushLookKey(look);
  const existing = rigCache.get(key);
  if (existing) {
    rigCache.delete(key);
    rigCache.set(key, existing);
    return existing;
  }

  const work: Promise<PlushRigLayers | null> = composePlushLayers(look).then((rig) => {
    if (rigCache.get(key) === work) {
      if (rig) {
        const prev = rigReady.get(key);
        if (prev && prev !== rig) scheduleRigRelease(prev);
        rigReady.set(key, rig);
      } else {
        rigCache.delete(key);
      }
    } else if (rig) {
      // Evicted or superseded before bake completed; defer release until microtask consumers finish copying.
      scheduleRigRelease(rig);
    }
    return rig;
  });
  rigCache.set(key, work);
  while (rigCache.size > PLUSH_RIG_CACHE_LIMIT) {
    let victim: string | undefined;
    for (const k of rigCache.keys()) {
      if (rigReady.has(k)) {
        victim = k;
        break;
      }
    }
    if (victim === undefined) {
      victim = rigCache.keys().next().value;
    }
    if (victim === undefined) break;
    rigCache.delete(victim);
    const evicted = rigReady.get(victim);
    rigReady.delete(victim);
    scheduleRigRelease(evicted);
  }
  return work;
}

const staticBakeInFlight = new Map<string, Promise<string | null>>();

export function bakePlushStaticDataUrl(look: PlushLook, px: number): Promise<string | null> {
  const lookKey = plushLookKey(look);
  const hit = getCachedPlushStaticDataUrl(lookKey, px);
  if (hit) return Promise.resolve(hit);
  const cachedRig = getCachedPlushLayers(look);
  if (cachedRig) return Promise.resolve(getPlushStaticDataUrl(lookKey, cachedRig.combined, px));
  const drawPx = computePlushStaticDrawPx(px, PACK.size, resolvePlushDpr());
  const inflightKey = `${lookKey}@${drawPx}`;
  const existing = staticBakeInFlight.get(inflightKey);
  if (existing) return existing;

  const work = (async (): Promise<string | null> => {
    const base = await loadPlushBodyBase(look);
    if (!base) return null;
    const { size, info, bodyPx, glasses, trim, sortedAcc, accStrips } = base;
    sortedAcc.forEach((id, idx) => {
      const s = accStrips[idx];
      if (!s) return;
      const tone = look.accessoryColors[id] ?? DEFAULT_ACCESSORY_COLORS[id];
      compositeOver(bodyPx, size, s, tone);
      if (id === 'vest' && trim) {
        compositeOver(bodyPx, size, trim, luma(hexRgb(tone)) > 150 ? '#3A3F4B' : '#E0B786');
      }
    });
    const combined = floatToCanvas(bodyPx, size);
    if (!combined) return null;
    let glassesCanvas: HTMLCanvasElement | null = null;
    try {
      const cCtx = combined.getContext('2d', { willReadFrequently: true });
      if (!cCtx) return null;
      drawEyes(cCtx, info, look.eyes);
      if (glasses) {
        const gPx = new Float32Array(size * size * 4);
        compositeOver(gPx, size, glasses, GLASSES_INK);
        glassesCanvas = floatToCanvas(gPx, size);
        if (glassesCanvas) cCtx.drawImage(glassesCanvas, 0, 0);
      }
      return getPlushStaticDataUrl(lookKey, combined, px);
    } finally {
      releaseCanvasBacking(glassesCanvas);
      releaseCanvasBacking(combined);
    }
  })().finally(() => {
    if (staticBakeInFlight.get(inflightKey) === work) staticBakeInFlight.delete(inflightKey);
  });
  staticBakeInFlight.set(inflightKey, work);
  return work;
}

async function loadPlushBodyBase(look: PlushLook): Promise<{
  size: number;
  info: ShapeMeta;
  bodyPx: Float32Array;
  glasses: Strip | null;
  trim: Strip | null;
  bodyAccIds: PlushAccessoryId[];
  headIds: PlushAccessoryId[];
  sortedAcc: PlushAccessoryId[];
  accStrips: (Strip | null)[];
} | null> {
  if (typeof document === 'undefined' || typeof ImageData === 'undefined') return null;
  const shapeKey = look.shape in PACK.shapes ? look.shape : 'cloud';
  const info = PACK.shapes[shapeKey];
  if (!info) return null;

  const torsoIds = look.accessories.filter((id) => ACCESSORY_SLOTS[id] === 'torso');
  const neckIds = look.accessories.filter((id) => ACCESSORY_SLOTS[id] === 'neck');
  const headIds = look.accessories.filter((id) => ACCESSORY_SLOTS[id] === 'head');
  const bodyAccIds: PlushAccessoryId[] = [...torsoIds, ...neckIds];
  const sortedAcc: PlushAccessoryId[] = [...bodyAccIds, ...headIds];
  const glassesLayer = look.eyewear ? `glasses_${look.eyewear}` : null;
  const [body, glasses, trim, ...accStrips] = await Promise.all([
    loadStrip(shapeKey, 'body', 3),
    glassesLayer ? loadStrip(shapeKey, glassesLayer, 3) : Promise.resolve(null),
    sortedAcc.includes('vest') ? loadStrip(shapeKey, 'vest_trim', 2) : Promise.resolve(null),
    ...sortedAcc.map((id) => loadStrip(shapeKey, id, 4)),
  ]);
  if (!body) return null;

  const size = PACK.size;
  const bodyPx = new Float32Array(size * size * 4);
  const bLut = bodyLut(look.color);
  const [bLum, bAlpha, bShade] = body.panels;
  eachPx(body, size, (j, i) => {
    const v = (bLum![j] ?? 0) * 3;
    bodyPx[i] = bLut[v] ?? 0;
    bodyPx[i + 1] = bLut[v + 1] ?? 0;
    bodyPx[i + 2] = bLut[v + 2] ?? 0;
    bodyPx[i + 3] = CLEAN_ALPHA[bAlpha![j] ?? 0] ?? 0;
  });

  const [sr, sg, sb] = PACK.shadow.map((v) => 1 - v / 255) as [number, number, number];
  const applyShade = (s: Strip, panel: Uint8ClampedArray): void => {
    eachPx(s, size, (j, i) => {
      const a = CLEAN_ALPHA[panel[j] ?? 0] ?? 0;
      if (a > 0) {
        bodyPx[i] = (bodyPx[i] ?? 0) * (1 - a * sr);
        bodyPx[i + 1] = (bodyPx[i + 1] ?? 0) * (1 - a * sg);
        bodyPx[i + 2] = (bodyPx[i + 2] ?? 0) * (1 - a * sb);
      }
    });
  };

  for (const s of accStrips) {
    if (s?.panels[3]) {
      eachPx(s, size, (j, i) => {
        const cut = CLEAN_ALPHA[s.panels[3]![j] ?? 0] ?? 0;
        if (cut > 0) bodyPx[i + 3] = (bodyPx[i + 3] ?? 0) * (1 - cut);
      });
    }
  }
  for (const s of accStrips) {
    if (s?.panels[2]) applyShade(s, s.panels[2]);
  }
  if (glasses?.panels[2]) applyShade(glasses, glasses.panels[2]);
  if (look.eyes !== 'smile' && bShade) applyShade(body, bShade);

  return { size, info, bodyPx, glasses, trim, bodyAccIds, headIds, sortedAcc, accStrips };
}

async function composePlushLayers(look: PlushLook): Promise<PlushRigLayers | null> {
  const base = await loadPlushBodyBase(look);
  if (!base) return null;
  const { size, info, bodyPx, glasses, trim, bodyAccIds, headIds, sortedAcc, accStrips } = base;

  const bodyCanvas = floatToCanvas(bodyPx, size);
  if (!bodyCanvas) return null;

  let neckPx: Float32Array | null = bodyAccIds.length > 0 ? new Float32Array(size * size * 4) : null;
  let headPx: Float32Array | null = headIds.length > 0 ? new Float32Array(size * size * 4) : null;
  let hasNeck = false;
  let hasHead = false;

  sortedAcc.forEach((id, idx) => {
    const s = accStrips[idx];
    if (!s) return;
    const tone = look.accessoryColors[id] ?? DEFAULT_ACCESSORY_COLORS[id];
    const target = ACCESSORY_SLOTS[id] === 'head' ? headPx : neckPx;
    if (!target) return;
    compositeOver(target, size, s, tone);
    if (ACCESSORY_SLOTS[id] === 'head') hasHead = true;
    else hasNeck = true;
    if (id === 'vest' && trim) {
      compositeOver(target, size, trim, luma(hexRgb(tone)) > 150 ? '#3A3F4B' : '#E0B786');
    }
  });

  const neckCanvas = hasNeck && neckPx ? floatToCanvas(neckPx, size) : null;
  neckPx = null;
  const headCanvas = hasHead && headPx ? floatToCanvas(headPx, size) : null;
  headPx = null;
  let glassesCanvas: HTMLCanvasElement | null = null;
  if (glasses) {
    let gPx: Float32Array | null = new Float32Array(size * size * 4);
    compositeOver(gPx, size, glasses, GLASSES_INK);
    glassesCanvas = floatToCanvas(gPx, size);
    gPx = null;
  }

  const combined = document.createElement('canvas');
  combined.width = size;
  combined.height = size;
  const cCtx = combined.getContext('2d', { willReadFrequently: true });
  if (!cCtx) return null;
  cCtx.drawImage(bodyCanvas, 0, 0);
  if (neckCanvas) cCtx.drawImage(neckCanvas, 0, 0);
  if (headCanvas) cCtx.drawImage(headCanvas, 0, 0);
  drawEyes(cCtx, info, look.eyes);
  if (glassesCanvas) cCtx.drawImage(glassesCanvas, 0, 0);

  return {
    size,
    eyes: info.eyes,
    body: bodyCanvas,
    neck: neckCanvas,
    head: headCanvas,
    glasses: glassesCanvas,
    combined,
  };
}

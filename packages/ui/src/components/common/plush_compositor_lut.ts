import plushMetaRaw from '../../assets/plush/meta.json';
import type { PlushEyeId } from './plush_presets';

export interface ShapeMeta {
  body: readonly [number, number, number, number];
  eyes: readonly (readonly [number, number, number, number])[];
  layers: Readonly<Record<string, readonly [number, number, number, number]>>;
}
export interface PlushMeta { size: number; shadow: readonly [number, number, number]; shapes: Readonly<Record<string, ShapeMeta>>; }
export interface Strip { x: number; y: number; w: number; h: number; panels: Uint8ClampedArray[]; }
export interface PlushRigLayers {
  size: number;
  eyes: readonly (readonly [number, number, number, number])[];
  body: HTMLCanvasElement;
  neck: HTMLCanvasElement | null;
  head: HTMLCanvasElement | null;
  glasses: HTMLCanvasElement | null;
  combined: HTMLCanvasElement;
}

export const PACK = plushMetaRaw as unknown as PlushMeta;
const STRIP_URLS = import.meta.glob('../../assets/plush/*/*.webp', { eager: true, query: '?url', import: 'default' }) as Record<string, string>;

export const EYE_INK = '#16161B';
export const GLASSES_INK = '#23262B';
export const BODY_BASE: readonly [number, number, number] = [247, 117, 37];
export const PLUSH_RIG_CACHE_LIMIT = 4;
export const PLUSH_STRIP_CACHE_LIMIT = 32;

export const CLEAN_ALPHA = (() => {
  const lut = new Float32Array(256);
  for (let i = 0; i < 256; i += 1) lut[i] = i < 9 ? 0 : i > 247 ? 1 : i / 255;
  return lut;
})();

export const hexRgb = (hex: string): [number, number, number] => [
  Number.parseInt(hex.slice(1, 3), 16) || 0,
  Number.parseInt(hex.slice(3, 5), 16) || 0,
  Number.parseInt(hex.slice(5, 7), 16) || 0,
];
export const luma = (rgb: readonly [number, number, number]): number => 0.2126 * rgb[0] + 0.7152 * rgb[1] + 0.0722 * rgb[2];
const clamp = (v: number, lo: number, hi: number): number => Math.max(lo, Math.min(hi, v));
function interp(x: number, xs: readonly number[], ys: readonly number[]): number {
  if (x <= xs[0]!) return ys[0]!;
  for (let i = 1; i < xs.length; i += 1) {
    if (x <= xs[i]!) return ys[i - 1]! + ((ys[i]! - ys[i - 1]!) * (x - xs[i - 1]!)) / (xs[i]! - xs[i - 1]!);
  }
  return ys[ys.length - 1]!;
}

export const listPlushAssetUrls = (): Readonly<Record<string, string>> => STRIP_URLS;
export const buildBodyLut = (hex: string): Uint8ClampedArray => bodyLut(hex);

export function bodyLut(hex: string): Uint8ClampedArray {
  const c = hexRgb(hex);
  const lb = luma(BODY_BASE);
  const out = new Uint8ClampedArray(768);
  for (let v = 0; v < 256; v += 1) {
    const g = v / lb;
    for (let ch = 0; ch < 3; ch += 1) {
      out[v * 3 + ch] = g <= 1 ? c[ch]! * g : c[ch]! + (255 - c[ch]!) * clamp(((g - 1) * lb) / (255 - lb), 0, 1);
    }
  }
  return out;
}

export function accessoryLut(hex: string): Uint8ClampedArray {
  const c = hexRgb(hex);
  const lc = luma(c);
  const gamma = clamp(1.6 - lc / 200, 0.5, 1.5);
  const k = interp(lc, [0, 55, 105, 205, 255], [0.4, 0.45, 1.3, 1.6, 1.7]);
  const out = new Uint8ClampedArray(768);
  for (let v = 0; v < 256; v += 1) {
    const g = v / 150;
    for (let ch = 0; ch < 3; ch += 1) {
      out[v * 3 + ch] = g <= 1 ? c[ch]! * Math.pow(Math.max(g, 1e-4), gamma) : c[ch]! + (255 - c[ch]!) * clamp((g - 1) * k, 0, 1);
    }
  }
  return out;
}

const stripCache = new Map<string, Promise<Strip | null>>();

export function loadStrip(shape: string, layer: string, count: number): Promise<Strip | null> {
  const key = `${shape}/${layer}`;
  const cached = stripCache.get(key);
  if (cached) {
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
    try { await img.decode(); } catch { return null; }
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
        for (let c = 0; c < w; c += 1) out[r * w + c] = data[(r * w * count + p * w + c) * 4] ?? 0;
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

export function drawEyes(ctx: CanvasRenderingContext2D, shape: ShapeMeta, style: PlushEyeId): void {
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

export function floatToCanvas(px: Float32Array, size: number): HTMLCanvasElement | null {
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
  const ctx = canvas.getContext('2d');
  if (!ctx) return null;
  ctx.putImageData(new ImageData(bytes, size, size), 0, 0);
  return canvas;
}

export function eachPx(s: Strip, size: number, fn: (j: number, i: number) => void): void {
  for (let r = 0; r < s.h; r += 1) {
    for (let c = 0; c < s.w; c += 1) fn(r * s.w + c, ((s.y + r) * size + s.x + c) * 4);
  }
}

export function compositeOver(px: Float32Array, size: number, s: Strip, hex: string): void {
  const lut = accessoryLut(hex);
  const [gray, alpha] = s.panels;
  eachPx(s, size, (j, i) => {
    const sa = CLEAN_ALPHA[alpha![j] ?? 0] ?? 0;
    if (sa === 0) return;
    const da = px[i + 3] ?? 0;
    const oa = sa + da * (1 - sa);
    const v = (gray![j] ?? 0) * 3;
    for (let ch = 0; ch < 3; ch += 1) px[i + ch] = ((lut[v + ch] ?? 0) * sa + (px[i + ch] ?? 0) * da * (1 - sa)) / oa;
    px[i + 3] = oa;
  });
}

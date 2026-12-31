import { bakePlushPixelsInWorker, canUsePlushBakeWorker, floatPixelsToRgbaBytes, scheduleChunkedMainThreadBake } from './plush_bake_worker';
import { cachePlushStaticDataUrl, computePlushStaticDrawPx, getCachedPlushStaticDataUrl, getPlushStaticDataUrl, resolvePlushDpr } from './plush_motion';
import { ACCESSORY_SLOTS, DEFAULT_ACCESSORY_COLORS, plushLookKey, type PlushAccessoryId, type PlushLook } from './plush_presets';
import {
  CLEAN_ALPHA, GLASSES_INK, PACK, PLUSH_RIG_CACHE_LIMIT, PLUSH_STRIP_CACHE_LIMIT,
  bodyLut, buildBodyLut, compositeOver, drawEyes, eachPx, floatToCanvas, hexRgb,
  listPlushAssetUrls, loadStrip, luma, type PlushRigLayers, type ShapeMeta, type Strip,
} from './plush_compositor_lut';

export { getShapeEyeCoords } from './plush_geometry';
export { PLUSH_RIG_CACHE_LIMIT, PLUSH_STRIP_CACHE_LIMIT, buildBodyLut, listPlushAssetUrls, type PlushRigLayers };

const rigCache = new Map<string, Promise<PlushRigLayers | null>>();
const rigReady = new Map<string, PlushRigLayers>();
const staticBakeInFlight = new Map<string, Promise<string | null>>();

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

const scheduleRigRelease = (rig: PlushRigLayers | undefined): void => {
  if (rig) setTimeout(() => releasePlushRig(rig), 0);
};

export function getCachedPlushLayers(look: PlushLook): PlushRigLayers | null {
  const key = plushLookKey(look);
  const hit = rigReady.get(key);
  if (!hit) return null;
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
      } else rigCache.delete(key);
    } else if (rig) scheduleRigRelease(rig);
    return rig;
  });
  rigCache.set(key, work);
  while (rigCache.size > PLUSH_RIG_CACHE_LIMIT) {
    let victim: string | undefined;
    for (const k of rigCache.keys()) {
      if (rigReady.has(k)) { victim = k; break; }
    }
    if (victim === undefined) victim = rigCache.keys().next().value;
    if (victim === undefined) break;
    rigCache.delete(victim);
    const evicted = rigReady.get(victim);
    rigReady.delete(victim);
    scheduleRigRelease(evicted);
  }
  return work;
}

export function bakePlushStaticDataUrl(look: PlushLook, px: number, minDpr = 1): Promise<string | null> {
  const lookKey = plushLookKey(look);
  const hit = getCachedPlushStaticDataUrl(lookKey, px, minDpr);
  if (hit) return Promise.resolve(hit);
  const cachedRig = getCachedPlushLayers(look);
  if (cachedRig) return Promise.resolve(getPlushStaticDataUrl(lookKey, cachedRig.combined, px, minDpr));
  const drawPx = computePlushStaticDrawPx(px, PACK.size, Math.max(minDpr, resolvePlushDpr()));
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
      if (id === 'vest' && trim) compositeOver(bodyPx, size, trim, luma(hexRgb(tone)) > 150 ? '#3A3F4B' : '#E0B786');
    });
    let gPx: Float32Array | null = null;
    if (glasses) {
      gPx = new Float32Array(size * size * 4);
      compositeOver(gPx, size, glasses, GLASSES_INK);
    }
    if (canUsePlushBakeWorker()) {
      const workerUrl = await bakePlushPixelsInWorker({
        bodyRgba: floatPixelsToRgbaBytes(bodyPx),
        glassesRgba: gPx ? floatPixelsToRgbaBytes(gPx) : null,
        size, drawPx, eyes: info.eyes, eyeStyle: look.eyes,
      });
      if (workerUrl) {
        cachePlushStaticDataUrl(lookKey, px, minDpr, workerUrl);
        return workerUrl;
      }
    }
    return scheduleChunkedMainThreadBake(() => {
      const combined = floatToCanvas(bodyPx, size);
      if (!combined) return null;
      let glassesCanvas: HTMLCanvasElement | null = null;
      try {
        const cCtx = combined.getContext('2d');
        if (!cCtx) return null;
        drawEyes(cCtx, info, look.eyes);
        if (gPx) {
          glassesCanvas = floatToCanvas(gPx, size);
          if (glassesCanvas) cCtx.drawImage(glassesCanvas, 0, 0);
        }
        return getPlushStaticDataUrl(lookKey, combined, px, minDpr);
      } finally {
        releaseCanvasBacking(glassesCanvas);
        releaseCanvasBacking(combined);
      }
    });
  })().finally(() => {
    if (staticBakeInFlight.get(inflightKey) === work) staticBakeInFlight.delete(inflightKey);
  });
  staticBakeInFlight.set(inflightKey, work);
  return work;
}

async function loadPlushBodyBase(look: PlushLook): Promise<{
  size: number; info: ShapeMeta; bodyPx: Float32Array; glasses: Strip | null; trim: Strip | null;
  bodyAccIds: PlushAccessoryId[]; headIds: PlushAccessoryId[]; sortedAcc: PlushAccessoryId[]; accStrips: (Strip | null)[];
} | null> {
  if (typeof document === 'undefined' || typeof ImageData === 'undefined') return null;
  const shapeKey = look.shape in PACK.shapes ? look.shape : 'cloud';
  const info = PACK.shapes[shapeKey];
  if (!info) return null;

  const bodyAccIds: PlushAccessoryId[] = [
    ...look.accessories.filter((id) => ACCESSORY_SLOTS[id] === 'torso'),
    ...look.accessories.filter((id) => ACCESSORY_SLOTS[id] === 'neck'),
  ];
  const headIds = look.accessories.filter((id) => ACCESSORY_SLOTS[id] === 'head');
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
  for (const s of accStrips) if (s?.panels[2]) applyShade(s, s.panels[2]);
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
    if (id === 'vest' && trim) compositeOver(target, size, trim, luma(hexRgb(tone)) > 150 ? '#3A3F4B' : '#E0B786');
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
  const cCtx = combined.getContext('2d');
  if (!cCtx) return null;
  cCtx.drawImage(bodyCanvas, 0, 0);
  if (neckCanvas) cCtx.drawImage(neckCanvas, 0, 0);
  if (headCanvas) cCtx.drawImage(headCanvas, 0, 0);
  drawEyes(cCtx, info, look.eyes);
  if (glassesCanvas) cCtx.drawImage(glassesCanvas, 0, 0);
  return { size, eyes: info.eyes, body: bodyCanvas, neck: neckCanvas, head: headCanvas, glasses: glassesCanvas, combined };
}

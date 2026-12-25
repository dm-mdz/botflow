import {
  clearPlushLookHints,
  readPlushLookHintsRaw,
  writePlushLookHintsRaw,
} from '../../stores/prefs.svelte';
import { getShapeEyeCoords, PLUSH_VIEWBOX_SIZE, type PlushEyeCoord } from './plush-geometry';
import {
  plushLookKey,
  type PlushEyeId,
  type PlushLook,
  type PlushShapeId,
} from './plush-presets';

const DB_NAME = 'bf-plush-avatar-cache-v1';
const DB_VERSION = 1;
const STORE_NAME = 'frames';
export const PLUSH_CACHE_MAX_ENTRIES = 64;
export const PLUSH_CACHE_MAX_BYTES = Math.floor(1.5 * 1024 * 1024);
const MAX_LOOK_HINTS = 64;

interface StoredPlushFrame {
  key: string;
  dataUrl: string;
  bytes: number;
  lastUsedMs: number;
}

export interface PlushLookHint {
  lookKey: string;
  shape: PlushShapeId;
  color: string;
  eyes: PlushEyeId;
}

const VALID_SHAPES: ReadonlySet<string> = new Set([
  'cloud',
  'round',
  'drop',
  'squircle',
  'hexagon',
  'hexagon_pointy',
  'diamond',
  'soft_triangle',
  'flower6',
]);

const SHAPE_SVG_PATHS: Readonly<Record<PlushShapeId, string>> = {
  cloud:
    'M138 332 C84 332 62 292 72 246 C62 198 92 150 142 142 C164 98 220 84 268 104 C318 102 362 138 366 190 C392 222 384 282 346 312 C322 332 290 336 254 334 Z',
  round: 'M224 94 A130 130 0 1 0 224.1 94 Z',
  drop: 'M224 84 C278 152 344 214 344 276 C344 336 292 368 224 368 C156 368 104 336 104 276 C104 214 170 152 224 84 Z',
  squircle:
    'M138 96 H310 C346 96 356 106 356 142 V306 C356 342 346 352 310 352 H138 C102 352 92 342 92 306 V142 C92 106 102 96 138 96 Z',
  hexagon:
    'M158 108 L290 108 C306 108 318 116 326 130 L376 210 C384 222 384 234 376 246 L326 326 C318 340 306 348 290 348 L158 348 C142 348 130 340 122 326 L72 246 C64 234 64 222 72 210 L122 130 C130 116 142 108 158 108 Z',
  hexagon_pointy:
    'M224 84 L338 150 C348 156 354 166 354 178 L354 278 C354 290 348 300 338 306 L224 372 L110 306 C100 300 94 290 94 278 L94 178 C94 166 100 156 110 150 Z',
  diamond:
    'M224 84 C236 84 246 90 254 98 L354 198 C368 212 368 236 354 250 L254 350 C240 364 208 364 194 350 L94 250 C80 236 80 212 94 198 L194 98 C202 90 212 84 224 84 Z',
  soft_triangle:
    'M224 88 C246 88 264 102 278 126 L354 278 C368 308 352 346 318 346 L130 346 C96 346 80 308 94 278 L170 126 C184 102 202 88 224 88 Z',
  flower6:
    'M224 88 C258 88 278 112 276 138 C306 124 342 142 346 174 C350 202 332 222 314 232 C340 248 348 282 328 308 C308 332 274 334 254 316 C244 344 204 344 194 316 C174 334 140 332 120 308 C100 282 108 248 134 232 C116 222 98 202 102 174 C106 142 142 124 172 138 C170 112 190 88 224 88 Z',
};

const memoryMirror = new Map<string, { dataUrl: string; bytes: number }>();
let memoryTotalBytes = 0;
let dbPromise: Promise<IDBDatabase | null> | null = null;
let prewarmStarted = false;
let hintsCache: Record<string, PlushLookHint> | null = null;

export function resolvePlushCacheBucketPx(size: number): 36 | 56 | 96 {
  if (size <= 40) return 36;
  if (size <= 68) return 56;
  return 96;
}

export function buildPlushCacheKey(lookKey: string, size: number): string {
  return `${lookKey}@b${resolvePlushCacheBucketPx(size)}`;
}

function estimateDataUrlBytes(url: string): number {
  return url.length * 2;
}

function setMemoryEntry(key: string, dataUrl: string): void {
  const bytes = estimateDataUrlBytes(dataUrl);
  const existing = memoryMirror.get(key);
  if (existing) {
    memoryTotalBytes = Math.max(0, memoryTotalBytes - existing.bytes);
    memoryMirror.delete(key);
  }
  memoryMirror.set(key, { dataUrl, bytes });
  memoryTotalBytes += bytes;
  while (memoryMirror.size > PLUSH_CACHE_MAX_ENTRIES || memoryTotalBytes > PLUSH_CACHE_MAX_BYTES) {
    const oldest = memoryMirror.keys().next().value;
    if (oldest === undefined) break;
    const rec = memoryMirror.get(oldest);
    memoryMirror.delete(oldest);
    if (rec) memoryTotalBytes = Math.max(0, memoryTotalBytes - rec.bytes);
    if (memoryMirror.size <= 1) break;
  }
}

export function getPlushDataUrlSync(lookKey: string, size: number): string | null {
  const key = buildPlushCacheKey(lookKey, size);
  const hit = memoryMirror.get(key);
  if (!hit) return null;
  memoryMirror.delete(key);
  memoryMirror.set(key, hit);
  return hit.dataUrl;
}

function openCacheDb(): Promise<IDBDatabase | null> {
  if (typeof indexedDB === 'undefined') return Promise.resolve(null);
  if (dbPromise) return dbPromise;
  dbPromise = new Promise<IDBDatabase | null>((resolve) => {
    try {
      const req = indexedDB.open(DB_NAME, DB_VERSION);
      req.onupgradeneeded = () => {
        const db = req.result;
        if (!db.objectStoreNames.contains(STORE_NAME)) {
          db.createObjectStore(STORE_NAME, { keyPath: 'key' });
        }
      };
      req.onsuccess = () => resolve(req.result);
      req.onerror = () => resolve(null);
    } catch {
      resolve(null);
    }
  });
  return dbPromise;
}

async function pruneDbIfNeeded(db: IDBDatabase): Promise<void> {
  try {
    const tx = db.transaction(STORE_NAME, 'readwrite');
    const store = tx.objectStore(STORE_NAME);
    const allReq = store.getAll();
    await new Promise<void>((resolve) => {
      allReq.onsuccess = () => {
        const rows = (Array.isArray(allReq.result) ? allReq.result : []) as StoredPlushFrame[];
        let totalBytes = rows.reduce((sum, r) => sum + (Number(r.bytes) || 0), 0);
        if (rows.length <= PLUSH_CACHE_MAX_ENTRIES && totalBytes <= PLUSH_CACHE_MAX_BYTES) {
          resolve();
          return;
        }
        rows.sort((a, b) => (a.lastUsedMs || 0) - (b.lastUsedMs || 0));
        let remaining = rows.length;
        for (const row of rows) {
          if (remaining <= PLUSH_CACHE_MAX_ENTRIES && totalBytes <= PLUSH_CACHE_MAX_BYTES) break;
          store.delete(row.key);
          remaining -= 1;
          totalBytes = Math.max(0, totalBytes - (Number(row.bytes) || 0));
        }
        resolve();
      };
      allReq.onerror = () => resolve();
    });
  } catch {
    // Graceful no-op on quota or transaction error.
  }
}

export async function prewarmPlushAvatarCache(): Promise<number> {
  prewarmStarted = true;
  const db = await openCacheDb();
  if (!db) return memoryMirror.size;
  return new Promise<number>((resolve) => {
    try {
      const tx = db.transaction(STORE_NAME, 'readonly');
      const req = tx.objectStore(STORE_NAME).getAll();
      req.onsuccess = () => {
        const rows = (Array.isArray(req.result) ? req.result : []) as StoredPlushFrame[];
        rows.sort((a, b) => (a.lastUsedMs || 0) - (b.lastUsedMs || 0));
        for (const row of rows) {
          if (typeof row?.key === 'string' && typeof row?.dataUrl === 'string' && row.dataUrl) {
            setMemoryEntry(row.key, row.dataUrl);
          }
        }
        resolve(memoryMirror.size);
      };
      req.onerror = () => resolve(memoryMirror.size);
    } catch {
      resolve(memoryMirror.size);
    }
  });
}

export async function readPlushDataUrl(lookKey: string, size: number): Promise<string | null> {
  const syncHit = getPlushDataUrlSync(lookKey, size);
  if (syncHit) return syncHit;
  const db = await openCacheDb();
  if (!db) return null;
  const key = buildPlushCacheKey(lookKey, size);
  return new Promise<string | null>((resolve) => {
    try {
      const tx = db.transaction(STORE_NAME, 'readonly');
      const req = tx.objectStore(STORE_NAME).get(key);
      req.onsuccess = () => {
        const row = req.result as StoredPlushFrame | undefined;
        if (row && typeof row.dataUrl === 'string' && row.dataUrl) {
          setMemoryEntry(key, row.dataUrl);
          resolve(row.dataUrl);
        } else {
          resolve(null);
        }
      };
      req.onerror = () => resolve(null);
    } catch {
      resolve(null);
    }
  });
}

export async function writePlushDataUrl(
  lookKey: string,
  size: number,
  dataUrl: string,
): Promise<void> {
  if (!dataUrl || dataUrl === 'data:,') return;
  const key = buildPlushCacheKey(lookKey, size);
  setMemoryEntry(key, dataUrl);
  const db = await openCacheDb();
  if (!db) return;
  const record: StoredPlushFrame = {
    key,
    dataUrl,
    bytes: estimateDataUrlBytes(dataUrl),
    lastUsedMs: Date.now(),
  };
  await new Promise<void>((resolve) => {
    try {
      const tx = db.transaction(STORE_NAME, 'readwrite');
      tx.objectStore(STORE_NAME).put(record);
      tx.oncomplete = () => resolve();
      tx.onerror = () => resolve();
      tx.onabort = () => resolve();
    } catch {
      resolve();
    }
  });
  await pruneDbIfNeeded(db);
}

function loadLookHintsMap(): Record<string, PlushLookHint> {
  if (hintsCache) return hintsCache;
  const out: Record<string, PlushLookHint> = {};
  const raw = readPlushLookHintsRaw();
  if (raw) {
    try {
      const parsed = JSON.parse(raw) as unknown;
      if (parsed && typeof parsed === 'object' && !Array.isArray(parsed)) {
        for (const [id, entry] of Object.entries(parsed as Record<string, unknown>)) {
          if (!entry || typeof entry !== 'object') continue;
          const r = entry as Record<string, unknown>;
          const shape = typeof r.shape === 'string' && VALID_SHAPES.has(r.shape)
            ? (r.shape as PlushShapeId)
            : null;
          const color = typeof r.color === 'string' && /^#[0-9a-fA-F]{6}$/.test(r.color)
            ? r.color
            : null;
          if (!shape || !color) continue;
          const eyes: PlushEyeId = r.eyes === 'smile' ? 'smile' : 'sparkle';
          const lookKey = typeof r.lookKey === 'string' ? r.lookKey : '';
          out[id] = { lookKey, shape, color, eyes };
        }
      }
    } catch {
      // Ignore malformed stored hints
    }
  }
  hintsCache = out;
  return out;
}

export function readPlushLookHint(botId?: string | number): PlushLookHint | null {
  if (botId === undefined || botId === null || botId === '' || botId === 0) return null;
  const map = loadLookHintsMap();
  return map[String(botId)] ?? null;
}

export function readPlushLookHintAsLook(botId?: string | number): PlushLook | null {
  const h = readPlushLookHint(botId);
  if (!h) return null;
  return {
    shape: h.shape,
    color: h.color,
    eyes: h.eyes,
    eyewear: null,
    accessories: [],
    accessoryColors: {},
  };
}

export function writePlushLookHint(
  botId: string | number | undefined,
  look: PlushLook,
): void {
  if (botId === undefined || botId === null || botId === '' || botId === 0) return;
  const id = String(botId);
  const map = loadLookHintsMap();
  const next: PlushLookHint = {
    lookKey: plushLookKey(look),
    shape: look.shape,
    color: look.color,
    eyes: look.eyes,
  };
  const prev = map[id];
  if (
    prev &&
    prev.lookKey === next.lookKey &&
    prev.shape === next.shape &&
    prev.color === next.color &&
    prev.eyes === next.eyes
  ) {
    return;
  }
  map[id] = next;
  const keys = Object.keys(map);
  if (keys.length > MAX_LOOK_HINTS) {
    for (const dropKey of keys.slice(0, keys.length - MAX_LOOK_HINTS)) {
      delete map[dropKey];
    }
  }
  writePlushLookHintsRaw(JSON.stringify(map));
}

export function clearPlushAvatarCache(opts?: { clearHints?: boolean }): void {
  memoryMirror.clear();
  memoryTotalBytes = 0;
  hintsCache = null;
  prewarmStarted = false;
  dbPromise = null;
  if (opts?.clearHints) clearPlushLookHints();
}

export interface PlushSkeletonSpec {
  readonly viewBoxSize: number;
  readonly shape: PlushShapeId;
  readonly pathD: string;
  readonly color: string;
  readonly eyes: PlushEyeId;
  readonly eyeCoords: readonly PlushEyeCoord[];
}

export function buildPlushSkeletonSvg(
  look: Pick<PlushLook, 'shape' | 'color' | 'eyes'>,
): PlushSkeletonSpec {
  const shape: PlushShapeId = VALID_SHAPES.has(look.shape) ? look.shape : 'cloud';
  const color = /^#[0-9a-fA-F]{6}$/.test(look.color) ? look.color : '#4D8DFF';
  const eyes: PlushEyeId = look.eyes === 'smile' ? 'smile' : 'sparkle';
  return {
    viewBoxSize: PLUSH_VIEWBOX_SIZE,
    shape,
    pathD: SHAPE_SVG_PATHS[shape] ?? SHAPE_SVG_PATHS.cloud,
    color,
    eyes,
    eyeCoords: getShapeEyeCoords(shape),
  };
}

export function ensurePlushCachePrewarmed(): void {
  if (!prewarmStarted && typeof indexedDB !== 'undefined') {
    void prewarmPlushAvatarCache();
  }
}

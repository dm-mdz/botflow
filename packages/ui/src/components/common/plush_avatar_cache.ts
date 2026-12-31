import { registerAccountPurgeHook } from '../../bindings/account_switch_purge';
import { clearPlushLookHints, readPlushLookHintsRaw, writePlushLookHintsRaw } from '../../bindings/prefs.svelte';
import { workspaceStore } from '../../bindings/workspace.svelte';
import { evictPlushStaticSpriteLook, PLUSH_MAX_DPR, resolvePlushDpr } from './plush_motion';
import { ACCESSORY_SLOTS, parsePlushLookJson, plushLookKey, type PlushAccessoryId, type PlushEyeId, type PlushEyewearId, type PlushLook, type PlushShapeId } from './plush_presets';

export const PLUSH_CACHE_DB_NAME = 'bf-plush-avatar-cache-v2';
const LEGACY_V1_DB_NAME = 'bf-plush-avatar-cache';
const DB_NAME = PLUSH_CACHE_DB_NAME;
const DB_VERSION = 1;
const STORE_NAME = 'frames';
export const PLUSH_CACHE_MAX_ENTRIES = 320;
export const PLUSH_CACHE_MAX_BYTES = 12 * 1024 * 1024;
export const MAX_LOOK_HINTS = 512;
const HINTS_FLUSH_DEBOUNCE_MS = 250;
const IDB_PRUNE_DEBOUNCE_MS = 1500;
const IDLE_PREBAKE_BATCH = 4;

interface StoredPlushFrame { key: string; dataUrl: string; bytes: number; lastUsedMs: number; }
export interface PlushLookHint {
  lookKey: string; shape: PlushShapeId; color: string; eyes: PlushEyeId;
  eyewear?: PlushEyewearId | null; accessories?: PlushAccessoryId[]; accessoryColors?: Record<string, string>; updatedAtMs?: number;
}

const VALID_SHAPES: ReadonlySet<string> = new Set(['cloud', 'round', 'drop', 'squircle', 'hexagon', 'hexagon_pointy', 'diamond', 'soft_triangle', 'flower6']);
const VALID_EYEWEAR: ReadonlySet<string> = new Set(['round', 'square']);
const HEX_COLOR_RE = /^#[0-9a-fA-F]{6}$/;

const memoryMirror = new Map<string, { dataUrl: string; bytes: number }>();
let memoryTotalBytes = 0;
let dbPromise: Promise<IDBDatabase | null> | null = null;
let legacyV1Cleaned = false;
let prewarmStarted = false;
let hintsCache: Record<string, PlushLookHint> | null = null;
let hintsDirty = false;
let hintsFlushTimer: ReturnType<typeof setTimeout> | null = null;
let hintsLifecycleBound = false;
let idbPruneTimer: ReturnType<typeof setTimeout> | null = null;
let idlePrebakeHandler: ((look: PlushLook) => void) | null = null;
const idlePrebakeQueue = new Map<string, PlushLook>();
let idlePrebakeScheduled = false;

export const resolvePlushCacheBucketPx = (size: number): 36 | 56 | 96 => (size <= 40 ? 36 : size <= 68 ? 56 : 96);
export const resolvePlushBakeCssPx = (size: number): 40 | 68 | 112 => (size <= 40 ? 40 : size <= 68 ? 68 : 112);
export const resolvePlushCacheDpr = (dpr?: number): number => {
  const raw = dpr ?? resolvePlushDpr();
  return Math.round(Math.max(2, Math.min(Number.isFinite(raw) && raw > 0 ? raw : 2, PLUSH_MAX_DPR)) * 100) / 100;
};
export const buildPlushCacheKey = (lookKey: string, size: number, dpr?: number): string =>
  `${lookKey}@b${resolvePlushCacheBucketPx(size)}@d${resolvePlushCacheDpr(dpr)}@v2`;
const estimateDataUrlBytes = (url: string): number => url.length * 2;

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
    if (oldest === undefined || memoryMirror.size <= 1) break;
    const rec = memoryMirror.get(oldest);
    memoryMirror.delete(oldest);
    if (rec) memoryTotalBytes = Math.max(0, memoryTotalBytes - rec.bytes);
  }
}

async function runIdb<T>(mode: IDBTransactionMode, fn: (store: IDBObjectStore, done: (v: T) => void, tx: IDBTransaction) => void, fallback: T): Promise<T> {
  const db = await openCacheDb();
  if (!db) return fallback;
  return new Promise<T>((resolve) => {
    try {
      const tx = db.transaction(STORE_NAME, mode);
      fn(tx.objectStore(STORE_NAME), resolve, tx);
    } catch { resolve(fallback); }
  });
}

export function evictPlushLookCache(lookKey: string): void {
  if (!lookKey) return;
  const prefix = `${lookKey}@`;
  for (const [key, rec] of Array.from(memoryMirror.entries())) {
    if (!key.startsWith(prefix)) continue;
    memoryMirror.delete(key);
    memoryTotalBytes = Math.max(0, memoryTotalBytes - rec.bytes);
  }
  evictPlushStaticSpriteLook(lookKey);
  void runIdb('readwrite', (store, done) => {
    if (typeof IDBKeyRange !== 'undefined' && typeof IDBKeyRange.bound === 'function') {
      store.delete(IDBKeyRange.bound(prefix, `${prefix}\uffff`));
      done(undefined);
      return;
    }
    const req = store.getAll();
    req.onsuccess = () => {
      for (const row of (Array.isArray(req.result) ? req.result : []) as StoredPlushFrame[]) {
        if (typeof row?.key === 'string' && row.key.startsWith(prefix)) store.delete(row.key);
      }
      done(undefined);
    };
    req.onerror = () => done(undefined);
  }, undefined);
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
  if (!legacyV1Cleaned && typeof indexedDB.deleteDatabase === 'function') {
    legacyV1Cleaned = true;
    try { indexedDB.deleteDatabase(LEGACY_V1_DB_NAME); } catch (err) { void err; }
  }
  if (dbPromise) return dbPromise;
  const resetDb = (): void => { dbPromise = null; };
  dbPromise = new Promise<IDBDatabase | null>((resolve) => {
    const fail = (): void => { resetDb(); resolve(null); };
    try {
      const req = indexedDB.open(DB_NAME, DB_VERSION);
      req.onupgradeneeded = () => {
        if (!req.result.objectStoreNames.contains(STORE_NAME)) req.result.createObjectStore(STORE_NAME, { keyPath: 'key' });
      };
      req.onsuccess = () => {
        const db = req.result;
        db.onversionchange = () => { resetDb(); try { db.close(); } catch (err) { void err; } };
        db.onclose = resetDb;
        resolve(db);
      };
      req.onerror = fail;
      req.onblocked = fail;
    } catch { fail(); }
  });
  return dbPromise;
}

async function pruneDbIfNeeded(): Promise<void> {
  await runIdb('readwrite', (store, done) => {
    const req = store.getAll();
    req.onsuccess = () => {
      const rows = (Array.isArray(req.result) ? req.result : []) as StoredPlushFrame[];
      let totalBytes = rows.reduce((sum, r) => sum + (Number(r.bytes) || 0), 0);
      if (rows.length <= PLUSH_CACHE_MAX_ENTRIES && totalBytes <= PLUSH_CACHE_MAX_BYTES) return done(undefined);
      rows.sort((a, b) => (a.lastUsedMs || 0) - (b.lastUsedMs || 0));
      let remaining = rows.length;
      for (const row of rows) {
        if (remaining <= PLUSH_CACHE_MAX_ENTRIES && totalBytes <= PLUSH_CACHE_MAX_BYTES) break;
        store.delete(row.key);
        remaining -= 1;
        totalBytes = Math.max(0, totalBytes - (Number(row.bytes) || 0));
      }
      done(undefined);
    };
    req.onerror = () => done(undefined);
  }, undefined);
}

function schedulePruneDb(): void {
  if (idbPruneTimer !== null) clearTimeout(idbPruneTimer);
  idbPruneTimer = setTimeout(() => { idbPruneTimer = null; void pruneDbIfNeeded(); }, IDB_PRUNE_DEBOUNCE_MS);
}

export async function prewarmPlushAvatarCache(): Promise<number> {
  prewarmStarted = true;
  return runIdb('readonly', (store, done) => {
    const req = store.getAll();
    req.onsuccess = () => {
      const rows = ((Array.isArray(req.result) ? req.result : []) as StoredPlushFrame[]).sort((a, b) => (a.lastUsedMs || 0) - (b.lastUsedMs || 0));
      for (const r of rows) if (typeof r?.key === 'string' && typeof r?.dataUrl === 'string' && r.dataUrl) setMemoryEntry(r.key, r.dataUrl);
      done(memoryMirror.size);
    };
    req.onerror = () => done(memoryMirror.size);
  }, memoryMirror.size);
}

export async function readPlushDataUrl(lookKey: string, size: number): Promise<string | null> {
  const syncHit = getPlushDataUrlSync(lookKey, size);
  if (syncHit) return syncHit;
  const key = buildPlushCacheKey(lookKey, size);
  return runIdb<string | null>('readonly', (store, done) => {
    const req = store.get(key);
    req.onsuccess = () => {
      const row = req.result as StoredPlushFrame | undefined;
      if (row?.dataUrl) {
        setMemoryEntry(key, row.dataUrl);
        done(row.dataUrl);
      } else done(null);
    };
    req.onerror = () => done(null);
  }, null);
}

export async function writePlushDataUrl(lookKey: string, size: number, dataUrl: string): Promise<void> {
  if (!dataUrl || dataUrl === 'data:,') return;
  const key = buildPlushCacheKey(lookKey, size);
  setMemoryEntry(key, dataUrl);
  const record: StoredPlushFrame = { key, dataUrl, bytes: estimateDataUrlBytes(dataUrl), lastUsedMs: Date.now() };
  await runIdb('readwrite', (store, done, tx) => {
    store.put(record);
    tx.oncomplete = tx.onerror = tx.onabort = () => done(undefined);
  }, undefined);
  schedulePruneDb();
}

function sanitizeAccessoryColors(raw: unknown): Record<string, string> {
  const out: Record<string, string> = {};
  if (!raw || typeof raw !== 'object' || Array.isArray(raw)) return out;
  for (const [k, v] of Object.entries(raw as Record<string, unknown>)) if (k in ACCESSORY_SLOTS && typeof v === 'string' && HEX_COLOR_RE.test(v)) out[k] = v;
  return out;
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
          const shape = typeof r.shape === 'string' && VALID_SHAPES.has(r.shape) ? (r.shape as PlushShapeId) : null;
          const color = typeof r.color === 'string' && HEX_COLOR_RE.test(r.color) ? r.color : null;
          if (!shape || !color) continue;
          const eyes: PlushEyeId = r.eyes === 'smile' ? 'smile' : 'sparkle';
          const eyewear: PlushEyewearId = typeof r.eyewear === 'string' && VALID_EYEWEAR.has(r.eyewear) ? (r.eyewear as PlushEyewearId) : null;
          const accessories = Array.isArray(r.accessories) ? r.accessories.filter((a): a is PlushAccessoryId => typeof a === 'string' && a in ACCESSORY_SLOTS) : [];
          const accessoryColors = sanitizeAccessoryColors(r.accessoryColors);
          const lookKey = typeof r.lookKey === 'string' && r.lookKey ? r.lookKey : plushLookKey({ shape, color, eyes, eyewear, accessories, accessoryColors });
          const updatedAtMs = typeof r.updatedAtMs === 'number' && Number.isFinite(r.updatedAtMs) ? r.updatedAtMs : undefined;
          out[id] = { lookKey, shape, color, eyes, eyewear, accessories, accessoryColors, ...(updatedAtMs ? { updatedAtMs } : {}) };
        }
      }
    } catch (err) { void err; }
  }
  hintsCache = out;
  return out;
}

export function flushPlushLookHintsNow(): void {
  if (hintsFlushTimer !== null) clearTimeout(hintsFlushTimer);
  hintsFlushTimer = null;
  if (!hintsDirty || !hintsCache) return;
  hintsDirty = false;
  writePlushLookHintsRaw(JSON.stringify(hintsCache));
}

function scheduleHintsFlush(): void {
  hintsDirty = true;
  if (!hintsLifecycleBound && typeof window !== 'undefined') {
    hintsLifecycleBound = true;
    window.addEventListener('pagehide', () => flushPlushLookHintsNow());
    if (typeof document !== 'undefined') document.addEventListener('visibilitychange', () => { if (document.hidden) flushPlushLookHintsNow(); });
  }
  if (hintsFlushTimer !== null) clearTimeout(hintsFlushTimer);
  hintsFlushTimer = setTimeout(() => flushPlushLookHintsNow(), HINTS_FLUSH_DEBOUNCE_MS);
}

function buildHintFromLook(look: PlushLook): PlushLookHint {
  const eyewear: PlushEyewearId = look.eyewear === 'round' || look.eyewear === 'square' ? look.eyewear : null;
  const accessories = Array.isArray(look.accessories) ? look.accessories.filter((a): a is PlushAccessoryId => a in ACCESSORY_SLOTS) : [];
  const accessoryColors = sanitizeAccessoryColors(look.accessoryColors);
  const normalized: PlushLook = { shape: look.shape, color: look.color, eyes: look.eyes, eyewear, accessories, accessoryColors };
  return { lookKey: plushLookKey(normalized), shape: normalized.shape, color: normalized.color, eyes: normalized.eyes, eyewear, accessories, accessoryColors, updatedAtMs: Date.now() };
}

function hintMatchesLook(prev: PlushLookHint | undefined, next: PlushLookHint): boolean {
  if (!prev || prev.lookKey !== next.lookKey || prev.shape !== next.shape || prev.color !== next.color || prev.eyes !== next.eyes || (prev.eyewear ?? null) !== (next.eyewear ?? null)) return false;
  const [pa, na, pc, nc] = [prev.accessories ?? [], next.accessories ?? [], prev.accessoryColors ?? {}, next.accessoryColors ?? {}];
  if (pa.length !== na.length || pa.some((a, i) => a !== na[i])) return false;
  const pKeys = Object.keys(pc);
  return pKeys.length === Object.keys(nc).length && pKeys.every((k) => pc[k] === nc[k]);
}

const trimHintsCap = (map: Record<string, PlushLookHint>): void => {
  const keys = Object.keys(map);
  if (keys.length > MAX_LOOK_HINTS) for (const dropKey of keys.slice(0, keys.length - MAX_LOOK_HINTS)) delete map[dropKey];
};

export const readPlushLookHint = (botId?: string | number): PlushLookHint | null =>
  botId === undefined || botId === null || botId === '' || botId === 0 ? null : (loadLookHintsMap()[String(botId)] ?? null);

export const readPlushLookHintAsLook = (botId?: string | number): PlushLook | null => {
  const h = readPlushLookHint(botId);
  return h ? { shape: h.shape, color: h.color, eyes: h.eyes, eyewear: h.eyewear ?? null, accessories: h.accessories ? [...h.accessories] : [], accessoryColors: h.accessoryColors ? { ...h.accessoryColors } : {} } : null;
};

export function writePlushLookHint(botId: string | number | undefined, look: PlushLook): void {
  if (botId === undefined || botId === null || botId === '' || botId === 0) return;
  const id = String(botId);
  const map = loadLookHintsMap();
  const next = buildHintFromLook(look);
  if (hintMatchesLook(map[id], next)) return;
  map[id] = next;
  trimHintsCap(map);
  scheduleHintsFlush();
}

export const setPlushIdlePrebakeHandler = (fn: ((look: PlushLook) => void) | null): void => { idlePrebakeHandler = fn; };

function scheduleIdlePrebake(handler: (look: PlushLook) => void): void {
  if (idlePrebakeScheduled || idlePrebakeQueue.size === 0) return;
  idlePrebakeScheduled = true;
  const run = (): void => {
    idlePrebakeScheduled = false;
    let ran = 0;
    for (const [k, look] of Array.from(idlePrebakeQueue.entries())) {
      if (ran >= IDLE_PREBAKE_BATCH) break;
      idlePrebakeQueue.delete(k);
      ran += 1;
      try { handler(look); } catch (err) { void err; }
    }
    if (idlePrebakeQueue.size > 0) scheduleIdlePrebake(handler);
  };
  const ric = (globalThis as { requestIdleCallback?: (cb: () => void, opts?: { timeout: number }) => unknown }).requestIdleCallback;
  if (typeof ric === 'function') ric(run, { timeout: 600 });
  else setTimeout(run, 16);
}

export function syncPlushLookHintsIncremental(
  bots: readonly { id: number; avatarJson?: string | null }[],
  opts?: { isFullSnapshot?: boolean; prebake?: (look: PlushLook) => void },
): { unchanged: number; updated: number; removed: number } {
  const map = loadLookHintsMap();
  let [unchanged, updated, removed] = [0, 0, 0];
  const seenIds = new Set<string>();
  const prebaker = opts?.prebake ?? idlePrebakeHandler;
  const dropHint = (id: string): void => {
    if (!map[id]) return;
    if (map[id]!.lookKey) evictPlushLookCache(map[id]!.lookKey);
    delete map[id];
    removed += 1;
  };
  for (const bot of bots) {
    if (!bot || !Number.isFinite(bot.id) || bot.id <= 0) continue;
    const id = String(bot.id);
    seenIds.add(id);
    const parsed = parsePlushLookJson(bot.avatarJson);
    if (!parsed) { dropHint(id); continue; }
    const [next, prev] = [buildHintFromLook(parsed), map[id]];
    if (hintMatchesLook(prev, next)) { unchanged += 1; continue; }
    if (prev?.lookKey && prev.lookKey !== next.lookKey) evictPlushLookCache(prev.lookKey);
    map[id] = next;
    updated += 1;
    if (prebaker && !getPlushDataUrlSync(next.lookKey, 36)) idlePrebakeQueue.set(next.lookKey, parsed);
  }
  if (opts?.isFullSnapshot) for (const id of Object.keys(map)) if (!seenIds.has(id)) dropHint(id);
  if (updated > 0 || removed > 0) { trimHintsCap(map); scheduleHintsFlush(); }
  if (prebaker && idlePrebakeQueue.size > 0) scheduleIdlePrebake(prebaker);
  return { unchanged, updated, removed };
}

export function clearPlushAvatarCache(opts?: { clearHints?: boolean; resetLegacyCleanupFlag?: boolean }): void {
  if (hintsFlushTimer !== null) clearTimeout(hintsFlushTimer);
  if (idbPruneTimer !== null) clearTimeout(idbPruneTimer);
  [hintsFlushTimer, idbPruneTimer, hintsCache, dbPromise] = [null, null, null, null];
  [idlePrebakeScheduled, memoryTotalBytes, hintsDirty, prewarmStarted] = [false, 0, false, false];
  idlePrebakeQueue.clear();
  memoryMirror.clear();
  if (opts?.resetLegacyCleanupFlag) legacyV1Cleaned = false;
  if (opts?.clearHints) clearPlushLookHints();
}

export const ensurePlushCachePrewarmed = (): void => {
  if (!prewarmStarted && typeof indexedDB !== 'undefined') void prewarmPlushAvatarCache();
};

workspaceStore.onBotsSynced((bots, opts) => { syncPlushLookHintsIncremental(bots, opts); });
registerAccountPurgeHook('plush_avatar_cache', () => clearPlushAvatarCache());

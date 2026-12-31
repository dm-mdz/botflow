import { registerRpcDiagBridge } from '../rpc/rpc_diag_hooks';

export type DiagMod = 'CLI_WS' | 'CLI_IPC' | 'CLI_PUSH' | 'CLI_STRM' | 'CLI_JANK' | 'CLI_ASR';
export type DiagLvl = 3 | 4 | 6;
export type DiagFieldValue = string | number | boolean | null | undefined;
export type DiagFields = Record<string, DiagFieldValue>;

export interface DiagEntry {
  tsMs: number;
  mod: DiagMod;
  lvl: DiagLvl;
  ev: string;
  fields: Record<string, string | number>;
}

export interface DiagReportMeta {
  client?: string;
  appVer?: string;
  proto?: number;
  conn?: string;
  reconnects?: number;
  nowMs?: number;
}

export interface DiagStats {
  count: number;
  capacity: number;
  recorded: number;
  evicted: number;
  suppressed: number;
}

export interface DiagRecordOptions {
  coalesceKey?: string;
  nowMs?: number;
}

interface CoalesceBucket {
  key: string;
  mod: DiagMod;
  lvl: DiagLvl;
  ev: string;
  windowMs: number;
  windowStartMs: number;
  lastTsMs: number;
  suppressed: number;
  maxMs: number;
  maxBuildMs: number;
  maxRasterMs: number;
  baseFields: Record<string, string | number>;
}

export const DIAG_RING_CAPACITY = 200;
const MAX_COALESCE_BUCKETS = 16;
const MAX_FIELDS_PER_ENTRY = 8;
const MAX_VALUE_LEN = 48;

export const ALLOWED_DIAG_KEYS: ReadonlySet<string> = new Set([
  'conv', 'bot', 'proj', 'turn', 'seg', 'seq', 'code', 'rc', 'ms', 'dur_ms',
  'build_ms', 'raster_ms', 'max_ms', 'max_build_ms', 'max_raster_ms', 'stale_ms',
  'bytes', 'count', 'attempt', 'delay_ms', 'rtt_ms', 'suppressed', 'reason',
  'src', 'kind', 'state', 'mode', 'from_dev', 'to_dev', 'exec_dev', 'failover',
  'topic', 'method', 'err_name', 'native', 'is_reconnect', 'control_only', 'hit',
]);

const REDACT_PATTERNS: readonly RegExp[] = [
  /(bearer|basic)\s+\S+/i,
  /(sk|pk|rk|ghp|gho|glpat|xoxb|xoxp)-[A-Za-z0-9_-]{8,}/i,
  /(token|apikey|api_key|secret|password|passwd|auth)\s*[:=]\s*\S+/i,
  /[A-Za-z0-9+/]{44,}={0,2}/,
  /https?:\/\/\S*\?\S+/i,
];

function getCoalesceWindowMs(mod: DiagMod, ev: string): number {
  if (mod === 'CLI_JANK' && ev === 'FRAME_SLOW') return 5_000;
  if (
    mod === 'CLI_WS' &&
    (ev === 'WS_ERR' || ev === 'RPC_FAIL' || ev === 'WS_PING_TIMEOUT' || ev === 'WS_BG_SUSPEND')
  ) {
    return 10_000;
  }
  if (
    mod === 'CLI_WS' &&
    (ev === 'WS_CLOSE' ||
      ev === 'WS_DISCONNECT' ||
      ev === 'PRIMARY_REDIRECT_SKIP' ||
      ev === 'PRIMARY_REDIRECT_FAIL')
  ) {
    return 60_000;
  }
  if (mod === 'CLI_STRM' && (ev === 'BOT_HYDRATE' || ev === 'GRACE_HOLD' || ev === 'CLK_SYNC')) {
    return 60_000;
  }
  if (mod === 'CLI_PUSH' && ev === 'PRES_WATERMARK_RESET') return 10_000;
  if (mod === 'CLI_IPC' && ev === 'EXPORT_FAIL') return 60_000;
  if (mod === 'CLI_IPC' && ev === 'MEM_HIGH') return 300_000;
  return 0;
}

export function sanitizeDiagValue(raw: DiagFieldValue): string | number | undefined {
  if (raw === null || raw === undefined) return undefined;
  if (typeof raw === 'boolean') return raw ? 1 : 0;
  if (typeof raw === 'number') {
    if (!Number.isFinite(raw)) return undefined;
    return Number.isInteger(raw) ? raw : Math.round(raw * 100) / 100;
  }
  const flat = String(raw).replace(/[\r\n\t]+/g, ' ').trim();
  if (!flat) return undefined;
  for (const re of REDACT_PATTERNS) {
    if (re.test(flat)) return '[REDACTED]';
  }
  const clipped = flat.length > MAX_VALUE_LEN ? flat.slice(0, MAX_VALUE_LEN) : flat;
  return clipped.replace(/\s+/g, '_');
}

function sanitizeFields(raw?: DiagFields): Record<string, string | number> {
  const out: Record<string, string | number> = {};
  if (!raw) return out;
  let n = 0;
  for (const [k, v] of Object.entries(raw)) {
    if (n >= MAX_FIELDS_PER_ENTRY) break;
    if (!ALLOWED_DIAG_KEYS.has(k)) continue;
    const clean = sanitizeDiagValue(v);
    if (clean === undefined) continue;
    out[k] = clean;
    n += 1;
  }
  return out;
}

export function extractDiagErr(err: unknown, fallbackName = 'UNKNOWN'): { rc: number; err_name: string } {
  const obj = err && typeof err === 'object' ? (err as Record<string, unknown>) : null;
  const rawCode = obj?.code;
  const rc = typeof rawCode === 'number' && Number.isFinite(rawCode) ? rawCode : -1;
  const rawName = typeof obj?.errorName === 'string' && obj.errorName.trim()
    ? obj.errorName.trim()
    : typeof obj?.name === 'string' && obj.name.trim() && obj.name !== 'Error' && obj.name !== 'RpcError'
      ? obj.name.trim()
      : fallbackName;
  const safeName = /^[A-Za-z0-9_.-]{1,36}$/.test(rawName) ? rawName : fallbackName;
  return { rc, err_name: safeName };
}

export function formatDiagEntry(entry: DiagEntry): string {
  const iso = new Date(entry.tsMs).toISOString();
  const pairs = Object.entries(entry.fields).map(([k, v]) => `${k}=${v}`);
  const tail = pairs.length > 0 ? ` ${pairs.join(' ')}` : '';
  return `${iso} %%01${entry.mod}/${entry.lvl}/${entry.ev}(l):${tail}`;
}

export class ClientDiagRing {
  private readonly slots: Array<DiagEntry | undefined> = new Array(DIAG_RING_CAPACITY);
  private head = 0;
  private count = 0;
  private totalRecorded = 0;
  private totalEvicted = 0;
  private totalSuppressed = 0;
  private readonly buckets = new Map<string, CoalesceBucket>();

  private pushSlot(entry: DiagEntry): void {
    if (this.count === DIAG_RING_CAPACITY) {
      this.totalEvicted += 1;
    } else {
      this.count += 1;
    }
    this.slots[this.head] = entry;
    this.head = (this.head + 1) % DIAG_RING_CAPACITY;
    this.totalRecorded += 1;
  }

  private settleBucket(bucket: CoalesceBucket): void {
    if (bucket.suppressed <= 0) return;
    const summary: Record<string, string | number> = { ...bucket.baseFields };
    summary.suppressed = bucket.suppressed;
    if (bucket.maxMs > 0) summary.max_ms = bucket.maxMs;
    if (bucket.maxBuildMs > 0) summary.max_build_ms = bucket.maxBuildMs;
    if (bucket.maxRasterMs > 0) summary.max_raster_ms = bucket.maxRasterMs;
    this.pushSlot({
      tsMs: bucket.lastTsMs,
      mod: bucket.mod,
      lvl: bucket.lvl,
      ev: bucket.ev,
      fields: sanitizeFields(summary),
    });
    bucket.suppressed = 0;
    bucket.maxMs = 0;
    bucket.maxBuildMs = 0;
    bucket.maxRasterMs = 0;
  }

  private flushAllBuckets(): void {
    for (const bucket of this.buckets.values()) {
      this.settleBucket(bucket);
    }
  }

  record(
    mod: DiagMod,
    lvl: DiagLvl,
    ev: string,
    rawFields?: DiagFields,
    opts?: DiagRecordOptions,
  ): void {
    const tsMs = typeof opts?.nowMs === 'number' && Number.isFinite(opts.nowMs) ? opts.nowMs : Date.now();
    const cleanEv = ev.replace(/[^A-Za-z0-9_]/g, '').toUpperCase() || 'EVENT';
    const fields = sanitizeFields(rawFields);
    const windowMs = getCoalesceWindowMs(mod, cleanEv);

    if (windowMs > 0) {
      const bKey = `${mod}:${cleanEv}:${opts?.coalesceKey ?? ''}`;
      const existing = this.buckets.get(bKey);
      if (existing && tsMs >= existing.windowStartMs && tsMs - existing.windowStartMs < windowMs) {
        existing.suppressed += 1;
        existing.lastTsMs = tsMs;
        this.totalSuppressed += 1;
        const ms = typeof fields.ms === 'number' ? fields.ms : 0;
        const buildMs = typeof fields.build_ms === 'number' ? fields.build_ms : 0;
        const rasterMs = typeof fields.raster_ms === 'number' ? fields.raster_ms : 0;
        if (ms > existing.maxMs) existing.maxMs = ms;
        if (buildMs > existing.maxBuildMs) existing.maxBuildMs = buildMs;
        if (rasterMs > existing.maxRasterMs) existing.maxRasterMs = rasterMs;
        return;
      }
      if (existing) {
        this.settleBucket(existing);
        this.buckets.delete(bKey);
      } else if (this.buckets.size >= MAX_COALESCE_BUCKETS) {
        const oldestKey = this.buckets.keys().next().value;
        if (oldestKey !== undefined) {
          const oldest = this.buckets.get(oldestKey);
          if (oldest) this.settleBucket(oldest);
          this.buckets.delete(oldestKey);
        }
      }
      const baseFields: Record<string, string | number> = {};
      for (const k of ['src', 'method', 'rc', 'conv', 'to_dev', 'from_dev']) {
        if (fields[k] !== undefined) baseFields[k] = fields[k]!;
      }
      this.buckets.set(bKey, {
        key: bKey,
        mod,
        lvl,
        ev: cleanEv,
        windowMs,
        windowStartMs: tsMs,
        lastTsMs: tsMs,
        suppressed: 0,
        maxMs: typeof fields.ms === 'number' ? fields.ms : 0,
        maxBuildMs: typeof fields.build_ms === 'number' ? fields.build_ms : 0,
        maxRasterMs: typeof fields.raster_ms === 'number' ? fields.raster_ms : 0,
        baseFields,
      });
    }

    this.pushSlot({ tsMs, mod, lvl, ev: cleanEv, fields });
  }

  snapshot(flushCoalesced = true): DiagEntry[] {
    if (flushCoalesced) this.flushAllBuckets();
    if (this.count === 0) return [];
    const out: DiagEntry[] = new Array(this.count);
    const start = (this.head - this.count + DIAG_RING_CAPACITY) % DIAG_RING_CAPACITY;
    for (let i = 0; i < this.count; i += 1) {
      out[i] = this.slots[(start + i) % DIAG_RING_CAPACITY]!;
    }
    return out;
  }

  getStats(): DiagStats {
    return {
      count: this.count,
      capacity: DIAG_RING_CAPACITY,
      recorded: this.totalRecorded,
      evicted: this.totalEvicted,
      suppressed: this.totalSuppressed,
    };
  }

  formatTextReport(meta?: DiagReportMeta): string {
    const entries = this.snapshot(true);
    const stats = this.getStats();
    const client = sanitizeDiagValue(meta?.client ?? 'desktop') ?? 'desktop';
    const appVer = sanitizeDiagValue(meta?.appVer ?? '3.1.0') ?? '3.1.0';
    const proto = typeof meta?.proto === 'number' && Number.isFinite(meta.proto) ? meta.proto : 2;
    const conn = sanitizeDiagValue(meta?.conn ?? 'unknown') ?? 'unknown';
    const reconnects = typeof meta?.reconnects === 'number' && Number.isFinite(meta.reconnects) ? meta.reconnects : 0;
    const exportedUtc = new Date(meta?.nowMs ?? Date.now()).toISOString();
    const lines = [
      '# BotFlow Client Diagnostics (BF-658)',
      `# client=${client} app_ver=${appVer} proto=${proto} conn=${conn} reconnects=${reconnects}`,
      `# exported_utc=${exportedUtc} ring=${stats.count}/${stats.capacity} recorded=${stats.recorded} evicted=${stats.evicted} suppressed=${stats.suppressed}`,
      ...entries.map(formatDiagEntry),
    ];
    return `${lines.join('\n')}\n`;
  }

  clear(): void {
    this.slots.fill(undefined);
    this.head = 0;
    this.count = 0;
    this.buckets.clear();
  }

  reset(): void {
    this.clear();
    this.totalRecorded = 0;
    this.totalEvicted = 0;
    this.totalSuppressed = 0;
  }
}

export const clientDiagRing = new ClientDiagRing();

const ALLOWED_DIAG_MODS: ReadonlySet<DiagMod> = new Set([
  'CLI_WS', 'CLI_IPC', 'CLI_PUSH', 'CLI_STRM', 'CLI_JANK', 'CLI_ASR',
]);
const ALLOWED_DIAG_LVLS: ReadonlySet<DiagLvl> = new Set([3, 4, 6]);

export type NativeClientDiagRecorder = (
  mod: unknown,
  lvl: unknown,
  ev: unknown,
  rawFields?: DiagFields,
  opts?: string | DiagRecordOptions,
) => void;

if (typeof window !== 'undefined') {
  const win = window as Window & { __bfClientDiagRecord?: NativeClientDiagRecorder };
  win.__bfClientDiagRecord = (mod, lvl, ev, rawFields, opts): void => {
    if (typeof mod !== 'string' || !ALLOWED_DIAG_MODS.has(mod as DiagMod)) return;
    if (typeof lvl !== 'number' || !ALLOWED_DIAG_LVLS.has(lvl as DiagLvl)) return;
    if (typeof ev !== 'string' || !ev.trim()) return;
    const normOpts: DiagRecordOptions | undefined =
      typeof opts === 'string'
        ? (opts.trim() ? { coalesceKey: opts.trim() } : undefined)
        : opts && typeof opts === 'object'
          ? opts
          : undefined;
    clientDiagRing.record(mod as DiagMod, lvl as DiagLvl, ev, rawFields, normOpts);
  };
}

export function diagRpcOutcome(method: string, ms: number, err?: unknown): void {
  if (method === 'voice.asr.transcribe') return;
  const dur = Math.max(0, Math.round(ms));
  if (err !== undefined) {
    const { rc, err_name } = extractDiagErr(err, 'RPC_FAILED');
    clientDiagRing.record(
      'CLI_WS',
      3,
      'RPC_FAIL',
      { method, rc, err_name, ms: dur },
      { coalesceKey: `${method}:${rc}` },
    );
    return;
  }
  if (dur > 2000) {
    clientDiagRing.record('CLI_WS', 4, 'RPC_SLOW', { method, ms: dur });
  }
}

registerRpcDiagBridge({
  record: (mod, lvl, ev, fields, opts) => {
    clientDiagRing.record(mod, lvl, ev, fields, opts);
  },
  diagRpcOutcome,
  extractDiagErr,
});

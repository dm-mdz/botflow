import { VENDORS, type VendorId } from '../../gen/vendors.gen';
import { isEn, t } from '../../lib/i18n/index.svelte';

const VALID_VENDORS = new Set<string>(VENDORS.map((v) => v.id));

export function isVendorId(v: unknown): v is VendorId {
  return typeof v === 'string' && VALID_VENDORS.has(v);
}

export type DataSource = 'exact' | 'estimated' | 'unavailable';

export interface ParsedQuotaBucket {
  group: string;
  window: string;
  remainingRatio: number;
  resetAt: number | null;
}

export interface QuotaInfo {
  vendor: VendorId;
  remainingRatio: number;
  resetAt: number | null;
  plan?: string;
  buckets?: ParsedQuotaBucket[];
  dataSource: DataSource;
  deviceId?: string;
  offline?: boolean;
  timedOut?: boolean;
}

export interface RawQuotaBucket {
  group?: unknown;
  bucket?: unknown;
  window?: unknown;
  remaining_ratio?: unknown;
  remaining_fraction?: unknown;
  used?: unknown;
  limit?: unknown;
  reset_ms?: unknown;
  reset_at?: unknown;
  reset_time?: unknown;
  resetAt?: unknown;
  disabled?: unknown;
}

export interface RawQuotaResponse {
  vendor?: unknown;
  valid?: unknown;
  stale?: unknown;
  remaining_usd?: unknown;
  used_usd?: unknown;
  limit_usd?: unknown;
  remaining_ratio?: unknown;
  reset_ms?: unknown;
  reset_at?: unknown;
  updated_ms?: unknown;
  plan?: unknown;
  data_source?: unknown;
  buckets?: unknown;
  device_id?: unknown;
  offline?: unknown;
  timed_out?: unknown;
  error_code?: unknown;
}

export interface RawUsageTurn {
  vendor?: unknown;
  input_tokens?: unknown;
  output_tokens?: unknown;
  inputTokens?: unknown;
  outputTokens?: unknown;
  cache_read_tokens?: unknown;
  cache_hit_rate?: unknown;
  cost_usd?: unknown;
  costUsd?: unknown;
  created_ms?: unknown;
}

export interface RawBudgetItem {
  scope?: unknown;
  block_usd?: unknown;
  warn_usd?: unknown;
  spent_usd?: unknown;
  daily_limit_usd?: unknown;
  project_limit_usd?: unknown;
  dailyLimitUsd?: unknown;
  projectLimitUsd?: unknown;
}

export interface VendorUsageSummary {
  todayTokens: number;
  totalTokens: number;
  todayTurns: number;
  totalTurns: number;
  cacheHitPct: number | null;
  todayCostUsd: number;
  totalCostUsd: number;
}

export interface QuotaBucketDisplay {
  key: string;
  groupLabel: string;
  windowLabel: string;
  pct: number;
  barLow: boolean;
  barDanger: boolean;
  resetText: string;
  compactResetText: string;
}

export interface QuotaBucketGroupDisplay {
  groupLabel: string;
  isCurrent: boolean;
  buckets: readonly QuotaBucketDisplay[];
}

export interface QuotaCardDisplay {
  badgeText: string;
  barPct: number;
  barLow: boolean;
  metaLeft: string;
  metaRight: string;
  buckets?: readonly QuotaBucketDisplay[];
}

export function clampRatio(v: number): number {
  return Math.max(0, Math.min(1, v));
}

export function asFinite(v: unknown, def = 0): number {
  return typeof v === 'number' && Number.isFinite(v) ? v : def;
}

export function formatResetTime(
  resetAt: number | null | undefined,
  opts?: { windowLabel?: string; pct?: number; compact?: boolean },
): string {
  const nowMs = Date.now();
  if (opts?.pct !== undefined && opts.pct >= 100 && (!resetAt || resetAt <= nowMs)) {
    return t('满额');
  }
  if (!resetAt || !Number.isFinite(resetAt) || resetAt <= 0) {
    return opts?.pct !== undefined && opts.pct >= 100 ? t('满额') : t('按周期刷新');
  }
  const diffMs = resetAt - nowMs;
  if (diffMs <= 0) {
    return t('即将重置');
  }
  const totalMins = Math.max(1, Math.round(diffMs / 60_000));
  if (totalMins < 24 * 60) {
    const h = Math.floor(totalMins / 60);
    const m = totalMins % 60;
    const dur = `${h}:${String(m).padStart(2, '0')}`;
    return opts?.compact ? dur : t('{dur} 后重置', { dur });
  }
  const totalHours = Math.floor(totalMins / 60);
  const days = Math.floor(totalHours / 24);
  const remHours = totalHours % 24;
  if (opts?.compact) {
    return isEn() ? `${days}d ${remHours}h` : `${days}天${remHours}h`;
  }
  return isEn() ? `Resets in ${days}d ${remHours}h` : `${days}天${remHours}小时后重置`;
}

function parseResetMs(resetMs: unknown, resetAt: unknown, resetIso?: unknown): number | null {
  if (typeof resetMs === 'number' && Number.isFinite(resetMs) && resetMs > 0) return resetMs;
  if (typeof resetAt === 'number' && Number.isFinite(resetAt) && resetAt > 0) return resetAt;
  const isoCandidate = typeof resetAt === 'string' ? resetAt : resetIso;
  if (typeof isoCandidate === 'string' && isoCandidate.trim().length >= 10) {
    const parsed = Date.parse(isoCandidate.trim());
    if (Number.isFinite(parsed) && parsed > 0) return parsed;
  }
  return null;
}

export function normalizeQuotaWindowLabel(raw: string | undefined | null): string {
  const clean = (raw ?? '').trim();
  if (!clean) return '周期';
  const low = clean.toLowerCase().replace(/[\s_-]+/g, '');
  if (
    low === '7d' ||
    low === '7day' ||
    low === '7days' ||
    low === 'week' ||
    low === 'weekly' ||
    low === '周' ||
    low === '每周'
  ) {
    return '7d';
  }
  if (
    low === '5h' ||
    low === '5hour' ||
    low === '5hours' ||
    low === 'session' ||
    low === 'short'
  ) {
    return '5h';
  }
  if (low === '24h' || low === '1d' || low === '1day' || low === 'day' || low === 'daily') {
    return '24h';
  }
  if (low === '30d' || low === 'month' || low === 'monthly') {
    return '30d';
  }
  return clean;
}

export function parseQuotaBuckets(raw: unknown): ParsedQuotaBucket[] {
  if (!Array.isArray(raw)) return [];
  const out: ParsedQuotaBucket[] = [];
  for (const item of raw) {
    if (typeof item !== 'object' || item === null) continue;
    const b = item as RawQuotaBucket;
    const group =
      typeof b.group === 'string' && b.group.trim()
        ? b.group.trim()
        : typeof b.bucket === 'string' && b.bucket.trim()
          ? b.bucket.trim()
          : '';
    const win = normalizeQuotaWindowLabel(typeof b.window === 'string' ? b.window : '');
    if (!group) continue;
    let rawRatio: number | null = null;
    if (typeof b.remaining_ratio === 'number' && Number.isFinite(b.remaining_ratio)) {
      rawRatio = b.remaining_ratio;
    } else if (typeof b.remaining_fraction === 'number' && Number.isFinite(b.remaining_fraction)) {
      rawRatio = b.remaining_fraction;
    } else if (
      typeof b.limit === 'number' &&
      b.limit > 0 &&
      typeof b.used === 'number' &&
      Number.isFinite(b.used)
    ) {
      rawRatio = Math.max(0, (b.limit - b.used) / b.limit);
    }
    if (rawRatio === null) continue;
    out.push({
      group,
      window: win,
      remainingRatio: clampRatio(rawRatio),
      resetAt: parseResetMs(b.reset_ms, b.reset_at ?? b.resetAt, b.reset_time),
    });
  }
  return out;
}

export function parseQuotaResponse(vendor: VendorId, raw: unknown): QuotaInfo | null {
  if (typeof raw !== 'object' || raw === null) return null;
  const rec = raw as RawQuotaResponse;
  const plan =
    typeof rec.plan === 'string' && rec.plan.trim().length > 0 ? rec.plan.trim() : undefined;
  const deviceId =
    typeof rec.device_id === 'string' && rec.device_id.trim().length > 0
      ? rec.device_id.trim()
      : undefined;
  const offline =
    rec.offline === true || rec.data_source === 'offline' || rec.error_code === 'DEVICE_OFFLINE';
  const timedOut =
    rec.timed_out === true || rec.data_source === 'timeout' || rec.error_code === 'TIMEOUT';
  const deviceMeta = {
    ...(deviceId ? { deviceId } : {}),
    ...(offline ? { offline: true } : {}),
    ...(timedOut ? { timedOut: true } : {}),
  };
  const resetAt = parseResetMs(rec.reset_ms, rec.reset_at);
  if (offline) {
    return {
      vendor,
      remainingRatio: 0,
      resetAt,
      ...(plan ? { plan } : {}),
      ...deviceMeta,
      dataSource: 'unavailable',
    };
  }
  const buckets = parseQuotaBuckets(rec.buckets);
  const ds: DataSource =
    rec.data_source === 'exact' ||
    rec.data_source === 'estimated' ||
    rec.data_source === 'unavailable'
      ? rec.data_source
      : rec.stale === true
        ? 'estimated'
        : 'exact';

  if (ds === 'unavailable' || (rec.valid === false && buckets.length === 0 && rec.stale !== true)) {
    return {
      vendor,
      remainingRatio: 0,
      resetAt,
      ...(plan ? { plan } : {}),
      ...deviceMeta,
      dataSource: 'unavailable',
    };
  }

  if (
    typeof rec.remaining_ratio === 'number' &&
    Number.isFinite(rec.remaining_ratio) &&
    rec.remaining_ratio >= 0
  ) {
    return {
      vendor,
      remainingRatio: clampRatio(rec.remaining_ratio),
      resetAt,
      ...(plan ? { plan } : {}),
      ...(buckets.length > 0 ? { buckets } : {}),
      ...deviceMeta,
      dataSource: ds,
    };
  }

  if (buckets.length > 0) {
    const minRatio = Math.min(...buckets.map((b) => b.remainingRatio));
    const derivedReset = resetAt ?? buckets.find((b) => b.resetAt !== null)?.resetAt ?? null;
    return {
      vendor,
      remainingRatio: minRatio,
      resetAt: derivedReset,
      ...(plan ? { plan } : {}),
      buckets,
      ...deviceMeta,
      dataSource: ds,
    };
  }

  if (rec.valid === true) {
    const limit = asFinite(rec.limit_usd, 0);
    if (limit > 0) {
      const remaining =
        typeof rec.remaining_usd === 'number' && Number.isFinite(rec.remaining_usd)
          ? rec.remaining_usd
          : Math.max(0, limit - asFinite(rec.used_usd, 0));
      return {
        vendor,
        remainingRatio: clampRatio(remaining / limit),
        resetAt,
        ...(plan ? { plan } : {}),
        ...deviceMeta,
        dataSource: rec.stale === true ? 'estimated' : 'exact',
      };
    }
    return {
      vendor,
      remainingRatio: 0,
      resetAt,
      ...(plan ? { plan } : {}),
      ...deviceMeta,
      dataSource: 'unavailable',
    };
  }

  return rec.valid === false
    ? { vendor, remainingRatio: 0, resetAt, ...deviceMeta, dataSource: 'unavailable' }
    : null;
}

export function aggregateVendorUsage(
  turns: readonly RawUsageTurn[],
): Map<VendorId, VendorUsageSummary> {
  const startOfDay = new Date();
  startOfDay.setHours(0, 0, 0, 0);
  const dayMs = startOfDay.getTime();

  const acc = new Map<VendorId, VendorUsageSummary & { cacheSum: number; cacheCnt: number }>();

  for (const row of turns) {
    if (!isVendorId(row.vendor)) continue;
    const vendor = row.vendor;
    let cur = acc.get(vendor);
    if (!cur) {
      cur = {
        todayTokens: 0,
        totalTokens: 0,
        todayTurns: 0,
        totalTurns: 0,
        cacheHitPct: null,
        todayCostUsd: 0,
        totalCostUsd: 0,
        cacheSum: 0,
        cacheCnt: 0,
      };
      acc.set(vendor, cur);
    }
    const toks =
      Math.max(0, asFinite(row.input_tokens ?? row.inputTokens)) +
      Math.max(0, asFinite(row.output_tokens ?? row.outputTokens));
    const cost = Math.max(0, asFinite(row.cost_usd ?? row.costUsd));
    const createdMs = asFinite(row.created_ms);
    cur.totalTokens += toks;
    cur.totalTurns += 1;
    cur.totalCostUsd += cost;
    if (createdMs === 0 || createdMs >= dayMs) {
      cur.todayTokens += toks;
      cur.todayTurns += 1;
      cur.todayCostUsd += cost;
    }
    const hitRate = asFinite(row.cache_hit_rate, -1);
    if (hitRate >= 0 && hitRate <= 1) {
      cur.cacheSum += hitRate;
      cur.cacheCnt += 1;
    }
  }

  const out = new Map<VendorId, VendorUsageSummary>();
  for (const [vendor, st] of acc) {
    out.set(vendor, {
      todayTokens: st.todayTokens,
      totalTokens: st.totalTokens,
      todayTurns: st.todayTurns,
      totalTurns: st.totalTurns,
      cacheHitPct: st.cacheCnt > 0 ? Math.round((st.cacheSum / st.cacheCnt) * 100) : null,
      todayCostUsd: st.todayCostUsd,
      totalCostUsd: st.totalCostUsd,
    });
  }
  return out;
}

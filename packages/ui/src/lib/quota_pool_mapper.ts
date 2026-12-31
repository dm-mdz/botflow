import { VENDORS, type VendorId } from '@botflow/core/protocol';
import { isEn, t } from './i18n/index.svelte';

const VALID_VENDORS = new Set<string>(VENDORS.map((v) => v.id));
export const isVendorId = (v: unknown): v is VendorId => typeof v === 'string' && VALID_VENDORS.has(v);
export const clampRatio = (v: number): number => Math.max(0, Math.min(1, v));
export const asFinite = (v: unknown, def = 0): number =>
  typeof v === 'number' && Number.isFinite(v) ? v : def;

export type DataSource = 'exact' | 'estimated' | 'unavailable';
export type RawQuotaRecord = Record<string, unknown>;

export interface ParsedQuotaBucket {
  group: string;
  window: string;
  remainingRatio: number;
  resetAt: number | null;
  exhausted?: boolean;
}

export interface QuotaInfo {
  vendor: VendorId;
  remainingRatio: number;
  resetAt: number | null;
  plan?: string;
  exhausted?: boolean;
  buckets?: ParsedQuotaBucket[];
  dataSource: DataSource;
  deviceId?: string;
  offline?: boolean;
  timedOut?: boolean;
  throttled?: boolean;
  retryAfterMs?: number;
  inFlight?: boolean;
  updatedMs?: number;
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
  exhausted?: boolean;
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
  exhausted?: boolean;
  metaLeft: string;
  metaRight: string;
  buckets?: readonly QuotaBucketDisplay[];
}

export function isCodexNo5hPlan(plan: string | undefined | null): boolean {
  const norm = (plan ?? '').trim().toLowerCase();
  return Boolean(norm && !norm.includes('plus') && /\b(?:pro|10x|20x|50x)\b|pro[_-]|[_-]pro/.test(norm));
}

function formatWindowMinutes(mins: unknown): string {
  if (typeof mins !== 'number' || !Number.isFinite(mins) || mins <= 0) return '';
  if (mins % 1440 === 0) return `${Math.round(mins / 1440)}d`;
  if (mins % 60 === 0) return `${Math.round(mins / 60)}h`;
  return `${Math.round(mins)}m`;
}

export function formatResetTime(
  resetAt: number | null | undefined,
  opts?: { windowLabel?: string; pct?: number; compact?: boolean; exhausted?: boolean },
): string {
  const nowMs = Date.now();
  const isExhausted = opts?.exhausted === true || (opts?.pct !== undefined && opts.pct <= 0);
  if (!isExhausted && opts?.pct !== undefined && opts.pct >= 100 && (!resetAt || resetAt <= nowMs)) return t('满额');
  if (!resetAt || !Number.isFinite(resetAt) || resetAt <= 0) {
    if (isExhausted) return isEn() ? 'Exhausted' : '已耗尽';
    return opts?.pct !== undefined && opts.pct >= 100 ? t('满额') : t('按周期刷新');
  }
  const diffMs = resetAt - nowMs;
  if (diffMs <= 0) return t('即将重置');
  const totalMins = Math.max(1, Math.round(diffMs / 60_000));
  if (totalMins < 1440) {
    const dur = `${Math.floor(totalMins / 60)}:${String(totalMins % 60).padStart(2, '0')}`;
    return opts?.compact ? dur : t('{dur} 后重置', { dur });
  }
  const totalHours = Math.floor(totalMins / 60);
  const days = Math.floor(totalHours / 24);
  const remHours = totalHours % 24;
  if (opts?.compact) return isEn() ? `${days}d ${remHours}h` : `${days}天${remHours}h`;
  return isEn() ? `Resets in ${days}d ${remHours}h` : `${days}天${remHours}小时后重置`;
}

const normEpoch = (val: number): number => (val > 1e9 && val < 1e12 ? val * 1000 : val);

function parseResetMs(resetMs: unknown, resetAt: unknown, resetIso?: unknown): number | null {
  if (typeof resetMs === 'number' && Number.isFinite(resetMs) && resetMs > 0) return normEpoch(resetMs);
  if (typeof resetAt === 'number' && Number.isFinite(resetAt) && resetAt > 0) return normEpoch(resetAt);
  const iso = typeof resetAt === 'string' ? resetAt : resetIso;
  if (typeof iso === 'string' && iso.trim().length >= 10) {
    const parsed = Date.parse(iso.trim());
    if (Number.isFinite(parsed) && parsed > 0) return parsed;
  }
  return null;
}

const WINDOW_ALIASES: Readonly<Record<string, string>> = {
  '7d': '7d', '7day': '7d', '7days': '7d', week: '7d', weekly: '7d', 周: '7d', 每周: '7d',
  '5h': '5h', '5hour': '5h', '5hours': '5h', session: '5h', short: '5h',
  '24h': '24h', '1d': '24h', '1day': '24h', day: '24h', daily: '24h',
  '30d': '30d', month: '30d', monthly: '30d',
  primary: '周期', overall: '周期', total: '周期', unknown: '周期',
};

export function normalizeQuotaWindowLabel(raw: string | undefined | null): string {
  const clean = (raw ?? '').trim();
  return clean ? (WINDOW_ALIASES[clean.toLowerCase().replace(/[\s_-]+/g, '')] ?? clean) : '周期';
}

const readUsedPct = (rec: RawQuotaRecord): number | null => {
  const raw = rec.used_pct ?? rec.usedPercent ?? rec.used_percent;
  return typeof raw === 'number' && Number.isFinite(raw) ? raw : null;
};

function readBucketRatio(b: RawQuotaRecord, usedPct: number | null): number | null {
  if (b.exhausted === true) return 0;
  const direct = b.remaining_ratio ?? b.remainingRatio ?? b.remaining_fraction;
  if (typeof direct === 'number' && Number.isFinite(direct)) return direct;
  if (usedPct !== null) return (100 - usedPct) / 100;
  if (typeof b.limit === 'number' && b.limit > 0 && typeof b.used === 'number' && Number.isFinite(b.used)) {
    return Math.max(0, (b.limit - b.used) / b.limit);
  }
  return null;
}

export function parseQuotaBuckets(
  raw: unknown,
  opts?: { defaultGroup?: string; plan?: string; vendor?: VendorId },
): ParsedQuotaBucket[] {
  if (!Array.isArray(raw)) return [];
  const no5hCodex = opts?.vendor === 'codex' && isCodexNo5hPlan(opts?.plan);
  const out: ParsedQuotaBucket[] = [];
  for (const item of raw) {
    if (typeof item !== 'object' || item === null) continue;
    const b = item as RawQuotaRecord;
    if (b.disabled === true) continue;
    const group =
      (typeof b.group === 'string' && b.group.trim()) ||
      (typeof b.bucket === 'string' && b.bucket.trim()) ||
      opts?.defaultGroup || '';
    const win = normalizeQuotaWindowLabel(
      (typeof b.window === 'string' && b.window.trim()) ||
        formatWindowMinutes(b.window_minutes ?? b.windowDurationMins),
    );
    if (!group || (no5hCodex && win === '5h')) continue;
    const usedPct = readUsedPct(b);
    const rawRatio = readBucketRatio(b, usedPct);
    if (rawRatio === null) continue;
    const ratio = clampRatio(rawRatio);
    const exhausted = b.exhausted === true || (usedPct !== null && usedPct >= 100) || ratio <= 0;
    out.push({
      group,
      window: win,
      remainingRatio: exhausted ? 0 : ratio,
      resetAt: parseResetMs(b.reset_ms, b.reset_at ?? b.resets_at ?? b.resetsAt ?? b.resetAt, b.reset_time),
      ...(exhausted ? { exhausted: true } : {}),
    });
  }
  return out;
}

function extractQuotaMeta(rec: RawQuotaRecord) {
  const rawPlan = rec.plan ?? rec.plan_type ?? rec.planType;
  const plan = typeof rawPlan === 'string' && rawPlan.trim() ? rawPlan.trim() : undefined;
  const deviceId = typeof rec.device_id === 'string' && rec.device_id.trim() ? rec.device_id.trim() : undefined;
  const offline = rec.offline === true || rec.data_source === 'offline' || rec.error_code === 'DEVICE_OFFLINE';
  const timedOut = rec.timed_out === true || rec.data_source === 'timeout' || rec.error_code === 'TIMEOUT';
  const updatedMs = asFinite(rec.updated_ms, 0);
  const retryAfterMs = asFinite(rec.retry_after_ms, 0);
  return {
    plan,
    offline,
    meta: {
      ...(plan ? { plan } : {}),
      ...(deviceId ? { deviceId } : {}),
      ...(offline ? { offline: true } : {}),
      ...(timedOut ? { timedOut: true } : {}),
      ...(rec.throttled === true ? { throttled: true } : {}),
      ...(retryAfterMs > 0 ? { retryAfterMs } : {}),
      ...(rec.in_flight === true ? { inFlight: true } : {}),
      ...(updatedMs > 0 ? { updatedMs } : {}),
    },
  };
}

export function parseQuotaResponse(vendor: VendorId, raw: unknown): QuotaInfo | null {
  if (typeof raw !== 'object' || raw === null) return null;
  const rec = raw as RawQuotaRecord;
  const { plan, offline, meta } = extractQuotaMeta(rec);
  const resetAt = parseResetMs(rec.reset_ms, rec.reset_at ?? rec.resets_at ?? rec.resetsAt);
  if (offline) return { vendor, remainingRatio: 0, resetAt, ...meta, dataSource: 'unavailable' };

  const defaultGroup = vendor === 'codex' ? 'Codex' : vendor === 'agy' ? 'Antigravity' : vendor;
  const buckets = parseQuotaBuckets(
    Array.isArray(rec.buckets) ? rec.buckets : Array.isArray(rec.windows) ? rec.windows : [],
    { defaultGroup, plan, vendor },
  );
  const topUsedPct = readUsedPct(rec);
  const hasTopRatio = typeof rec.remaining_ratio === 'number' && Number.isFinite(rec.remaining_ratio);
  const topExhausted =
    rec.exhausted === true || (topUsedPct !== null && topUsedPct >= 100) || (hasTopRatio && (rec.remaining_ratio as number) <= 0);
  const ds: DataSource =
    rec.data_source === 'exact' || rec.data_source === 'estimated' || rec.data_source === 'unavailable'
      ? rec.data_source
      : rec.stale === true ? 'estimated' : 'exact';

  if (ds === 'unavailable' || (rec.valid === false && !buckets.length && !topExhausted && topUsedPct === null && rec.stale !== true)) {
    return { vendor, remainingRatio: 0, resetAt, ...meta, dataSource: 'unavailable' };
  }
  const effBuckets =
    topExhausted && buckets.length === 1 && buckets[0] && buckets[0].remainingRatio > 0
      ? [{ ...buckets[0], remainingRatio: 0, exhausted: true, resetAt: buckets[0].resetAt ?? resetAt }]
      : buckets;
  const derivedReset = resetAt ?? effBuckets.find((b) => b.resetAt !== null)?.resetAt ?? null;

  if (topExhausted || (hasTopRatio && (rec.remaining_ratio as number) >= 0) || topUsedPct !== null) {
    const ratio = topExhausted ? 0 : hasTopRatio ? clampRatio(rec.remaining_ratio as number) : clampRatio((100 - (topUsedPct ?? 100)) / 100);
    const exhausted = topExhausted || ratio <= 0;
    return {
      vendor, remainingRatio: exhausted ? 0 : ratio, resetAt: derivedReset,
      ...(exhausted ? { exhausted: true } : {}),
      ...(effBuckets.length > 0 ? { buckets: effBuckets } : {}),
      ...meta, dataSource: ds,
    };
  }
  if (effBuckets.length > 0) {
    const minRatio = Math.min(...effBuckets.map((b) => b.remainingRatio));
    const exhausted = minRatio <= 0 || effBuckets.every((b) => b.exhausted === true);
    return { vendor, remainingRatio: exhausted ? 0 : minRatio, resetAt: derivedReset, ...(exhausted ? { exhausted: true } : {}), buckets: effBuckets, ...meta, dataSource: ds };
  }
  if (rec.valid === true) {
    const limit = asFinite(rec.limit_usd, 0);
    if (limit > 0) {
      const rem = typeof rec.remaining_usd === 'number' && Number.isFinite(rec.remaining_usd)
        ? rec.remaining_usd : Math.max(0, limit - asFinite(rec.used_usd, 0));
      return { vendor, remainingRatio: clampRatio(rem / limit), resetAt, ...meta, dataSource: ds };
    }
    return { vendor, remainingRatio: 0, resetAt, ...meta, dataSource: 'unavailable' };
  }
  return rec.valid === false ? { vendor, remainingRatio: 0, resetAt, ...meta, dataSource: 'unavailable' } : null;
}

export function buildQuotaSnapshotBuckets(parsed: QuotaInfo): RawQuotaRecord[] {
  const src = parsed.buckets?.length
    ? parsed.buckets
    : parsed.exhausted || parsed.remainingRatio >= 0
      ? [{ group: parsed.vendor === 'codex' ? 'Codex' : parsed.vendor === 'agy' ? 'Antigravity' : parsed.vendor, window: '周期', remainingRatio: parsed.exhausted ? 0 : parsed.remainingRatio, resetAt: parsed.resetAt, exhausted: parsed.exhausted }]
      : [];
  return src.map((b) => ({
    bucket: `${b.group} · ${b.window}`, group: b.group, window: b.window,
    remaining_ratio: b.exhausted ? 0 : b.remainingRatio,
    used: b.exhausted ? 100 : Math.round((1 - b.remainingRatio) * 1000) / 10,
    limit: 100,
    ...(b.exhausted ? { exhausted: true } : {}),
    ...(parsed.plan ? { plan: parsed.plan } : {}),
    ...(b.resetAt !== null ? { resetAt: new Date(b.resetAt).toISOString(), reset_ms: b.resetAt } : {}),
  }));
}

export function extractBudgetLimit(b: RawQuotaRecord | null | undefined, fallback: number): number {
  if (!b) return fallback;
  return Math.max(
    asFinite(b.daily_limit_usd ?? b.dailyLimitUsd),
    asFinite(b.project_limit_usd ?? b.projectLimitUsd),
    asFinite(b.block_usd),
    asFinite(b.warn_usd),
  );
}

export function aggregateVendorUsage(
  turns: readonly RawQuotaRecord[],
  byVendor?: readonly RawQuotaRecord[],
): Map<VendorId, VendorUsageSummary> {
  const out = new Map<VendorId, VendorUsageSummary>();
  if (Array.isArray(byVendor)) {
    for (const row of byVendor) {
      if (!isVendorId(row.vendor)) continue;
      const toks = Math.max(0, asFinite(row.total_tokens) || asFinite(row.input_tokens) + asFinite(row.output_tokens));
      const tCnt = Math.max(0, asFinite(row.turns));
      const cost = Math.max(0, asFinite(row.cost_usd));
      const hitPct =
        asFinite(row.cache_hit_pct, -1) > 0 ? Math.round(asFinite(row.cache_hit_pct))
        : asFinite(row.cache_hit_ratio, -1) > 0 ? Math.round(asFinite(row.cache_hit_ratio) * 100) : null;
      out.set(row.vendor, { todayTokens: toks, totalTokens: toks, todayTurns: tCnt, totalTurns: tCnt, cacheHitPct: hitPct, todayCostUsd: cost, totalCostUsd: cost });
    }
    return out;
  }
  const dayStart = new Date();
  dayStart.setHours(0, 0, 0, 0);
  const dayMs = dayStart.getTime();
  const hitAcc = new Map<VendorId, { sum: number; cnt: number }>();
  for (const row of turns) {
    if (!isVendorId(row.vendor)) continue;
    let cur = out.get(row.vendor);
    if (!cur) {
      cur = { todayTokens: 0, totalTokens: 0, todayTurns: 0, totalTurns: 0, cacheHitPct: null, todayCostUsd: 0, totalCostUsd: 0 };
      out.set(row.vendor, cur);
    }
    const toks = Math.max(0, asFinite(row.input_tokens ?? row.inputTokens)) + Math.max(0, asFinite(row.output_tokens ?? row.outputTokens));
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
      const h = hitAcc.get(row.vendor) ?? { sum: 0, cnt: 0 };
      h.sum += hitRate;
      h.cnt += 1;
      hitAcc.set(row.vendor, h);
    }
  }
  for (const [vendor, h] of hitAcc) {
    const cur = out.get(vendor);
    if (cur && h.cnt > 0) cur.cacheHitPct = Math.round((h.sum / h.cnt) * 100);
  }
  return out;
}

import { formatCompactTokens } from '../../lib/format';
import type { BudgetPolicy, EnvConflictItem, ProviderAccount, UsageRecord } from '../../stores/acct_usage.svelte';

export { formatCompactTokens };

export type UsageRangeKey = '1d' | '7d' | '30d';
export type BudgetScopeType = 'daily_global' | 'proj' | 'task';

export interface UsageTurnRow {
  turn_id: number;
  proj_id: number;
  bot_id: number;
  vendor: string;
  model: string;
  input_tokens: number;
  output_tokens: number;
  cache_read_tokens?: number;
  cache_creation_tokens?: number;
  reasoning_tokens?: number;
  cost_usd: number;
  first_token_ms?: number;
  gen_duration_ms?: number;
  output_tps?: number;
  cache_hit_rate?: number;
  data_source?: string;
  created_ms?: number;
}

export interface BudgetRow {
  scope_type: BudgetScopeType;
  scope_id: number;
  warn_usd: number;
  block_usd: number;
  warn_tokens: number;
  enabled: boolean;
}

export interface EnvConflictRow { name: string; source: string; suggestion: string; }

export interface ProviderRow {
  id: number;
  vendor: string;
  name: string;
  auth_kind?: string;
  base_url?: string;
  default_model?: string;
  has_secret?: boolean;
  is_active: boolean;
  updated_ms?: number;
}

export interface VendorBreakdown {
  vendor: string;
  turns: number;
  inputTokens: number;
  cacheReadTokens: number;
  outputTokens: number;
  costUsd: number;
  cacheCreationTokens?: number;
  reasoningTokens?: number;
}

export interface TokenBreakdownLike {
  inputTokens?: number;
  outputTokens?: number;
  cacheReadTokens?: number;
  cacheCreationTokens?: number;
  reasoningTokens?: number;
}

export interface UsageDailyBucket {
  date: string;
  turns: number;
  inputTokens: number;
  outputTokens: number;
  cacheReadTokens: number;
  cacheCreationTokens: number;
  reasoningTokens: number;
  costUsd: number;
}

export interface UsageSummarySnapshot {
  totalTurns: number;
  inputTokens: number;
  cacheReadTokens: number;
  outputTokens: number;
  cacheCreationTokens: number;
  reasoningTokens: number;
  costUsd: number;
}

export interface NormalizedUsageQuery {
  turns: UsageTurnRow[];
  summary: UsageSummarySnapshot;
  dailyBuckets: UsageDailyBucket[];
  byVendor: VendorBreakdown[];
  hasAuthoritativeSummary: boolean;
  hasAuthoritativeDaily: boolean;
  hasAuthoritativeVendor: boolean;
}

export interface DailyChartBar {
  key: string;
  date: string;
  label: string;
  tokens: number;
  totalTokens: number;
  inputTokens: number;
  outputTokens: number;
  cacheReadTokens: number;
  turns: number;
  costUsd: number;
  pct: number;
}

function nonNegNum(val: unknown): number {
  const n = Number(val ?? 0);
  return Number.isFinite(n) && n > 0 ? n : 0;
}

function readCacheCreationTokens(rec: Record<string, unknown>): number {
  return nonNegNum(
    rec.cache_creation_tokens ?? rec.cache_write_tokens ?? rec.cache_create_tokens ?? rec.cacheCreationTokens ?? 0,
  );
}

export function computeTotalTokens(v: TokenBreakdownLike): number {
  return (
    nonNegNum(v.inputTokens) +
    nonNegNum(v.outputTokens) +
    nonNegNum(v.cacheReadTokens) +
    nonNegNum(v.cacheCreationTokens) +
    nonNegNum(v.reasoningTokens)
  );
}

export function computeUsageSinceMsForRange(range: UsageRangeKey, now: Date = new Date()): number {
  const backDays = range === '1d' ? 0 : range === '7d' ? 6 : 29;
  return new Date(now.getFullYear(), now.getMonth(), now.getDate() - backDays).getTime();
}

export function getLocalTzOffsetMin(now: Date = new Date()): number {
  return Math.max(-840, Math.min(840, -now.getTimezoneOffset()));
}

function formatLocalIsoDate(d: Date): string {
  return `${d.getFullYear()}-${String(d.getMonth() + 1).padStart(2, '0')}-${String(d.getDate()).padStart(2, '0')}`;
}

export function normalizeUsageTurns(raw: unknown): UsageTurnRow[] {
  if (!raw || typeof raw !== 'object') return [];
  const obj = raw as { turns?: unknown[]; items?: unknown[] };
  const list = Array.isArray(obj.turns) ? obj.turns : Array.isArray(obj.items) ? obj.items : [];
  return list.map((entry, idx) => {
    const r = (entry ?? {}) as Partial<UsageTurnRow & UsageRecord> & Record<string, unknown>;
    const parsedDate = typeof r.date === 'string' && r.date ? Date.parse(r.date) : Number.NaN;
    const createdMs = typeof r.created_ms === 'number' ? r.created_ms : Number.isFinite(parsedDate) ? parsedDate : undefined;
    const cacheCreate = readCacheCreationTokens(r);
    const reasoning = nonNegNum(r.reasoning_tokens ?? r.reasoningTokens ?? 0);
    return {
      turn_id: typeof r.turn_id === 'number' ? r.turn_id : idx + 1,
      proj_id: typeof r.proj_id === 'number' ? r.proj_id : 0,
      bot_id: typeof r.bot_id === 'number' ? r.bot_id : 0,
      vendor: String(r.vendor ?? 'unknown'),
      model: String(r.model ?? ''),
      input_tokens: Number(r.input_tokens ?? r.inputTokens ?? 0) || 0,
      output_tokens: Number(r.output_tokens ?? r.outputTokens ?? 0) || 0,
      cache_read_tokens: Number(r.cache_read_tokens ?? r.cacheReadTokens ?? 0) || 0,
      ...(typeof r.cache_creation_tokens === 'number'
        ? { cache_creation_tokens: r.cache_creation_tokens }
        : cacheCreate > 0 ? { cache_creation_tokens: cacheCreate } : {}),
      ...(reasoning > 0 ? { reasoning_tokens: reasoning } : {}),
      cost_usd: Number(r.cost_usd ?? r.costUsd ?? 0) || 0,
      ...(typeof r.first_token_ms === 'number' ? { first_token_ms: r.first_token_ms } : {}),
      ...(typeof r.gen_duration_ms === 'number' ? { gen_duration_ms: r.gen_duration_ms } : {}),
      ...(typeof r.output_tps === 'number' ? { output_tps: r.output_tps } : {}),
      ...(typeof r.cache_hit_rate === 'number' ? { cache_hit_rate: r.cache_hit_rate } : {}),
      ...(typeof r.data_source === 'string' ? { data_source: r.data_source } : {}),
      created_ms: createdMs,
    };
  });
}

function normalizeBudgetScope(rawScope: unknown, fallback: BudgetScopeType): BudgetScopeType {
  const s = String(rawScope ?? fallback).trim().toLowerCase();
  if (s === 'proj' || s === 'project') return 'proj';
  if (s === 'task') return 'task';
  if (s === 'global' || s === 'daily_global') return 'daily_global';
  return fallback;
}

export function normalizeBudgets(raw: unknown, fallbackScope: BudgetScopeType = 'daily_global'): BudgetRow[] {
  if (!raw || typeof raw !== 'object') return [];
  const obj = raw as {
    budgets?: Array<Record<string, unknown>>;
    scope_type?: string; scope_id?: number; warn_usd?: number;
    block_usd?: number; warn_tokens?: number; enabled?: boolean;
  } & Partial<BudgetPolicy>;
  if (Array.isArray(obj.budgets)) {
    return obj.budgets.map((entry) => ({
      scope_type: normalizeBudgetScope(entry?.scope_type, fallbackScope),
      scope_id: Number(entry?.scope_id ?? 0) || 0,
      warn_usd: Number(entry?.warn_usd ?? 0) || 0,
      block_usd: Number(entry?.block_usd ?? 0) || 0,
      warn_tokens: Number(entry?.warn_tokens ?? 0) || 0,
      enabled: Boolean(entry?.enabled),
    }));
  }
  const warnUsd = Number(obj.warn_usd ?? 0) || 0;
  const blockUsd = Number(obj.block_usd ?? obj.dailyLimitUsd ?? 0) || 0;
  const warnTokens = Number(obj.warn_tokens ?? 0) || 0;
  const enabled = Boolean(obj.enabled ?? obj.blockOnExceed);
  if (!enabled && warnUsd <= 0 && blockUsd <= 0 && warnTokens <= 0) return [];
  return [{
    scope_type: normalizeBudgetScope(obj.scope_type, fallbackScope),
    scope_id: Number(obj.scope_id ?? 0) || 0,
    warn_usd: warnUsd, block_usd: blockUsd, warn_tokens: warnTokens, enabled,
  }];
}

export function filterTurnsByRange(
  turns: readonly UsageTurnRow[],
  range: UsageRangeKey,
  nowMs = Date.now(),
): UsageTurnRow[] {
  const cutoff = computeUsageSinceMsForRange(range, new Date(nowMs));
  return turns.filter((t) => (typeof t.created_ms !== 'number' || t.created_ms <= 0 ? true : t.created_ms >= cutoff));
}

export function summarizeUsage(turns: readonly UsageTurnRow[]): {
  totalTurns: number;
  inputTokens: number;
  cacheReadTokens: number;
  outputTokens: number;
  costUsd: number;
  cacheCreationTokens?: number;
  reasoningTokens?: number;
  byVendor: VendorBreakdown[];
} {
  let inputTokens = 0, cacheReadTokens = 0, outputTokens = 0;
  let cacheCreationTokens = 0, reasoningTokens = 0, costUsd = 0;
  const map = new Map<string, VendorBreakdown>();

  for (const row of turns) {
    const inp = nonNegNum(row.input_tokens);
    const cacheRead = nonNegNum(row.cache_read_tokens);
    const out = nonNegNum(row.output_tokens);
    const cacheCreate = nonNegNum(row.cache_creation_tokens);
    const reasoning = nonNegNum(row.reasoning_tokens);
    const cost = nonNegNum(row.cost_usd);
    inputTokens += inp; cacheReadTokens += cacheRead; outputTokens += out;
    cacheCreationTokens += cacheCreate; reasoningTokens += reasoning; costUsd += cost;
    const key = row.vendor || 'unknown';
    const cur = map.get(key) ?? {
      vendor: key, turns: 0, inputTokens: 0, cacheReadTokens: 0, outputTokens: 0, costUsd: 0,
    };
    cur.turns += 1; cur.inputTokens += inp; cur.cacheReadTokens += cacheRead;
    cur.outputTokens += out; cur.costUsd += cost;
    if (cacheCreate > 0) cur.cacheCreationTokens = (cur.cacheCreationTokens ?? 0) + cacheCreate;
    if (reasoning > 0) cur.reasoningTokens = (cur.reasoningTokens ?? 0) + reasoning;
    map.set(key, cur);
  }

  return {
    totalTurns: turns.length, inputTokens, cacheReadTokens, outputTokens, costUsd,
    ...(cacheCreationTokens > 0 ? { cacheCreationTokens } : {}),
    ...(reasoningTokens > 0 ? { reasoningTokens } : {}),
    byVendor: Array.from(map.values()).sort((a, b) => b.costUsd - a.costUsd),
  };
}

export function normalizeUsageQueryResponse(raw: unknown): NormalizedUsageQuery {
  const turns = normalizeUsageTurns(raw);
  const obj = raw && typeof raw === 'object' && !Array.isArray(raw) ? (raw as Record<string, unknown>) : null;
  const rawSummary = obj && obj.summary && typeof obj.summary === 'object' && !Array.isArray(obj.summary)
    ? (obj.summary as Record<string, unknown>) : null;
  const hasTopLevelAgg = Boolean(
    obj && ('row_count' in obj || 'input_tokens' in obj || 'output_tokens' in obj || 'cost_usd' in obj),
  );
  const hasAuthoritativeSummary = rawSummary !== null || hasTopLevelAgg;
  const fallback = hasAuthoritativeSummary ? null : summarizeUsage(turns);
  const sumSrc = rawSummary ?? obj ?? {};
  const summary: UsageSummarySnapshot = hasAuthoritativeSummary
    ? {
        totalTurns: nonNegNum(sumSrc.row_count ?? sumSrc.turns ?? sumSrc.total_turns ?? 0),
        inputTokens: nonNegNum(sumSrc.input_tokens ?? sumSrc.inputTokens),
        cacheReadTokens: nonNegNum(sumSrc.cache_read_tokens ?? sumSrc.cacheReadTokens),
        outputTokens: nonNegNum(sumSrc.output_tokens ?? sumSrc.outputTokens),
        cacheCreationTokens: readCacheCreationTokens(sumSrc),
        reasoningTokens: nonNegNum(sumSrc.reasoning_tokens ?? sumSrc.reasoningTokens),
        costUsd: nonNegNum(sumSrc.cost_usd ?? sumSrc.costUsd),
      }
    : {
        totalTurns: fallback!.totalTurns, inputTokens: fallback!.inputTokens,
        cacheReadTokens: fallback!.cacheReadTokens, outputTokens: fallback!.outputTokens,
        cacheCreationTokens: fallback!.cacheCreationTokens ?? 0,
        reasoningTokens: fallback!.reasoningTokens ?? 0, costUsd: fallback!.costUsd,
      };

  const hasAuthoritativeDaily = Boolean(obj && Array.isArray(obj.daily_buckets));
  const dailyBuckets: UsageDailyBucket[] = hasAuthoritativeDaily
    ? (obj!.daily_buckets as unknown[]).map((entry) => {
        const r = (entry && typeof entry === 'object' ? entry : {}) as Record<string, unknown>;
        return {
          date: String(r.date ?? '').trim(),
          turns: nonNegNum(r.turns ?? r.row_count),
          inputTokens: nonNegNum(r.input_tokens ?? r.inputTokens),
          outputTokens: nonNegNum(r.output_tokens ?? r.outputTokens),
          cacheReadTokens: nonNegNum(r.cache_read_tokens ?? r.cacheReadTokens),
          cacheCreationTokens: readCacheCreationTokens(r),
          reasoningTokens: nonNegNum(r.reasoning_tokens ?? r.reasoningTokens),
          costUsd: nonNegNum(r.cost_usd ?? r.costUsd),
        };
      }).filter((b) => b.date.length > 0)
    : [];

  const hasAuthoritativeVendor = Boolean(obj && Array.isArray(obj.by_vendor));
  const byVendor: VendorBreakdown[] = hasAuthoritativeVendor
    ? (obj!.by_vendor as unknown[]).map((entry) => {
        const r = (entry && typeof entry === 'object' ? entry : {}) as Record<string, unknown>;
        const cacheCreate = readCacheCreationTokens(r);
        const reasoning = nonNegNum(r.reasoning_tokens ?? r.reasoningTokens);
        return {
          vendor: String(r.vendor ?? 'unknown'),
          turns: nonNegNum(r.turns ?? r.row_count),
          inputTokens: nonNegNum(r.input_tokens ?? r.inputTokens),
          cacheReadTokens: nonNegNum(r.cache_read_tokens ?? r.cacheReadTokens),
          outputTokens: nonNegNum(r.output_tokens ?? r.outputTokens),
          costUsd: nonNegNum(r.cost_usd ?? r.costUsd),
          ...(cacheCreate > 0 ? { cacheCreationTokens: cacheCreate } : {}),
          ...(reasoning > 0 ? { reasoningTokens: reasoning } : {}),
        };
      })
    : hasAuthoritativeSummary && summary.totalTurns === 0
      ? []
      : (fallback ?? summarizeUsage(turns)).byVendor;

  return { turns, summary, dailyBuckets, byVendor, hasAuthoritativeSummary, hasAuthoritativeDaily, hasAuthoritativeVendor };
}

export function buildDailyChartBars(
  range: UsageRangeKey,
  dailyBuckets: readonly UsageDailyBucket[] | null | undefined,
  turns: readonly UsageTurnRow[],
  now: Date = new Date(),
): DailyChartBar[] {
  const dayCount = range === '1d' ? 1 : range === '7d' ? 7 : 30;
  const days: Array<{
    key: string;
    date: string;
    label: string;
    tokens: number;
    totalTokens: number;
    inputTokens: number;
    outputTokens: number;
    cacheReadTokens: number;
    turns: number;
    costUsd: number;
  }> = [];
  for (let i = dayCount - 1; i >= 0; i -= 1) {
    const d = new Date(now.getFullYear(), now.getMonth(), now.getDate() - i);
    const iso = formatLocalIsoDate(d);
    days.push({
      key: iso,
      date: iso,
      label: `${d.getMonth() + 1}/${d.getDate()}`,
      tokens: 0,
      totalTokens: 0,
      inputTokens: 0,
      outputTokens: 0,
      cacheReadTokens: 0,
      turns: 0,
      costUsd: 0,
    });
  }
  const map = new Map(days.map((d) => [d.key, d]));
  if (Array.isArray(dailyBuckets)) {
    for (const b of dailyBuckets) {
      const slot = map.get(b.date);
      if (!slot) continue;
      const tot = computeTotalTokens(b);
      slot.tokens += tot;
      slot.totalTokens += tot;
      slot.inputTokens += nonNegNum(b.inputTokens);
      slot.outputTokens += nonNegNum(b.outputTokens);
      slot.cacheReadTokens += nonNegNum(b.cacheReadTokens);
      slot.turns += nonNegNum(b.turns);
      slot.costUsd += nonNegNum(b.costUsd);
    }
  } else {
    for (const row of turns) {
      const slot = map.get(formatLocalIsoDate(new Date(row.created_ms ?? now.getTime())));
      if (!slot) continue;
      const tot = computeTotalTokens({
        inputTokens: row.input_tokens, outputTokens: row.output_tokens,
        cacheReadTokens: row.cache_read_tokens, cacheCreationTokens: row.cache_creation_tokens,
        reasoningTokens: row.reasoning_tokens,
      });
      slot.tokens += tot;
      slot.totalTokens += tot;
      slot.inputTokens += nonNegNum(row.input_tokens);
      slot.outputTokens += nonNegNum(row.output_tokens);
      slot.cacheReadTokens += nonNegNum(row.cache_read_tokens);
      slot.turns += 1;
      slot.costUsd += nonNegNum(row.cost_usd);
    }
  }
  const maxVal = Math.max(1, ...days.map((d) => d.tokens));
  return days.map((d) => ({
    ...d,
    pct: Math.max(d.tokens > 0 ? 12 : 4, Math.round((d.tokens / maxVal) * 100)),
  }));
}

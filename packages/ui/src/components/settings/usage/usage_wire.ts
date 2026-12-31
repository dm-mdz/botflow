import { formatCompactTokens } from '../../../lib/format';
import type { BudgetPolicy, UsageRecord } from '../../../bindings/acct_usage.svelte';

export { formatCompactTokens };

export type UsageRangeKey = '1d' | '7d' | '30d';
export type BudgetScopeType = 'daily_global' | 'proj' | 'task';
export type UsageDestinationDim = 'vendor' | 'project' | 'bot' | 'model';
export interface UsageTurnRow {
  turn_id: number; proj_id: number; bot_id: number; vendor: string; model: string; input_tokens: number;
  output_tokens: number; cache_read_tokens?: number; cache_creation_tokens?: number; reasoning_tokens?: number;
  cost_usd: number; created_ms?: number;
}
export interface BudgetRow { scope_type: BudgetScopeType; scope_id: number; warn_usd: number; block_usd: number; warn_tokens: number; enabled: boolean; }
export interface TokenBreakdownLike { inputTokens?: number; outputTokens?: number; cacheReadTokens?: number; cacheCreationTokens?: number; reasoningTokens?: number; }
export interface UsageBucketMetrics {
  turns: number; inputTokens: number; cacheReadTokens: number; outputTokens: number; costUsd: number;
  cacheCreationTokens?: number; reasoningTokens?: number; totalTokens?: number; cacheHitPct?: number; pct?: number;
}
export interface VendorBreakdown extends UsageBucketMetrics { vendor: string; }
export interface UsageModelBucket extends UsageBucketMetrics { model: string; vendor: string; }
export interface UsageProjectBucket extends UsageBucketMetrics { projId: number; }
export interface UsageBotBucket extends UsageBucketMetrics { botId: number; }
export interface UsageDailyBucket extends UsageBucketMetrics { date: string; cacheCreationTokens: number; reasoningTokens: number; }
export interface UsageSummarySnapshot extends Omit<UsageBucketMetrics, 'turns' | 'pct'> {
  totalTurns: number; cacheCreationTokens: number; reasoningTokens: number;
  totalTokens: number; effectiveBilledTokens: number; cacheHitPct: number;
}
export interface DailyChartBar extends Pick<UsageBucketMetrics, 'turns' | 'inputTokens' | 'outputTokens' | 'cacheReadTokens' | 'costUsd' | 'cacheHitPct'> {
  key: string; date: string; label: string; tokens: number; totalTokens: number; pct: number;
}
export interface HourlyChartBar extends DailyChartBar { hour: number; cacheHitPct: number; }
export interface DestinationRankItem {
  id: string; label: string; totalTokens: number; compactTokens: string; exactTokens: string;
  pct: number; turns: number; cacheHitPct: number; costUsd: number;
}
export interface PeriodDeltaResult { currentTokens: number; prevTokens: number; deltaPct: number | null; }
export interface BudgetProgressView {
  enabled: boolean; limitUsd: number; warnUsd: number; warnTokens: number; todayCostUsd: number;
  todayTotalTokens: number; ratioPct: number; tone: 'disabled' | 'normal' | 'warn' | 'block';
}
export interface NormalizedUsageQuery {
  turns: UsageTurnRow[]; summary: UsageSummarySnapshot; dailyBuckets: UsageDailyBucket[];
  hourlyBuckets: HourlyChartBar[]; byVendor: VendorBreakdown[]; byModel: UsageModelBucket[];
  byProject: UsageProjectBucket[]; byBot: UsageBotBucket[];
  hasAuthoritativeSummary: boolean; hasAuthoritativeDaily: boolean; hasAuthoritativeHourly: boolean;
  hasAuthoritativeVendor: boolean; hasAuthoritativeModel: boolean; hasAuthoritativeProject: boolean; hasAuthoritativeBot: boolean;
}

type Rec = Record<string, unknown>;
const asRec = (v: unknown): Rec => (v && typeof v === 'object' && !Array.isArray(v) ? (v as Rec) : {});
const nonNeg = (v: unknown): number => (Number.isFinite(Number(v)) && Number(v) > 0 ? Number(v) : 0);
const readCacheCreate = (r: Rec): number => nonNeg(r.cache_creation_tokens ?? r.cache_write_tokens ?? r.cache_create_tokens ?? r.cacheCreationTokens);
const formatIsoDate = (d: Date): string => `${d.getFullYear()}-${String(d.getMonth() + 1).padStart(2, '0')}-${String(d.getDate()).padStart(2, '0')}`;
const dayShift = (now: Date, back: number): Date => new Date(now.getFullYear(), now.getMonth(), now.getDate() - back);
const rangeSpan = (r: UsageRangeKey): number => (r === '1d' ? 1 : r === '7d' ? 7 : 30);
const mapArr = <T>(v: unknown, fn: (e: unknown, i: number) => T): T[] => (Array.isArray(v) ? v.map(fn) : []);

export const computeTotalTokens = (v: TokenBreakdownLike & { totalTokens?: number }): number =>
  typeof v.totalTokens === 'number' && Number.isFinite(v.totalTokens) && v.totalTokens >= 0
    ? v.totalTokens
    : nonNeg(v.inputTokens) + nonNeg(v.outputTokens) + nonNeg(v.cacheReadTokens) + nonNeg(v.cacheCreationTokens) + nonNeg(v.reasoningTokens);
export function computeCacheHitPct(v: TokenBreakdownLike & { cacheHitPct?: number }): number {
  if (typeof v.cacheHitPct === 'number' && Number.isFinite(v.cacheHitPct) && v.cacheHitPct >= 0) return v.cacheHitPct;
  const denom = nonNeg(v.inputTokens) + nonNeg(v.cacheReadTokens) + nonNeg(v.cacheCreationTokens);
  return denom > 0 ? (nonNeg(v.cacheReadTokens) / denom) * 100 : 0;
}
export const computeUsageSinceMsForRange = (range: UsageRangeKey, now: Date = new Date()): number => dayShift(now, rangeSpan(range) - 1).getTime();
export const computePrevPeriodSinceMs = (range: UsageRangeKey, now: Date = new Date()): number => dayShift(now, rangeSpan(range) * 2 - 1).getTime();
export const getLocalTzOffsetMin = (now: Date = new Date()): number => Math.max(-840, Math.min(840, -now.getTimezoneOffset()));

export function computePeriodDelta(dailyBuckets: readonly UsageDailyBucket[], range: UsageRangeKey, now: Date = new Date()): PeriodDeltaResult {
  const span = rangeSpan(range);
  const curDates = new Set(Array.from({ length: span }, (_, i) => formatIsoDate(dayShift(now, i))));
  const prevDates = new Set(Array.from({ length: span }, (_, i) => formatIsoDate(dayShift(now, span + i))));
  const currentTokens = dailyBuckets.reduce((s, b) => (curDates.has(b.date) ? s + computeTotalTokens(b) : s), 0);
  const prevTokens = dailyBuckets.reduce((s, b) => (prevDates.has(b.date) ? s + computeTotalTokens(b) : s), 0);
  return { currentTokens, prevTokens, deltaPct: prevTokens > 0 ? ((currentTokens - prevTokens) / prevTokens) * 100 : null };
}
export function buildBudgetProgress(todayCostUsd: number, todayTotalTokens: number, budgets: readonly BudgetRow[], scopeType: BudgetScopeType, projId: number): BudgetProgressView {
  const pid = scopeType === 'proj' ? Math.max(0, projId) : 0;
  const hit = budgets.find((b) => b.scope_type === scopeType && b.scope_id === pid) ?? budgets.find((b) => b.scope_type === 'daily_global' && b.enabled);
  const cost = nonNeg(todayCostUsd), tokens = nonNeg(todayTotalTokens);
  if (!hit || !hit.enabled) return { enabled: false, limitUsd: 0, warnUsd: 0, warnTokens: 0, todayCostUsd: cost, todayTotalTokens: tokens, ratioPct: 0, tone: 'disabled' };
  const limitUsd = hit.block_usd > 0 ? hit.block_usd : hit.warn_usd;
  const ratioPct = Math.min(999, Math.round(limitUsd > 0 ? (cost / limitUsd) * 100 : hit.warn_tokens > 0 ? (tokens / hit.warn_tokens) * 100 : 0));
  const tone: BudgetProgressView['tone'] = (hit.block_usd > 0 && cost >= hit.block_usd) || ratioPct >= 100 ? 'block'
    : (hit.warn_usd > 0 && cost >= hit.warn_usd) || (hit.warn_tokens > 0 && tokens >= hit.warn_tokens) || ratioPct >= 75 ? 'warn' : 'normal';
  return { enabled: true, limitUsd, warnUsd: hit.warn_usd, warnTokens: hit.warn_tokens, todayCostUsd: cost, todayTotalTokens: tokens, ratioPct, tone };
}
export function normalizeUsageTurns(raw: unknown): UsageTurnRow[] {
  const obj = asRec(raw);
  return mapArr(Array.isArray(obj.turns) ? obj.turns : obj.items, (entry, idx) => {
    const r = asRec(entry) as Partial<UsageTurnRow & UsageRecord> & Rec;
    const parsedDate = typeof r.date === 'string' && r.date ? Date.parse(r.date) : Number.NaN;
    const cc = readCacheCreate(r), rs = nonNeg(r.reasoning_tokens ?? r.reasoningTokens);
    return {
      turn_id: typeof r.turn_id === 'number' ? r.turn_id : idx + 1, proj_id: typeof r.proj_id === 'number' ? r.proj_id : 0,
      bot_id: typeof r.bot_id === 'number' ? r.bot_id : 0, vendor: String(r.vendor ?? 'unknown'), model: String(r.model ?? ''),
      input_tokens: Number(r.input_tokens ?? r.inputTokens ?? 0) || 0, output_tokens: Number(r.output_tokens ?? r.outputTokens ?? 0) || 0,
      cache_read_tokens: Number(r.cache_read_tokens ?? r.cacheReadTokens ?? 0) || 0,
      ...(typeof r.cache_creation_tokens === 'number' ? { cache_creation_tokens: r.cache_creation_tokens } : cc > 0 ? { cache_creation_tokens: cc } : {}),
      ...(rs > 0 ? { reasoning_tokens: rs } : {}), cost_usd: Number(r.cost_usd ?? r.costUsd ?? 0) || 0,
      created_ms: typeof r.created_ms === 'number' ? r.created_ms : Number.isFinite(parsedDate) ? parsedDate : undefined,
    };
  });
}
export function normalizeBudgets(raw: unknown, fallbackScope: BudgetScopeType = 'daily_global'): BudgetRow[] {
  const obj = asRec(raw) as { budgets?: Rec[] } & Rec & Partial<BudgetPolicy>;
  const toScope = (v: unknown): BudgetScopeType => {
    const s = String(v ?? fallbackScope).trim().toLowerCase();
    return s === 'proj' || s === 'project' ? 'proj' : s === 'task' ? 'task' : s === 'global' || s === 'daily_global' ? 'daily_global' : fallbackScope;
  };
  const toRow = (e: Rec): BudgetRow => ({
    scope_type: toScope(e.scope_type), scope_id: Number(e.scope_id ?? 0) || 0, warn_usd: Number(e.warn_usd ?? 0) || 0,
    block_usd: Number(e.block_usd ?? e.dailyLimitUsd ?? 0) || 0, warn_tokens: Number(e.warn_tokens ?? 0) || 0, enabled: Boolean(e.enabled ?? e.blockOnExceed),
  });
  if (Array.isArray(obj.budgets)) return obj.budgets.map((e) => toRow(asRec(e)));
  const single = toRow(obj);
  return !single.enabled && single.warn_usd <= 0 && single.block_usd <= 0 && single.warn_tokens <= 0 ? [] : [single];
}
export const filterTurnsByRange = (turns: readonly UsageTurnRow[], range: UsageRangeKey, nowMs = Date.now()): UsageTurnRow[] =>
  turns.filter((t) => typeof t.created_ms !== 'number' || t.created_ms <= 0 || t.created_ms >= computeUsageSinceMsForRange(range, new Date(nowMs)));
export function summarizeUsage(turns: readonly UsageTurnRow[]) {
  const byMap = new Map<string, VendorBreakdown>();
  let tot = { inputTokens: 0, cacheReadTokens: 0, outputTokens: 0, cacheCreationTokens: 0, reasoningTokens: 0, costUsd: 0 };
  for (const row of turns) {
    const inp = nonNeg(row.input_tokens), cr = nonNeg(row.cache_read_tokens), out = nonNeg(row.output_tokens);
    const cc = nonNeg(row.cache_creation_tokens), rs = nonNeg(row.reasoning_tokens), cost = nonNeg(row.cost_usd);
    tot = { inputTokens: tot.inputTokens + inp, cacheReadTokens: tot.cacheReadTokens + cr, outputTokens: tot.outputTokens + out, cacheCreationTokens: tot.cacheCreationTokens + cc, reasoningTokens: tot.reasoningTokens + rs, costUsd: tot.costUsd + cost };
    const key = row.vendor || 'unknown';
    const cur = byMap.get(key) ?? { vendor: key, turns: 0, inputTokens: 0, cacheReadTokens: 0, outputTokens: 0, costUsd: 0 };
    byMap.set(key, {
      ...cur, turns: cur.turns + 1, inputTokens: cur.inputTokens + inp, cacheReadTokens: cur.cacheReadTokens + cr,
      outputTokens: cur.outputTokens + out, costUsd: cur.costUsd + cost,
      ...(cc > 0 ? { cacheCreationTokens: (cur.cacheCreationTokens ?? 0) + cc } : {}),
      ...(rs > 0 ? { reasoningTokens: (cur.reasoningTokens ?? 0) + rs } : {}),
    });
  }
  return {
    totalTurns: turns.length, inputTokens: tot.inputTokens, cacheReadTokens: tot.cacheReadTokens, outputTokens: tot.outputTokens, costUsd: tot.costUsd,
    ...(tot.cacheCreationTokens > 0 ? { cacheCreationTokens: tot.cacheCreationTokens } : {}),
    ...(tot.reasoningTokens > 0 ? { reasoningTokens: tot.reasoningTokens } : {}),
    byVendor: Array.from(byMap.values()).sort((a, b) => b.costUsd - a.costUsd),
  };
}
function parseBucketMetrics(raw: unknown): UsageBucketMetrics {
  const r = asRec(raw), cc = readCacheCreate(r), rs = nonNeg(r.reasoning_tokens ?? r.reasoningTokens);
  const tot = r.total_tokens ?? r.totalTokens, hit = r.cache_hit_pct ?? r.cacheHitPct, pct = r.pct;
  return {
    turns: nonNeg(r.turns ?? r.row_count), inputTokens: nonNeg(r.input_tokens ?? r.inputTokens),
    cacheReadTokens: nonNeg(r.cache_read_tokens ?? r.cacheReadTokens), outputTokens: nonNeg(r.output_tokens ?? r.outputTokens),
    costUsd: nonNeg(r.cost_usd ?? r.costUsd), ...(cc > 0 ? { cacheCreationTokens: cc } : {}), ...(rs > 0 ? { reasoningTokens: rs } : {}),
    ...(typeof tot === 'number' && Number.isFinite(tot) ? { totalTokens: Math.max(0, tot) } : {}),
    ...(typeof hit === 'number' && Number.isFinite(hit) ? { cacheHitPct: Math.max(0, hit) } : {}),
    ...(typeof pct === 'number' && Number.isFinite(pct) ? { pct: Math.max(0, pct) } : {}),
  };
}
export function normalizeUsageQueryResponse(raw: unknown): NormalizedUsageQuery {
  const turns = normalizeUsageTurns(raw), obj = asRec(raw);
  const rawSum = obj.summary && typeof obj.summary === 'object' && !Array.isArray(obj.summary) ? (obj.summary as Rec) : null;
  const hasAuthoritativeSummary = rawSum !== null || 'row_count' in obj || 'input_tokens' in obj || 'output_tokens' in obj || 'cost_usd' in obj;
  const fb = hasAuthoritativeSummary ? null : summarizeUsage(turns), s = rawSum ?? obj;
  const mSum = hasAuthoritativeSummary ? parseBucketMetrics(s) : { turns: fb!.totalTurns, inputTokens: fb!.inputTokens, cacheReadTokens: fb!.cacheReadTokens, outputTokens: fb!.outputTokens, cacheCreationTokens: fb!.cacheCreationTokens, reasoningTokens: fb!.reasoningTokens, costUsd: fb!.costUsd };
  const cc = mSum.cacheCreationTokens ?? 0, rs = mSum.reasoningTokens ?? 0;
  const summary: UsageSummarySnapshot = {
    totalTurns: hasAuthoritativeSummary ? nonNeg(s.row_count ?? s.turns ?? s.total_turns) : fb!.totalTurns,
    inputTokens: mSum.inputTokens, cacheReadTokens: mSum.cacheReadTokens, outputTokens: mSum.outputTokens,
    cacheCreationTokens: cc, reasoningTokens: rs, totalTokens: computeTotalTokens(mSum),
    effectiveBilledTokens: typeof s.effective_billed_tokens === 'number' ? nonNeg(s.effective_billed_tokens) : mSum.inputTokens + mSum.outputTokens + cc + rs,
    cacheHitPct: computeCacheHitPct(mSum), costUsd: mSum.costUsd,
  };
  const hasAuthoritativeDaily = Array.isArray(obj.daily_buckets), hasAuthoritativeHourly = Array.isArray(obj.hourly_buckets);
  const hasAuthoritativeVendor = Array.isArray(obj.by_vendor), hasAuthoritativeModel = Array.isArray(obj.by_model);
  const hasAuthoritativeProject = Array.isArray(obj.by_project), hasAuthoritativeBot = Array.isArray(obj.by_bot);
  const dailyBuckets = mapArr(obj.daily_buckets, (e) => {
    const m = parseBucketMetrics(e);
    return { date: String(asRec(e).date ?? '').trim(), ...m, cacheCreationTokens: m.cacheCreationTokens ?? 0, reasoningTokens: m.reasoningTokens ?? 0 };
  }).filter((b) => b.date.length > 0);
  const hourlyBuckets: HourlyChartBar[] = mapArr(obj.hourly_buckets, (e, idx) => {
    const r = asRec(e), m = parseBucketMetrics(r), hour = Math.max(0, Math.min(23, Math.trunc(Number(r.hour ?? idx) || 0)));
    const hh = String(hour).padStart(2, '0'), day = String(r.date ?? '').trim() || formatIsoDate(new Date()), tot = computeTotalTokens(m);
    return { key: `${day}T${hh}`, hour, label: `${hh}:00`, date: `${day} ${hh}:00`, tokens: tot, totalTokens: tot, inputTokens: m.inputTokens, outputTokens: m.outputTokens, cacheReadTokens: m.cacheReadTokens, cacheHitPct: computeCacheHitPct(m), turns: m.turns, costUsd: m.costUsd, pct: m.pct ?? (tot > 0 ? 12 : 4) };
  });
  const byVendor: VendorBreakdown[] = hasAuthoritativeVendor ? mapArr(obj.by_vendor, (e) => ({ vendor: String(asRec(e).vendor ?? 'unknown'), ...parseBucketMetrics(e) })) : hasAuthoritativeSummary && summary.totalTurns === 0 ? [] : (fb ?? summarizeUsage(turns)).byVendor;
  const byModel: UsageModelBucket[] = mapArr(obj.by_model, (e) => ({ model: String(asRec(e).model ?? 'unknown'), vendor: String(asRec(e).vendor ?? ''), ...parseBucketMetrics(e) }));
  const byProject: UsageProjectBucket[] = mapArr(obj.by_project, (e) => ({ projId: nonNeg(asRec(e).proj_id), ...parseBucketMetrics(e) }));
  const byBot: UsageBotBucket[] = mapArr(obj.by_bot, (e) => ({ botId: nonNeg(asRec(e).bot_id), ...parseBucketMetrics(e) }));
  return { turns, summary, dailyBuckets, hourlyBuckets, byVendor, byModel, byProject, byBot, hasAuthoritativeSummary, hasAuthoritativeDaily, hasAuthoritativeHourly, hasAuthoritativeVendor, hasAuthoritativeModel, hasAuthoritativeProject, hasAuthoritativeBot };
}
export function buildDailyChartBars(range: UsageRangeKey, dailyBuckets: readonly UsageDailyBucket[] | null | undefined, turns: readonly UsageTurnRow[], now: Date = new Date()): DailyChartBar[] {
  const dayCount = rangeSpan(range);
  const map = new Map<string, Omit<DailyChartBar, 'pct'>>(Array.from({ length: dayCount }, (_, i) => {
    const d = dayShift(now, dayCount - 1 - i), iso = formatIsoDate(d);
    return [iso, { key: iso, date: iso, label: `${d.getMonth() + 1}/${d.getDate()}`, tokens: 0, totalTokens: 0, inputTokens: 0, outputTokens: 0, cacheReadTokens: 0, turns: 0, costUsd: 0 }];
  }));
  const src = Array.isArray(dailyBuckets) ? dailyBuckets : turns.map((r) => ({ date: formatIsoDate(new Date(r.created_ms ?? now.getTime())), turns: 1, inputTokens: r.input_tokens, outputTokens: r.output_tokens, cacheReadTokens: r.cache_read_tokens ?? 0, cacheCreationTokens: r.cache_creation_tokens ?? 0, reasoningTokens: r.reasoning_tokens ?? 0, costUsd: r.cost_usd }));
  for (const b of src) {
    const slot = map.get(b.date);
    if (!slot) continue;
    const tot = computeTotalTokens(b);
    map.set(b.date, { ...slot, tokens: slot.tokens + tot, totalTokens: slot.totalTokens + tot, inputTokens: slot.inputTokens + nonNeg(b.inputTokens), outputTokens: slot.outputTokens + nonNeg(b.outputTokens), cacheReadTokens: slot.cacheReadTokens + nonNeg(b.cacheReadTokens), turns: slot.turns + nonNeg(b.turns), costUsd: slot.costUsd + nonNeg(b.costUsd), ...('cacheHitPct' in b && typeof b.cacheHitPct === 'number' ? { cacheHitPct: b.cacheHitPct } : {}) });
  }
  const merged = Array.from(map.values()), maxVal = Math.max(1, ...merged.map((d) => d.tokens));
  return merged.map((d) => ({ ...d, pct: Math.max(d.tokens > 0 ? 12 : 4, Math.round((d.tokens / maxVal) * 100)) }));
}

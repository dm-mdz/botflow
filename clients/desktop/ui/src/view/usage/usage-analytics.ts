import {
  computeTotalTokens,
  formatCompactTokens,
  type BudgetRow,
  type BudgetScopeType,
  type TokenBreakdownLike,
  type UsageDailyBucket,
  type UsageRangeKey,
  type UsageTurnRow,
  type VendorBreakdown,
} from './usage-wire';

export type UsageDestinationDim = 'vendor' | 'project' | 'bot' | 'model';

export interface PeriodDeltaResult {
  currentTokens: number;
  prevTokens: number;
  deltaPct: number | null;
}

export interface HourlyChartBar {
  key: string;
  hour: number;
  label: string;
  date: string;
  tokens: number;
  totalTokens: number;
  inputTokens: number;
  outputTokens: number;
  cacheReadTokens: number;
  cacheHitPct: number;
  turns: number;
  costUsd: number;
  pct: number;
}

export interface DestinationRankItem {
  id: string;
  label: string;
  totalTokens: number;
  compactTokens: string;
  exactTokens: string;
  pct: number;
  turns: number;
  cacheHitPct: number;
  costUsd: number;
}

export interface BudgetProgressView {
  enabled: boolean;
  limitUsd: number;
  warnUsd: number;
  warnTokens: number;
  todayCostUsd: number;
  todayTotalTokens: number;
  ratioPct: number;
  tone: 'disabled' | 'normal' | 'warn' | 'block';
}

function nonNeg(v: unknown): number {
  const n = Number(v ?? 0);
  return Number.isFinite(n) && n > 0 ? n : 0;
}

function formatLocalIsoDate(d: Date): string {
  return `${d.getFullYear()}-${String(d.getMonth() + 1).padStart(2, '0')}-${String(d.getDate()).padStart(2, '0')}`;
}

export function computeCacheHitRate(s: TokenBreakdownLike): number {
  const input = nonNeg(s.inputTokens);
  const cacheRead = nonNeg(s.cacheReadTokens);
  const cacheCreate = nonNeg(s.cacheCreationTokens);
  const denom = input + cacheRead + cacheCreate;
  return denom > 0 ? (cacheRead / denom) * 100 : 0;
}

export function computeEffectiveBilledTokens(s: TokenBreakdownLike): number {
  return (
    nonNeg(s.inputTokens) +
    nonNeg(s.outputTokens) +
    nonNeg(s.cacheCreationTokens) +
    nonNeg(s.reasoningTokens)
  );
}

export function computePrevPeriodSinceMs(range: UsageRangeKey, now: Date = new Date()): number {
  const spanDays = range === '1d' ? 1 : range === '7d' ? 7 : 30;
  return new Date(now.getFullYear(), now.getMonth(), now.getDate() - (spanDays * 2 - 1)).getTime();
}

export function computePeriodDelta(
  dailyBuckets: readonly UsageDailyBucket[],
  range: UsageRangeKey,
  now: Date = new Date(),
): PeriodDeltaResult {
  const spanDays = range === '1d' ? 1 : range === '7d' ? 7 : 30;
  const curDates = new Set<string>();
  const prevDates = new Set<string>();
  for (let i = 0; i < spanDays; i += 1) {
    curDates.add(formatLocalIsoDate(new Date(now.getFullYear(), now.getMonth(), now.getDate() - i)));
    prevDates.add(
      formatLocalIsoDate(new Date(now.getFullYear(), now.getMonth(), now.getDate() - spanDays - i)),
    );
  }
  let currentTokens = 0;
  let prevTokens = 0;
  for (const b of dailyBuckets) {
    const tot = computeTotalTokens(b);
    if (curDates.has(b.date)) currentTokens += tot;
    else if (prevDates.has(b.date)) prevTokens += tot;
  }
  const deltaPct = prevTokens > 0 ? ((currentTokens - prevTokens) / prevTokens) * 100 : null;
  return { currentTokens, prevTokens, deltaPct };
}

export function buildHourlyChartBars(
  turns: readonly UsageTurnRow[],
  now: Date = new Date(),
): HourlyChartBar[] {
  const todayIso = formatLocalIsoDate(now);
  const dayStartMs = new Date(now.getFullYear(), now.getMonth(), now.getDate()).getTime();
  const dayEndMs = dayStartMs + 86_400_000;
  const slots = Array.from({ length: 24 }, (_, hour) => ({
    key: `${todayIso}T${String(hour).padStart(2, '0')}`,
    hour,
    label: `${String(hour).padStart(2, '0')}:00`,
    date: `${todayIso} ${String(hour).padStart(2, '0')}:00`,
    tokens: 0,
    totalTokens: 0,
    inputTokens: 0,
    outputTokens: 0,
    cacheReadTokens: 0,
    cacheCreationTokens: 0,
    turns: 0,
    costUsd: 0,
  }));

  for (const row of turns) {
    const ts = typeof row.created_ms === 'number' && row.created_ms > 0 ? row.created_ms : now.getTime();
    if (ts < dayStartMs || ts >= dayEndMs) continue;
    const h = new Date(ts).getHours();
    const slot = slots[h];
    if (!slot) continue;
    const tot = computeTotalTokens({
      inputTokens: row.input_tokens,
      outputTokens: row.output_tokens,
      cacheReadTokens: row.cache_read_tokens,
      cacheCreationTokens: row.cache_creation_tokens,
      reasoningTokens: row.reasoning_tokens,
    });
    slot.tokens += tot;
    slot.totalTokens += tot;
    slot.inputTokens += nonNeg(row.input_tokens);
    slot.outputTokens += nonNeg(row.output_tokens);
    slot.cacheReadTokens += nonNeg(row.cache_read_tokens);
    slot.cacheCreationTokens += nonNeg(row.cache_creation_tokens);
    slot.turns += 1;
    slot.costUsd += nonNeg(row.cost_usd);
  }

  const maxVal = Math.max(1, ...slots.map((s) => s.tokens));
  return slots.map((s) => ({
    key: s.key,
    hour: s.hour,
    label: s.label,
    date: s.date,
    tokens: s.tokens,
    totalTokens: s.totalTokens,
    inputTokens: s.inputTokens,
    outputTokens: s.outputTokens,
    cacheReadTokens: s.cacheReadTokens,
    cacheHitPct: computeCacheHitRate(s),
    turns: s.turns,
    costUsd: s.costUsd,
    pct: Math.max(s.tokens > 0 ? 12 : 4, Math.round((s.tokens / maxVal) * 100)),
  }));
}

export function buildDestinationRanking(
  dim: UsageDestinationDim,
  opts: {
    byVendor: readonly VendorBreakdown[];
    turns: readonly UsageTurnRow[];
    projectNameById?: ReadonlyMap<number, string>;
    botNameById?: ReadonlyMap<number, string>;
    maxItems?: number;
  },
): DestinationRankItem[] {
  const maxItems = opts.maxItems ?? 10;
  const agg = new Map<
    string,
    {
      id: string;
      label: string;
      inputTokens: number;
      outputTokens: number;
      cacheReadTokens: number;
      cacheCreationTokens: number;
      reasoningTokens: number;
      turns: number;
      costUsd: number;
    }
  >();

  if (dim === 'vendor') {
    for (const v of opts.byVendor) {
      const id = (v.vendor || 'unknown').trim() || 'unknown';
      const cur = agg.get(id) ?? {
        id,
        label: id.toUpperCase(),
        inputTokens: 0,
        outputTokens: 0,
        cacheReadTokens: 0,
        cacheCreationTokens: 0,
        reasoningTokens: 0,
        turns: 0,
        costUsd: 0,
      };
      cur.inputTokens += nonNeg(v.inputTokens);
      cur.outputTokens += nonNeg(v.outputTokens);
      cur.cacheReadTokens += nonNeg(v.cacheReadTokens);
      cur.cacheCreationTokens += nonNeg(v.cacheCreationTokens);
      cur.reasoningTokens += nonNeg(v.reasoningTokens);
      cur.turns += nonNeg(v.turns);
      cur.costUsd += nonNeg(v.costUsd);
      agg.set(id, cur);
    }
  } else {
    for (const row of opts.turns) {
      let id = '';
      let label = '';
      if (dim === 'project') {
        const pid = nonNeg(row.proj_id);
        id = `proj:${pid}`;
        label = opts.projectNameById?.get(pid) ?? (pid > 0 ? `Project #${pid}` : 'Unassigned');
      } else if (dim === 'bot') {
        const bid = nonNeg(row.bot_id);
        id = `bot:${bid}`;
        label = opts.botNameById?.get(bid) ?? (bid > 0 ? `Bot #${bid}` : 'Unknown Bot');
      } else {
        const model = (row.model || '').trim() || 'unknown';
        id = `model:${model}`;
        label = model;
      }
      const cur = agg.get(id) ?? {
        id,
        label,
        inputTokens: 0,
        outputTokens: 0,
        cacheReadTokens: 0,
        cacheCreationTokens: 0,
        reasoningTokens: 0,
        turns: 0,
        costUsd: 0,
      };
      cur.inputTokens += nonNeg(row.input_tokens);
      cur.outputTokens += nonNeg(row.output_tokens);
      cur.cacheReadTokens += nonNeg(row.cache_read_tokens);
      cur.cacheCreationTokens += nonNeg(row.cache_creation_tokens);
      cur.reasoningTokens += nonNeg(row.reasoning_tokens);
      cur.turns += 1;
      cur.costUsd += nonNeg(row.cost_usd);
      agg.set(id, cur);
    }
  }

  const rows = Array.from(agg.values())
    .map((entry) => ({
      ...entry,
      totalTokens: computeTotalTokens(entry),
    }))
    .sort((a, b) => b.totalTokens - a.totalTokens || b.costUsd - a.costUsd);
  const grandTotal = Math.max(
    1,
    rows.reduce((sum, r) => sum + r.totalTokens, 0),
  );
  return rows.slice(0, maxItems).map((r) => ({
    id: r.id,
    label: r.label,
    totalTokens: r.totalTokens,
    compactTokens: formatCompactTokens(r.totalTokens),
    exactTokens: r.totalTokens.toLocaleString(),
    pct: Math.max(r.totalTokens > 0 ? 2 : 0, Math.round((r.totalTokens / grandTotal) * 100)),
    turns: r.turns,
    cacheHitPct: computeCacheHitRate(r),
    costUsd: r.costUsd,
  }));
}

export function buildBudgetProgress(
  todayCostUsd: number,
  todayTotalTokens: number,
  budgets: readonly BudgetRow[],
  scopeType: BudgetScopeType,
  projId: number,
): BudgetProgressView {
  const pid = scopeType === 'proj' ? Math.max(0, projId) : 0;
  const exact = budgets.find((b) => b.scope_type === scopeType && b.scope_id === pid);
  const fallbackGlobal = budgets.find((b) => b.scope_type === 'daily_global' && b.enabled);
  const hit = exact ?? fallbackGlobal;
  if (!hit || !hit.enabled) {
    return {
      enabled: false,
      limitUsd: 0,
      warnUsd: 0,
      warnTokens: 0,
      todayCostUsd: nonNeg(todayCostUsd),
      todayTotalTokens: nonNeg(todayTotalTokens),
      ratioPct: 0,
      tone: 'disabled',
    };
  }
  const limitUsd = hit.block_usd > 0 ? hit.block_usd : hit.warn_usd;
  const cost = nonNeg(todayCostUsd);
  const tokens = nonNeg(todayTotalTokens);
  const usdRatio = limitUsd > 0 ? (cost / limitUsd) * 100 : 0;
  const tokRatio = hit.warn_tokens > 0 ? (tokens / hit.warn_tokens) * 100 : 0;
  const ratioPct = Math.min(999, Math.round(limitUsd > 0 ? usdRatio : tokRatio));
  let tone: BudgetProgressView['tone'] = 'normal';
  if ((hit.block_usd > 0 && cost >= hit.block_usd) || ratioPct >= 100) {
    tone = 'block';
  } else if (
    (hit.warn_usd > 0 && cost >= hit.warn_usd) ||
    (hit.warn_tokens > 0 && tokens >= hit.warn_tokens) ||
    ratioPct >= 75
  ) {
    tone = 'warn';
  }
  return {
    enabled: true,
    limitUsd,
    warnUsd: hit.warn_usd,
    warnTokens: hit.warn_tokens,
    todayCostUsd: cost,
    todayTotalTokens: tokens,
    ratioPct,
    tone,
  };
}

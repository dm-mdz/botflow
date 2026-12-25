import { formatCompactTokens } from '../../lib/format';
import { isEn, t } from '../../lib/i18n/index.svelte';
import {
  formatResetTime,
  normalizeQuotaWindowLabel,
  type ParsedQuotaBucket,
  type QuotaBucketDisplay,
  type QuotaBucketGroupDisplay,
  type QuotaCardDisplay,
  type QuotaInfo,
  type VendorUsageSummary,
} from './quota-parser';

export interface PrimaryQuotaBadge {
  badgeText: string;
  pct: number | null;
  tone: 'normal' | 'warn' | 'danger';
}

export function shouldShowQuotaChannel(
  quota: QuotaInfo | undefined,
  usage: VendorUsageSummary | undefined,
  opts?: { probing?: boolean; failed?: boolean },
): boolean {
  if (quota && quota.dataSource !== 'unavailable') return true;
  if (
    usage &&
    (usage.todayTurns > 0 ||
      usage.totalTurns > 0 ||
      usage.todayTokens > 0 ||
      usage.totalTokens > 0)
  ) {
    return true;
  }
  if (opts?.probing || opts?.failed) return true;
  return false;
}

export function getQuotaPoolRank(groupLabel: string): number {
  const low = groupLabel.trim().toLowerCase();
  if (low.includes('gemini')) return 0;
  if (low.includes('claude') || low.includes('gpt')) return 1;
  return 2;
}

export function formatShortQuotaPoolLabel(raw: string): string {
  const clean = raw.trim();
  if (!clean) return clean;
  const low = clean.toLowerCase();
  if (low.includes('gemini')) return 'Gemini';
  if (low.includes('claude') && low.includes('gpt')) return 'Claude/GPT';
  if (low === 'default' || low === '默认额度') return '';
  return clean;
}

export function resolvePrimaryQuotaBadge(
  bucketGroups: readonly QuotaBucketGroupDisplay[],
  fallbackBadgeText: string,
): PrimaryQuotaBadge {
  if (!bucketGroups || bucketGroups.length === 0) {
    return { badgeText: fallbackBadgeText, pct: null, tone: 'normal' };
  }
  const current = bucketGroups.find((g) => g.isCurrent) ?? bucketGroups[0];
  if (!current || current.buckets.length === 0) {
    return { badgeText: fallbackBadgeText, pct: null, tone: 'normal' };
  }
  const validPcts = current.buckets
    .map((b) => b.pct)
    .filter((v): v is number => typeof v === 'number' && Number.isFinite(v));
  if (validPcts.length === 0) {
    return { badgeText: fallbackBadgeText, pct: null, tone: 'normal' };
  }
  const minPct = Math.max(0, Math.min(100, Math.min(...validPcts)));
  const tone: PrimaryQuotaBadge['tone'] =
    minPct < 10 ? 'danger' : minPct < 25 ? 'warn' : 'normal';
  return { badgeText: `${minPct}%`, pct: minPct, tone };
}

export function groupQuotaBuckets(
  buckets: readonly QuotaBucketDisplay[] | undefined,
  activeModelHint?: string,
  vendorId?: string,
): QuotaBucketGroupDisplay[] {
  if (!buckets || buckets.length === 0) return [];
  const order: string[] = [];
  const byGroup = new Map<string, QuotaBucketDisplay[]>();
  for (const b of buckets) {
    const key = b.groupLabel || t('默认额度');
    if (!byGroup.has(key)) {
      order.push(key);
      byGroup.set(key, []);
    }
    byGroup.get(key)!.push(b);
  }
  const hasGeminiPool = order.some((g) => getQuotaPoolRank(g) === 0);
  const lockGeminiPrimary = vendorId === 'agy' || hasGeminiPool;
  const sortedOrder = lockGeminiPrimary
    ? order
        .map((g, idx) => ({ g, idx, rank: getQuotaPoolRank(g) }))
        .sort((a, b) => (a.rank !== b.rank ? a.rank - b.rank : a.idx - b.idx))
        .map((entry) => entry.g)
    : order;
  const hint = lockGeminiPrimary ? '' : (activeModelHint ?? '').toLowerCase();
  let currentIdx = 0;
  if (hint) {
    const found = sortedOrder.findIndex((g) => {
      const low = g.toLowerCase();
      if (hint.includes('gemini') && low.includes('gemini')) return true;
      if ((hint.includes('claude') || hint.includes('gpt')) && (low.includes('claude') || low.includes('gpt'))) {
        return true;
      }
      return false;
    });
    if (found >= 0) currentIdx = found;
  }
  return sortedOrder.map((g, idx) => ({
    groupLabel: g,
    isCurrent: idx === currentIdx,
    buckets: byGroup.get(g) ?? [],
  }));
}

function toPercent(ratio: number): number {
  return Math.max(0, Math.min(100, Math.round(ratio * 100)));
}

function mapBucketDisplays(
  buckets: readonly ParsedQuotaBucket[] | undefined,
): QuotaBucketDisplay[] | undefined {
  if (!buckets || buckets.length === 0) return undefined;
  return buckets.map((b, idx) => {
    const pct = toPercent(b.remainingRatio);
    const winLabel = normalizeQuotaWindowLabel(b.window);
    return {
      key: `${b.group}:${winLabel}:${idx}`,
      groupLabel: b.group,
      windowLabel: winLabel,
      pct,
      barLow: pct < 25,
      barDanger: pct < 10,
      resetText: formatResetTime(b.resetAt, { windowLabel: winLabel, pct, compact: false }),
      compactResetText: formatResetTime(b.resetAt, { windowLabel: winLabel, pct, compact: true }),
    };
  });
}

export function computeQuotaCardDisplay(
  quota: QuotaInfo | undefined,
  usage: VendorUsageSummary | undefined,
  budgetLimitUsd: number,
  isActive: boolean,
  opts?: { probing?: boolean; healthy?: boolean; controlOnly?: boolean },
): QuotaCardDisplay {
  if (quota && quota.dataSource !== 'unavailable') {
    const pct = toPercent(quota.remainingRatio);
    const planPart = quota.plan || (isActive ? t('当前主通道') : t('备用通道'));
    const tokPart =
      usage && usage.todayTokens > 0
        ? t(' · 今日 {tokens} tok', { tokens: formatCompactTokens(usage.todayTokens) })
        : usage && usage.totalTokens > 0
          ? t(' · 累计 {tokens} tok', { tokens: formatCompactTokens(usage.totalTokens) })
          : '';
    const buckets = mapBucketDisplays(quota.buckets);
    const metaRight = buckets
      ? quota.dataSource === 'estimated'
        ? t('缓存快照')
        : t('官方配额')
      : formatResetTime(quota.resetAt);
    return {
      badgeText: `${pct}%`,
      barPct: pct,
      barLow: pct < 25,
      metaLeft: `${planPart}${tokPart}`,
      metaRight,
      ...(buckets ? { buckets } : {}),
    };
  }

  const hasToday = (usage?.todayTurns ?? 0) > 0;
  const turns = hasToday ? (usage?.todayTurns ?? 0) : (usage?.totalTurns ?? 0);
  const toks = hasToday ? (usage?.todayTokens ?? 0) : (usage?.totalTokens ?? 0);
  const cost = hasToday ? (usage?.todayCostUsd ?? 0) : (usage?.totalCostUsd ?? 0);
  const periodLabel = hasToday ? t('今日') : t('累计');

  if (opts?.probing) {
    return {
      badgeText: t('探测中…'),
      barPct: 0,
      barLow: false,
      metaLeft:
        turns > 0
          ? t('{period} {tokens} tok · {turns} 轮', {
              period: periodLabel,
              tokens: formatCompactTokens(toks),
              turns,
            })
          : isActive
            ? t('当前主通道')
            : t('备用通道'),
      metaRight: t('正在探测官方配额…'),
    };
  }

  if (budgetLimitUsd > 0 && cost > 0) {
    const remPct = Math.max(0, Math.min(100, Math.round((1 - cost / budgetLimitUsd) * 100)));
    return {
      badgeText: t('余 {pct}%', { pct: remPct }),
      barPct: remPct,
      barLow: remPct < 25,
      metaLeft: t('{period} {tokens} tok · {turns} 轮', {
        period: periodLabel,
        tokens: formatCompactTokens(toks),
        turns,
      }),
      metaRight: `$${cost.toFixed(2)} / $${budgetLimitUsd.toFixed(2)}`,
    };
  }

  if (turns > 0) {
    const cachePct = usage?.cacheHitPct ?? null;
    const barPct = cachePct !== null ? Math.max(8, cachePct) : 100;
    const rightMeta =
      cachePct !== null
        ? t('缓存命中 {pct}%', { pct: cachePct })
        : cost > 0
          ? t('约 ${cost}', { cost: cost.toFixed(3) })
          : opts?.controlOnly
            ? (isEn() ? 'Connected official login' : '当前连接官方登录')
            : t('本机官方登录');
    return {
      badgeText: `${periodLabel} ${formatCompactTokens(toks)} tok`,
      barPct,
      barLow: false,
      metaLeft: t('{turns} 轮对话', { turns }),
      metaRight: rightMeta,
    };
  }

  if (opts?.healthy === false) {
    return {
      badgeText: t('未登录'),
      barPct: 0,
      barLow: false,
      metaLeft: isActive ? t('当前主通道 · 暂无对话记录') : t('备用通道'),
      metaRight: t('未登录'),
    };
  }

  return {
    badgeText: t('已就绪'),
    barPct: 0,
    barLow: false,
    metaLeft: isActive ? t('当前主通道 · 暂无对话记录') : t('备用通道'),
    metaRight: opts?.controlOnly ? (isEn() ? 'Connected official login' : '当前连接官方登录') : t('本机官方登录'),
  };
}

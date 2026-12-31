import type { VendorId } from '@botflow/core/protocol';
import { formatCompactTokens } from './format';
import { isEn, t } from './i18n/index.svelte';
import {
  formatResetTime, normalizeQuotaWindowLabel,
  type ParsedQuotaBucket, type QuotaBucketDisplay, type QuotaBucketGroupDisplay,
  type QuotaCardDisplay, type QuotaInfo, type VendorUsageSummary,
} from './quota_pool_mapper';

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
  if (usage && (usage.todayTurns > 0 || usage.totalTurns > 0 || usage.todayTokens > 0 || usage.totalTokens > 0)) return true;
  return Boolean(opts?.probing || opts?.failed);
}

export function getQuotaPoolRank(groupLabel: string): number {
  const low = groupLabel.trim().toLowerCase();
  if (low.includes('gemini')) return 0;
  return low.includes('claude') || low.includes('gpt') ? 1 : 2;
}

export function formatShortQuotaPoolLabel(raw: string): string {
  const clean = raw.trim();
  const low = clean.toLowerCase();
  if (!clean) return clean;
  if (low.includes('gemini')) return 'Gemini';
  if (low.includes('claude') && low.includes('gpt')) return 'Claude/GPT';
  return low === 'default' || low === '默认额度' ? '' : clean;
}

export function resolvePrimaryQuotaBadge(
  bucketGroups: readonly QuotaBucketGroupDisplay[],
  fallbackBadgeText: string,
): PrimaryQuotaBadge {
  if (!bucketGroups.length) {
    const exhausted = fallbackBadgeText.startsWith('0%') || fallbackBadgeText.includes('已耗尽') || fallbackBadgeText.includes('Exhausted');
    return { badgeText: fallbackBadgeText, pct: exhausted ? 0 : null, tone: exhausted ? 'danger' : 'normal' };
  }
  const current = bucketGroups.find((g) => g.isCurrent) ?? bucketGroups[0];
  const pcts = (current?.buckets ?? []).map((b) => b.pct).filter((v): v is number => typeof v === 'number' && Number.isFinite(v));
  if (!pcts.length) return { badgeText: fallbackBadgeText, pct: null, tone: 'normal' };
  const minPct = Math.max(0, Math.min(100, Math.min(...pcts)));
  return { badgeText: `${minPct}%`, pct: minPct, tone: minPct < 10 ? 'danger' : minPct < 25 ? 'warn' : 'normal' };
}

export function groupQuotaBuckets(
  buckets: readonly QuotaBucketDisplay[] | undefined,
  activeModelHint?: string,
  vendorId?: string,
): QuotaBucketGroupDisplay[] {
  if (!buckets?.length) return [];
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
  const lockGemini = vendorId === 'agy' || order.some((g) => getQuotaPoolRank(g) === 0);
  const sorted = lockGemini
    ? order.map((g, idx) => ({ g, idx, rank: getQuotaPoolRank(g) }))
        .sort((a, b) => (a.rank !== b.rank ? a.rank - b.rank : a.idx - b.idx))
        .map((e) => e.g)
    : order;
  const hint = lockGemini ? '' : (activeModelHint ?? '').toLowerCase();
  let currentIdx = 0;
  if (hint) {
    const found = sorted.findIndex((g) => {
      const low = g.toLowerCase();
      return (hint.includes('gemini') && low.includes('gemini')) || ((hint.includes('claude') || hint.includes('gpt')) && (low.includes('claude') || low.includes('gpt')));
    });
    if (found >= 0) currentIdx = found;
  }
  return sorted.map((g, idx) => ({ groupLabel: g, isCurrent: idx === currentIdx, buckets: byGroup.get(g) ?? [] }));
}

const toPct = (ratio: number): number => Math.max(0, Math.min(100, Math.round(ratio * 100)));

function mapBucketDisplays(buckets: readonly ParsedQuotaBucket[] | undefined): QuotaBucketDisplay[] | undefined {
  if (!buckets?.length) return undefined;
  return buckets.map((b, idx) => {
    const exhausted = b.exhausted === true || b.remainingRatio <= 0;
    const pct = exhausted ? 0 : toPct(b.remainingRatio);
    const winLabel = normalizeQuotaWindowLabel(b.window);
    return {
      key: `${b.group}:${winLabel}:${idx}`, groupLabel: b.group, windowLabel: winLabel, pct,
      barLow: exhausted || pct < 25, barDanger: exhausted || pct < 10,
      ...(exhausted ? { exhausted: true } : {}),
      resetText: formatResetTime(b.resetAt, { windowLabel: winLabel, pct, compact: false, exhausted }),
      compactResetText: formatResetTime(b.resetAt, { windowLabel: winLabel, pct, compact: true, exhausted }),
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
    const exhausted = quota.exhausted === true || quota.remainingRatio <= 0;
    const pct = exhausted ? 0 : toPct(quota.remainingRatio);
    const planPart = quota.plan || (isActive ? t('当前主通道') : t('备用通道'));
    const tokPart = usage?.todayTokens
      ? t(' · 今日 {tokens} tok', { tokens: formatCompactTokens(usage.todayTokens) })
      : usage?.totalTokens ? t(' · 累计 {tokens} tok', { tokens: formatCompactTokens(usage.totalTokens) }) : '';
    const buckets = mapBucketDisplays(quota.buckets);
    return {
      badgeText: exhausted ? (isEn() ? '0% · Exhausted' : '0% · 已耗尽') : `${pct}%`,
      barPct: pct, barLow: exhausted || pct < 25, ...(exhausted ? { exhausted: true } : {}),
      metaLeft: `${planPart}${tokPart}`,
      metaRight: buckets ? (quota.dataSource === 'estimated' ? t('缓存快照') : t('官方配额')) : formatResetTime(quota.resetAt, { pct, exhausted }),
      ...(buckets ? { buckets } : {}),
    };
  }
  const hasToday = (usage?.todayTurns ?? 0) > 0;
  const turns = hasToday ? (usage?.todayTurns ?? 0) : (usage?.totalTurns ?? 0);
  const toks = hasToday ? (usage?.todayTokens ?? 0) : (usage?.totalTokens ?? 0);
  const cost = hasToday ? (usage?.todayCostUsd ?? 0) : (usage?.totalCostUsd ?? 0);
  const period = hasToday ? t('今日') : t('累计');
  const loginMeta = opts?.controlOnly ? (isEn() ? 'Connected official login' : '当前连接官方登录') : t('本机官方登录');
  const usageLine = t('{period} {tokens} tok · {turns} 轮', { period, tokens: formatCompactTokens(toks), turns });

  if (opts?.probing) {
    return { badgeText: t('探测中…'), barPct: 0, barLow: false, metaLeft: turns > 0 ? usageLine : (isActive ? t('当前主通道') : t('备用通道')), metaRight: t('正在探测官方配额…') };
  }
  if (budgetLimitUsd > 0 && cost > 0) {
    const remPct = Math.max(0, Math.min(100, Math.round((1 - cost / budgetLimitUsd) * 100)));
    return { badgeText: t('余 {pct}%', { pct: remPct }), barPct: remPct, barLow: remPct < 25, metaLeft: usageLine, metaRight: `$${cost.toFixed(2)} / $${budgetLimitUsd.toFixed(2)}` };
  }
  if (turns > 0) {
    const cachePct = usage?.cacheHitPct ?? null;
    return {
      badgeText: `${period} ${formatCompactTokens(toks)} tok`, barPct: cachePct !== null ? Math.max(8, cachePct) : 100, barLow: false,
      metaLeft: t('{turns} 轮对话', { turns }),
      metaRight: cachePct !== null ? t('缓存命中 {pct}%', { pct: cachePct }) : cost > 0 ? t('约 ${cost}', { cost: cost.toFixed(3) }) : loginMeta,
    };
  }
  const idleMeta = isActive ? t('当前主通道 · 暂无对话记录') : t('备用通道');
  return opts?.healthy === false
    ? { badgeText: t('未登录'), barPct: 0, barLow: false, metaLeft: idleMeta, metaRight: t('未登录') }
    : { badgeText: t('已就绪'), barPct: 0, barLow: false, metaLeft: idleMeta, metaRight: loginMeta };
}

export const DEFAULT_CLI_FALLBACK_VENDORS: readonly VendorId[] = ['agy', 'codex', 'claude'];
export const REFRESH_FEEDBACK_TTL_MS = 2_800;
export type QuotaRefreshFeedbackKind = 'throttled' | 'in_flight' | 'refreshed' | 'offline';
export interface QuotaRefreshFeedback { kind: QuotaRefreshFeedbackKind; text: string }

let lastThrottleRetryAfterMs = 0;

export function formatQuotaRefreshFeedback(kind: QuotaRefreshFeedbackKind, retryAfterMs?: number): QuotaRefreshFeedback {
  const en = isEn();
  if (kind === 'throttled') {
    const ms = typeof retryAfterMs === 'number' && Number.isFinite(retryAfterMs) ? retryAfterMs : lastThrottleRetryAfterMs;
    if (ms > 0) {
      const secs = Math.max(1, Math.ceil(ms / 1000));
      return { kind, text: en ? `Recently refreshed — try again in ${secs}s (cooldown)` : `刚刚刷新过，请 ${secs}s 后再试 (冷却中)` };
    }
    return { kind, text: en ? 'Recently refreshed — try again in a few seconds (10s cooldown)' : '刚刚刷新过，请稍后再试 (10s 冷却)' };
  }
  if (kind === 'in_flight') return { kind, text: en ? 'Probe already in progress…' : '正在后台探测最新额度…' };
  if (kind === 'offline') return { kind, text: en ? 'Target host offline — live refresh unavailable' : '目标主机离线，暂无法刷新实时额度' };
  return { kind, text: en ? 'Quota updated' : '额度已更新' };
}

export function resolveQuotaRefreshFeedbackKind(res: {
  offline: boolean;
  throttled: boolean;
  inFlight: boolean;
  retryAfterMs?: number;
  failedVendors: readonly VendorId[];
  quotasByVendor: ReadonlyMap<VendorId, QuotaInfo>;
}): QuotaRefreshFeedbackKind | null {
  lastThrottleRetryAfterMs = res.throttled && typeof res.retryAfterMs === 'number' && res.retryAfterMs > 0 ? res.retryAfterMs : 0;
  if (res.offline) return 'offline';
  if (res.throttled) return 'throttled';
  if (res.inFlight) return 'in_flight';
  return res.failedVendors.length === 0 || res.quotasByVendor.size > 0 ? 'refreshed' : null;
}

export function countQuotaWindows(
  entries: readonly {
    prov: { vendor: VendorId; active: boolean; healthy: boolean };
    vendorQuota: QuotaInfo | undefined;
    usage: VendorUsageSummary | undefined;
    probing: boolean;
  }[],
  budgetLimitUsd: number,
  controlOnly: boolean,
): number {
  let count = 0;
  for (const e of entries) {
    const card = computeQuotaCardDisplay(e.vendorQuota, e.usage, budgetLimitUsd, e.prov.active, { probing: e.probing, healthy: e.prov.healthy, controlOnly });
    const groups = groupQuotaBuckets(card.buckets, undefined, e.prov.vendor);
    if (groups.length > 0) for (const g of groups) count += g.buckets.length;
    else if (e.vendorQuota && e.vendorQuota.dataSource !== 'unavailable') count += 1;
  }
  return count;
}

export function resolveQuotaRefreshTarget<N extends { deviceId: string; isLocal: boolean }>(
  targetDevId: string | undefined, activeDeviceId: string, primaryDeviceId: string, controlOnly: boolean,
  desktopNodes: readonly N[], selectedNode: N | null,
): { reqDevId: string; reqNode: N | null; reqIsLocal: boolean } {
  const reqDevId = targetDevId ?? (activeDeviceId || (controlOnly ? primaryDeviceId : ''));
  const reqNode = desktopNodes.find((n) => n.deviceId === reqDevId) ?? (targetDevId ? null : selectedNode);
  return { reqDevId, reqNode, reqIsLocal: reqNode ? reqNode.isLocal : !reqDevId };
}

export function resolveQuotaRefreshVendors<N extends { online: boolean }>(
  targetDevId: string | undefined, reqNode: N | null,
  baseProviders: readonly { vendor: VendorId }[], visibleProviders: readonly { vendor: VendorId }[],
  resolveNodeChannels: (node: N | null) => readonly { vendor: VendorId }[],
): VendorId[] {
  if (reqNode && !reqNode.online) return [];
  const channels = targetDevId ? resolveNodeChannels(reqNode) : baseProviders;
  if (channels.length > 0) return channels.map((p) => p.vendor);
  if (visibleProviders.length > 0) return visibleProviders.map((p) => p.vendor);
  return [...DEFAULT_CLI_FALLBACK_VENDORS];
}

export function buildQuotaVisibleEntries<P extends { vendor: VendorId }>(
  providers: readonly P[],
  usageByVendor: ReadonlyMap<VendorId, VendorUsageSummary>,
  failedVendors: readonly VendorId[],
  isLocalTarget: boolean,
  refreshing: boolean,
  resolveInfo: (prov: P) => QuotaInfo | undefined,
): Array<{ prov: P; vendorQuota: QuotaInfo | undefined; usage: VendorUsageSummary | undefined; probing: boolean; failed: boolean }> {
  return providers
    .map((prov) => {
      const vendorQuota = resolveInfo(prov);
      const usage = isLocalTarget ? usageByVendor.get(prov.vendor) : undefined;
      const probing = refreshing && prov.vendor === 'agy' && !(vendorQuota && vendorQuota.dataSource !== 'unavailable');
      return { prov, vendorQuota, usage, probing, failed: failedVendors.includes(prov.vendor) };
    })
    .filter((e) => shouldShowQuotaChannel(e.vendorQuota, e.usage, { probing: e.probing, failed: e.failed }));
}

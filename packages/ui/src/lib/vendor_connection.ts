import type { VendorId } from '@botflow/core/protocol';
import { t } from './i18n/index.svelte';
import type { ProviderAccount, QuotaSnapshot } from '../bindings/acct_usage.svelte';
import type { HarnessDiagItem } from '../bindings/catalog.svelte';

export type VendorConnectionStatus = 'connected' | 'unauthenticated' | 'unconfigured';
export type VendorConnectionSource = 'cli' | 'api_key' | 'both' | 'none';
export interface VendorQuotaBriefBucket { group?: string; remainingRatio: number }
export interface VendorQuotaBrief { remainingRatio: number; dataSource?: string; plan?: string; buckets?: readonly VendorQuotaBriefBucket[] }
export interface AuthoritativeVendorState { vendor: string; enabled: boolean; status: string; cooldownRemainingMs?: number }
export interface VendorConnectionContext {
  harnessDiag?: Readonly<Record<string, HarnessDiagItem | undefined>>;
  providers?: readonly ProviderAccount[];
  quotaByProvider?: Readonly<Record<number, QuotaSnapshot | undefined>>;
  quotaByDeviceVendor?: Readonly<Record<string, QuotaSnapshot | undefined>>;
  quotaByVendor?: ReadonlyMap<VendorId, VendorQuotaBrief> | Readonly<Record<string, VendorQuotaBrief | undefined>>;
  vendorStates?: readonly AuthoritativeVendorState[];
}
export interface VendorConnectionState {
  vendorId: VendorId; status: VendorConnectionStatus; activeForSelection: boolean; source: VendorConnectionSource;
  cliReady: boolean; cliInstalled: boolean; cliUnauthenticated: boolean; cliVersion: string; cliPath: string;
  hasApiKey: boolean; providerCount: number; activeProvider: ProviderAccount | null;
  quotaPercent: number | null; quotaSummary: string; shortBadge: string; detailLabel: string;
}

const VENDOR_META: Readonly<Record<VendorId, readonly [short: string, display: string]>> = {
  agy: ['AGY', 'Antigravity'], codex: ['Codex', 'Codex'], claude: ['Claude', 'Claude Code'],
  gemini: ['Gemini', 'Gemini CLI'], deepseek: ['DeepSeek', 'DeepSeek'],
  opencode: ['OpenCode', 'OpenCode'], qwen: ['Qwen', 'Qwen Code'], kimi: ['Kimi', 'Kimi Code'],
};

export const getVendorShortName = (vendorId: string): string => VENDOR_META[vendorId as VendorId]?.[0] ?? vendorId;
export const getVendorDisplayName = (vendorId: string): string => VENDOR_META[vendorId as VendorId]?.[1] ?? vendorId;

const isUsableProviderAccount = (p: ProviderAccount): boolean =>
  Boolean(p.hasSecret || (p.baseUrl && p.baseUrl.trim().length > 0) || (p.active && p.authKind !== 'cli'));

function pickMinRatio(vendorId: VendorId, items: readonly { label: string; ratio: number }[]): number | null {
  const valid = items.filter((b) => Number.isFinite(b.ratio));
  if (valid.length === 0) return null;
  const agyGem = vendorId === 'agy' ? valid.filter((b) => b.label.toLowerCase().includes('gemini')) : [];
  const src = agyGem.length > 0 ? agyGem : valid;
  return Math.max(0, Math.min(1, Math.min(...src.map((b) => b.ratio))));
}

function extractSnapshotQuotaPercent(vendorId: VendorId, snap: QuotaSnapshot): { pct: number; bucketCount: number } | null {
  if (snap.buckets.length === 0) return null;
  const mapped = snap.buckets
    .filter((b) => b.limit > 0)
    .map((b) => ({
      label: 'group' in b && typeof (b as { group?: unknown }).group === 'string' ? (b as { group: string }).group : b.bucket,
      ratio: Math.max(0, Math.min(1, (b.limit - b.used) / b.limit)),
    }));
  const minR = pickMinRatio(vendorId, mapped);
  return minR === null ? null : { pct: Math.round(minR * 100), bucketCount: snap.buckets.length };
}

function extractQuotaPercent(
  vendorId: VendorId, vendorProviders: readonly ProviderAccount[], ctx: VendorConnectionContext,
): { pct: number | null; bucketCount: number; plan: string } {
  const qv = ctx.quotaByVendor;
  const brief: VendorQuotaBrief | undefined = qv
    ? ('get' in qv && typeof qv.get === 'function' ? qv.get(vendorId) : (qv as Readonly<Record<string, VendorQuotaBrief | undefined>>)[vendorId])
    : undefined;
  if (brief && brief.dataSource !== 'unavailable' && Number.isFinite(brief.remainingRatio)) {
    const minB = brief.buckets?.length ? pickMinRatio(vendorId, brief.buckets.map((b) => ({ label: b.group ?? '', ratio: b.remainingRatio }))) : null;
    const ratio = minB ?? brief.remainingRatio;
    return { pct: Math.max(0, Math.min(100, Math.round(ratio * 100))), bucketCount: brief.buckets?.length ?? 0, plan: brief.plan ?? '' };
  }
  const snaps: QuotaSnapshot[] = [];
  if (ctx.quotaByProvider) {
    for (const p of vendorProviders) {
      const s = ctx.quotaByProvider[p.id];
      if (s && s.vendor === vendorId) snaps.push(s);
    }
    if (snaps.length === 0) {
      for (const s of Object.values(ctx.quotaByProvider)) if (s && s.vendor === vendorId) snaps.push(s);
    }
  }
  const hostSnap = ctx.quotaByDeviceVendor?.[vendorId];
  if (hostSnap && hostSnap.vendor === vendorId) snaps.push(hostSnap);
  for (const snap of snaps) {
    const res = extractSnapshotQuotaPercent(vendorId, snap);
    if (res) return { ...res, plan: '' };
  }
  return { pct: null, bucketCount: 0, plan: '' };
}

function buildDetailLabel(
  vendorId: VendorId, cliReady: boolean, hasApiKey: boolean, cliUnauth: boolean,
  cliVersion: string, quotaPct: number | null, activeProvider: ProviderAccount | null,
): string {
  if (cliReady && hasApiKey) return cliVersion ? t('已连接 · 本机官方登录 ({ver}) + 自定义密钥', { ver: cliVersion }) : t('已连接 · 本机官方登录 + 自定义密钥');
  if (cliReady) {
    const extra = [cliVersion, quotaPct !== null ? t('剩余 {pct}%', { pct: quotaPct }) : ''].filter(Boolean);
    return extra.length > 0 ? t('已连接 · 本机官方登录（{extra}）', { extra: extra.join(' · ') }) : t('已连接 · 本机官方登录');
  }
  if (hasApiKey) return activeProvider?.label ? t('已连接 · API 密钥（{label}）', { label: activeProvider.label }) : t('已连接 · API 密钥直连');
  if (cliUnauth) return cliVersion ? t('已安装未登录（{ver}）', { ver: cliVersion }) : t('已安装，尚未完成本机登录');
  return vendorId === 'deepseek' ? t('支持 dsh 本机官方登录或 API Key 直连') : t('未检测到本机登录，也未绑定密钥');
}

export function resolveVendorConnectionState(vendorId: VendorId, ctx: VendorConnectionContext): VendorConnectionState {
  const diag = ctx.harnessDiag?.[vendorId];
  const authState = ctx.vendorStates?.find((s) => s.vendor === vendorId);
  const vendorProviders = (ctx.providers ?? []).filter((p) => p.vendor === vendorId);
  const usableProviders = vendorProviders.filter(isUsableProviderAccount);
  const activeProvider = usableProviders.find((p) => p.active) ?? usableProviders[0] ?? vendorProviders.find((p) => p.active) ?? vendorProviders[0] ?? null;
  const authSt = (authState?.status ?? '').toLowerCase();
  const cliReady = Boolean((diag?.ready && !diag?.unauthenticated) || (authState?.enabled && (authSt === 'ok' || authSt === 'ready' || authSt === 'connected')));
  const cliInstalled = Boolean(diag?.installed || authState?.enabled);
  const cliUnauthenticated = Boolean(diag?.unauthenticated || authSt === 'unauthenticated');
  const cliVersion = diag?.version ?? '';
  const cliPath = diag?.binPath ?? '';
  const hasApiKey = usableProviders.length > 0;
  const source: VendorConnectionSource = cliReady && hasApiKey ? 'both' : cliReady ? 'cli' : hasApiKey ? 'api_key' : 'none';
  const status: VendorConnectionStatus = cliReady || hasApiKey ? 'connected' : cliUnauthenticated || cliInstalled ? 'unauthenticated' : 'unconfigured';
  const quota = extractQuotaPercent(vendorId, vendorProviders, ctx);
  const shortBadge = status === 'connected' ? (quota.pct !== null ? `${quota.pct}%` : source === 'api_key' ? 'API' : t('就绪'))
    : status === 'unauthenticated' ? t('未登录') : t('未配置');
  const detailLabel = buildDetailLabel(vendorId, cliReady, hasApiKey, cliUnauthenticated, cliVersion, quota.pct, activeProvider);
  const quotaSummary = quota.pct !== null
    ? quota.bucketCount > 0 ? t('剩余 {pct}%（{count} 个官方分桶）', { pct: quota.pct, count: quota.bucketCount })
      : quota.plan ? t('剩余 {pct}%（{plan}）', { pct: quota.pct, plan: quota.plan }) : t('剩余 {pct}%', { pct: quota.pct })
    : cliReady ? t('本机官方登录已就绪') : hasApiKey ? t('按 API 密钥账单计费')
      : vendorId === 'deepseek' ? t('在终端运行 dsh --profile web 登录，或添加 API Key 启用') : t('登录或绑定密钥后自动读取额度');
  return {
    vendorId, status, activeForSelection: status === 'connected', source, cliReady, cliInstalled, cliUnauthenticated,
    cliVersion, cliPath, hasApiKey, providerCount: vendorProviders.length, activeProvider,
    quotaPercent: quota.pct, quotaSummary, shortBadge, detailLabel,
  };
}

export const isVendorActiveForSelection = (vendorId: VendorId, ctx: VendorConnectionContext): boolean =>
  resolveVendorConnectionState(vendorId, ctx).activeForSelection;

import type { VendorId } from '../gen/vendors.gen';
import { t } from './i18n/index.svelte';
import type { ProviderAccount, QuotaSnapshot } from '../stores/acct_usage.svelte';
import type { HarnessDiagItem } from '../stores/catalog.svelte';

export type VendorConnectionStatus = 'connected' | 'unauthenticated' | 'unconfigured';
export type VendorConnectionSource = 'cli' | 'api_key' | 'both' | 'none';

export interface VendorQuotaBriefBucket {
  group?: string;
  remainingRatio: number;
}

export interface VendorQuotaBrief {
  remainingRatio: number;
  dataSource?: string;
  plan?: string;
  buckets?: readonly VendorQuotaBriefBucket[];
}

export interface VendorConnectionContext {
  harnessDiag?: Readonly<Record<string, HarnessDiagItem | undefined>>;
  providers?: readonly ProviderAccount[];
  quotaByProvider?: Readonly<Record<number, QuotaSnapshot | undefined>>;
  quotaByDeviceVendor?: Readonly<Record<string, QuotaSnapshot | undefined>>;
  quotaByVendor?: ReadonlyMap<VendorId, VendorQuotaBrief> | Readonly<Record<string, VendorQuotaBrief | undefined>>;
}

export interface VendorConnectionState {
  vendorId: VendorId;
  status: VendorConnectionStatus;
  activeForSelection: boolean;
  source: VendorConnectionSource;
  cliReady: boolean;
  cliInstalled: boolean;
  cliUnauthenticated: boolean;
  cliVersion: string;
  cliPath: string;
  hasApiKey: boolean;
  providerCount: number;
  activeProvider: ProviderAccount | null;
  quotaPercent: number | null;
  quotaSummary: string;
  shortBadge: string;
  detailLabel: string;
}

const VENDOR_SHORT_NAMES: Readonly<Record<VendorId, string>> = {
  agy: 'AGY',
  codex: 'Codex',
  claude: 'Claude',
  gemini: 'Gemini',
  deepseek: 'DeepSeek',
  opencode: 'OpenCode',
};

const VENDOR_DISPLAY_NAMES: Readonly<Record<VendorId, string>> = {
  agy: 'Antigravity',
  codex: 'Codex',
  claude: 'Claude Code',
  gemini: 'Gemini CLI',
  deepseek: 'DeepSeek',
  opencode: 'OpenCode',
};

export function getVendorShortName(vendorId: string): string {
  return VENDOR_SHORT_NAMES[vendorId as VendorId] ?? vendorId;
}

export function getVendorDisplayName(vendorId: string): string {
  return VENDOR_DISPLAY_NAMES[vendorId as VendorId] ?? vendorId;
}

function isUsableProviderAccount(p: ProviderAccount): boolean {
  if (p.hasSecret) return true;
  if (p.baseUrl && p.baseUrl.trim().length > 0) return true;
  if (p.active && p.authKind !== 'cli') return true;
  return false;
}

function extractSnapshotQuotaPercent(
  vendorId: VendorId,
  snap: QuotaSnapshot,
): { pct: number; bucketCount: number } | null {
  if (snap.buckets.length === 0) return null;
  const agyGem =
    vendorId === 'agy'
      ? snap.buckets.filter((b) => {
          const label =
            'group' in b && typeof (b as { group?: unknown }).group === 'string'
              ? (b as { group: string }).group
              : b.bucket;
          return label.toLowerCase().includes('gemini');
        })
      : [];
  const targetBuckets = agyGem.length > 0 ? agyGem : snap.buckets;
  let minRatio = 1;
  let found = false;
  for (const b of targetBuckets) {
    if (b.limit > 0) {
      const r = Math.max(0, Math.min(1, (b.limit - b.used) / b.limit));
      if (r < minRatio) minRatio = r;
      found = true;
    }
  }
  return found ? { pct: Math.round(minRatio * 100), bucketCount: snap.buckets.length } : null;
}

function extractQuotaPercent(
  vendorId: VendorId,
  vendorProviders: readonly ProviderAccount[],
  ctx: VendorConnectionContext,
): { pct: number | null; bucketCount: number; plan: string } {
  if (ctx.quotaByVendor) {
    const brief =
      ctx.quotaByVendor instanceof Map
        ? ctx.quotaByVendor.get(vendorId)
        : (ctx.quotaByVendor as Readonly<Record<string, VendorQuotaBrief | undefined>>)[vendorId];
    if (brief && brief.dataSource !== 'unavailable' && Number.isFinite(brief.remainingRatio)) {
      let ratio = brief.remainingRatio;
      if (vendorId === 'agy' && brief.buckets && brief.buckets.length > 0) {
        const gem = brief.buckets.filter(
          (b: VendorQuotaBriefBucket) =>
            (b.group ?? '').toLowerCase().includes('gemini') && Number.isFinite(b.remainingRatio),
        );
        const src =
          gem.length > 0
            ? gem
            : brief.buckets.filter((b: VendorQuotaBriefBucket) => Number.isFinite(b.remainingRatio));
        if (src.length > 0) ratio = Math.min(...src.map((b: VendorQuotaBriefBucket) => b.remainingRatio));
      }
      const pct = Math.max(0, Math.min(100, Math.round(ratio * 100)));
      return { pct, bucketCount: brief.buckets?.length ?? 0, plan: brief.plan ?? '' };
    }
  }

  if (ctx.quotaByProvider) {
    const snaps: QuotaSnapshot[] = [];
    for (const p of vendorProviders) {
      const s = ctx.quotaByProvider[p.id];
      if (s && s.vendor === vendorId) snaps.push(s);
    }
    if (snaps.length === 0) {
      for (const s of Object.values(ctx.quotaByProvider)) {
        if (s && s.vendor === vendorId) snaps.push(s);
      }
    }
    for (const snap of snaps) {
      const res = extractSnapshotQuotaPercent(vendorId, snap);
      if (res) return { ...res, plan: '' };
    }
  }

  const hostSnap = ctx.quotaByDeviceVendor?.[vendorId];
  if (hostSnap && hostSnap.vendor === vendorId) {
    const res = extractSnapshotQuotaPercent(vendorId, hostSnap);
    if (res) return { ...res, plan: '' };
  }

  return { pct: null, bucketCount: 0, plan: '' };
}

export function resolveVendorConnectionState(
  vendorId: VendorId,
  ctx: VendorConnectionContext,
): VendorConnectionState {
  const diag = ctx.harnessDiag?.[vendorId];
  const allProviders = ctx.providers ?? [];
  const vendorProviders = allProviders.filter((p) => p.vendor === vendorId);
  const usableProviders = vendorProviders.filter(isUsableProviderAccount);
  const activeProvider =
    usableProviders.find((p) => p.active) ??
    usableProviders[0] ??
    vendorProviders.find((p) => p.active) ??
    vendorProviders[0] ??
    null;

  const cliReady = Boolean(diag?.ready && !diag?.unauthenticated);
  const cliInstalled = Boolean(diag?.installed);
  const cliUnauthenticated = Boolean(diag?.unauthenticated);
  const cliVersion = diag?.version ?? '';
  const cliPath = diag?.binPath ?? '';
  const hasApiKey = usableProviders.length > 0;

  const source: VendorConnectionSource =
    cliReady && hasApiKey ? 'both' : cliReady ? 'cli' : hasApiKey ? 'api_key' : 'none';

  let status: VendorConnectionStatus;
  if (cliReady || hasApiKey) {
    status = 'connected';
  } else if (cliUnauthenticated || cliInstalled) {
    status = 'unauthenticated';
  } else {
    status = 'unconfigured';
  }

  const quota = extractQuotaPercent(vendorId, vendorProviders, ctx);

  let shortBadge = t('未配置');
  if (status === 'connected') {
    if (quota.pct !== null) {
      shortBadge = `${quota.pct}%`;
    } else if (source === 'api_key') {
      shortBadge = 'API';
    } else {
      shortBadge = t('就绪');
    }
  } else if (status === 'unauthenticated') {
    shortBadge = t('未登录');
  }

  let detailLabel = t('暂未连接');
  if (cliReady && hasApiKey) {
    detailLabel = cliVersion
      ? t('已连接 · 本机官方登录 ({ver}) + 自定义密钥', { ver: cliVersion })
      : t('已连接 · 本机官方登录 + 自定义密钥');
  } else if (cliReady) {
    const extra: string[] = [];
    if (cliVersion) extra.push(cliVersion);
    if (quota.pct !== null) extra.push(t('剩余 {pct}%', { pct: quota.pct }));
    detailLabel =
      extra.length > 0
        ? t('已连接 · 本机官方登录（{extra}）', { extra: extra.join(' · ') })
        : t('已连接 · 本机官方登录');
  } else if (hasApiKey) {
    detailLabel = activeProvider?.label
      ? t('已连接 · API 密钥（{label}）', { label: activeProvider.label })
      : t('已连接 · API 密钥直连');
  } else if (cliUnauthenticated) {
    detailLabel = cliVersion
      ? t('已安装未登录（{ver}）', { ver: cliVersion })
      : t('已安装，尚未完成本机登录');
  } else if (vendorId === 'deepseek') {
    detailLabel = t('支持 dsh 本机官方登录或 API Key 直连');
  } else {
    detailLabel = t('未检测到本机登录，也未绑定密钥');
  }

  const quotaSummary =
    quota.pct !== null
      ? quota.bucketCount > 0
        ? t('剩余 {pct}%（{count} 个官方分桶）', { pct: quota.pct, count: quota.bucketCount })
        : quota.plan
          ? t('剩余 {pct}%（{plan}）', { pct: quota.pct, plan: quota.plan })
          : t('剩余 {pct}%', { pct: quota.pct })
      : cliReady
        ? t('本机官方登录已就绪')
        : hasApiKey
          ? t('按 API 密钥账单计费')
          : vendorId === 'deepseek'
            ? t('在终端运行 dsh --profile web 登录，或添加 API Key 启用')
            : t('登录或绑定密钥后自动读取额度');

  return {
    vendorId,
    status,
    activeForSelection: status === 'connected',
    source,
    cliReady,
    cliInstalled,
    cliUnauthenticated,
    cliVersion,
    cliPath,
    hasApiKey,
    providerCount: vendorProviders.length,
    activeProvider,
    quotaPercent: quota.pct,
    quotaSummary,
    shortBadge,
    detailLabel,
  };
}

export function isVendorActiveForSelection(
  vendorId: VendorId,
  ctx: VendorConnectionContext,
): boolean {
  return resolveVendorConnectionState(vendorId, ctx).activeForSelection;
}

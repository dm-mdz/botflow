import type { VendorId } from '../../gen/vendors.gen';
import { ROLE_TIER } from '../../gen/wire.gen';
import { resolveVendorConnectionState } from '../../lib/vendor-connection';
import { rpcClient } from '../../rpc/client';
import { acctUsageStore } from '../../stores/acct_usage.svelte';
import { catalogStore } from '../../stores/catalog.svelte';
import { isNodeHarnessReady, type ClusterNode } from '../../stores/cluster.svelte';
import {
  aggregateVendorUsage,
  asFinite,
  parseQuotaResponse,
  type QuotaInfo,
  type RawBudgetItem,
  type RawQuotaResponse,
  type RawUsageTurn,
  type VendorUsageSummary,
} from './quota-parser';

export { formatCompactTokens } from '../../lib/format';
export {
  computeQuotaCardDisplay,
  formatShortQuotaPoolLabel,
  getQuotaPoolRank,
  groupQuotaBuckets,
  resolvePrimaryQuotaBadge,
  shouldShowQuotaChannel,
  type PrimaryQuotaBadge,
} from './quota-display-format';
export {
  aggregateVendorUsage,
  formatResetTime,
  normalizeQuotaWindowLabel,
  parseQuotaBuckets,
  parseQuotaResponse,
  type QuotaBucketDisplay,
  type QuotaBucketGroupDisplay,
  type QuotaCardDisplay,
  type QuotaInfo,
  type VendorUsageSummary,
} from './quota-parser';

export const QUOTA_CACHE_TTL_MS = 45_000;
export const QUOTA_REFRESH_MIN_SPIN_MS = 720;

export function delayMs(ms: number): Promise<void> {
  return new Promise((resolve) => setTimeout(resolve, ms));
}

const LOCAL_DEVICE_CACHE_KEY = '__local__';

interface DeviceQuotaSwrEntry {
  quotasByVendor: Map<VendorId, QuotaInfo>;
  usageByVendor: Map<VendorId, VendorUsageSummary>;
  budgetLimitUsd: number;
  lastSyncedAtMs: number;
  offline: boolean;
}

const swrByDevice = new Map<string, DeviceQuotaSwrEntry>();

export function getCachedQuotaSnapshot(deviceId = ''): {
  quotasByVendor: Map<VendorId, QuotaInfo>;
  usageByVendor: Map<VendorId, VendorUsageSummary>;
  budgetLimitUsd: number;
  lastSyncedAtMs: number;
  offline: boolean;
  isStale: boolean;
} {
  const key = deviceId.trim() || LOCAL_DEVICE_CACHE_KEY;
  const entry = swrByDevice.get(key);
  if (!entry) {
    return {
      quotasByVendor: new Map(),
      usageByVendor: new Map(),
      budgetLimitUsd: 0,
      lastSyncedAtMs: 0,
      offline: false,
      isStale: true,
    };
  }
  return {
    quotasByVendor: new Map(entry.quotasByVendor),
    usageByVendor: new Map(entry.usageByVendor),
    budgetLimitUsd: entry.budgetLimitUsd,
    lastSyncedAtMs: entry.lastSyncedAtMs,
    offline: entry.offline,
    isStale: entry.lastSyncedAtMs === 0 || Date.now() - entry.lastSyncedAtMs > QUOTA_CACHE_TTL_MS,
  };
}

export function clearQuotaSwrCache(deviceId?: string): void {
  if (typeof deviceId === 'string') {
    swrByDevice.delete(deviceId.trim() || LOCAL_DEVICE_CACHE_KEY);
    return;
  }
  swrByDevice.clear();
}

const AGY_PROBE_BACKEND_TIMEOUT_MS = 25000;

async function fetchSingleVendorQuota(
  vendor: VendorId,
  force: boolean,
  targetDeviceId = '',
): Promise<{ res: RawQuotaResponse | null; primaryFailed: boolean }> {
  const isAgy = vendor === 'agy';
  const devId = targetDeviceId.trim();
  const targetField = devId ? { target_device_id: devId } : {};
  const primaryPayload: Record<string, unknown> = {
    vendor,
    ...targetField,
    ...(force ? { force: true } : {}),
    ...(isAgy ? { timeout_ms: AGY_PROBE_BACKEND_TIMEOUT_MS } : {}),
  };
  const fallbackPayload: Record<string, unknown> = {
    vendor,
    ...targetField,
    ...(force ? { force: true } : {}),
  };
  const primaryRpc = force ? 'acct.quota.probe' : 'acct.quota.get';
  const fallbackRpc = force ? 'acct.quota.get' : 'acct.quota.probe';
  try {
    const res = await rpcClient.call<RawQuotaResponse>(primaryRpc, primaryPayload);
    return { res, primaryFailed: false };
  } catch {
    const fallback = await rpcClient.call<RawQuotaResponse>(fallbackRpc, fallbackPayload).catch(
      () => null,
    );
    return { res: fallback, primaryFailed: true };
  }
}

function buildQuotaBucketsSnapshot(parsed: QuotaInfo) {
  return (parsed.buckets ?? []).map((b) => ({
    bucket: `${b.group} · ${b.window}`,
    group: b.group,
    window: b.window,
    remaining_ratio: b.remainingRatio,
    used: Math.round((1 - b.remainingRatio) * 1000) / 10,
    limit: 100,
    ...(b.resetAt !== null ? { resetAt: new Date(b.resetAt).toISOString(), reset_ms: b.resetAt } : {}),
  }));
}

function syncParsedQuotaToDeviceStore(
  deviceId: string,
  vendor: VendorId,
  parsed: QuotaInfo,
): void {
  if (parsed.dataSource === 'unavailable') return;
  const buckets = buildQuotaBucketsSnapshot(parsed);
  if (buckets.length === 0) return;
  acctUsageStore.recordDeviceQuota(
    deviceId,
    vendor,
    {
      providerId: 0,
      vendor,
      buckets,
      updatedAtMs: Date.now(),
      ...(parsed.dataSource === 'estimated' ? { staleError: '缓存快照' } : {}),
    },
    false,
  );
}

function syncParsedQuotaToAcctStore(vendor: VendorId, parsed: QuotaInfo): void {
  if (parsed.dataSource === 'unavailable' || !parsed.buckets || parsed.buckets.length === 0) return;
  const targetIds = new Set<number>();
  for (const p of acctUsageStore.providers) {
    if (p.vendor === vendor) targetIds.add(p.id);
  }
  for (const [idStr, snap] of Object.entries(acctUsageStore.quotaByProvider)) {
    if (snap && snap.vendor === vendor) targetIds.add(Number(idStr));
  }
  if (targetIds.size === 0) return;

  const buckets = buildQuotaBucketsSnapshot(parsed);
  const nextByProvider = { ...acctUsageStore.quotaByProvider };
  const now = Date.now();
  for (const providerId of targetIds) {
    nextByProvider[providerId] = {
      providerId,
      vendor,
      buckets,
      updatedAtMs: now,
      ...(parsed.dataSource === 'estimated' ? { staleError: '缓存快照' } : {}),
    };
  }
  acctUsageStore.quotaByProvider = nextByProvider;
}

export interface QuotaDisplayChannel {
  id: number;
  vendor: VendorId;
  label: string;
  active: boolean;
  healthy: boolean;
}

export function sortDesktopComputeNodes(nodes: readonly ClusterNode[]): ClusterNode[] {
  return [...nodes].sort((a, b) => {
    if (a.isLocal !== b.isLocal) return a.isLocal ? -1 : 1;
    if (a.online !== b.online) return a.online ? -1 : 1;
    return a.name.localeCompare(b.name);
  });
}

export function nodeHasEnabledHarness(node: ClusterNode): boolean {
  const caps = Object.values(node.harnessCaps ?? {});
  if (caps.length > 0) return caps.some((c) => c?.enabled === true);
  if (node.isLocal) {
    return Object.values(catalogStore.harnessDiag).some((d) =>
      Boolean(d && (d.ready || d.status === 'ok')),
    );
  }
  return false;
}

export function filterQuotaEligibleNodes(nodes: readonly ClusterNode[]): ClusterNode[] {
  return sortDesktopComputeNodes(
    nodes.filter(
      (n) =>
        n.online === true &&
        n.roleTier >= ROLE_TIER.LAPTOP &&
        n.deviceFormFactor === 'desktop' &&
        isNodeHarnessReady(n) &&
        nodeHasEnabledHarness(n),
    ),
  );
}

export function resolveQuotaChannelsForNode(node: ClusterNode | null): QuotaDisplayChannel[] {
  if (!node || node.isLocal) {
    const connCtx = {
      harnessDiag: catalogStore.harnessDiag,
      providers: acctUsageStore.providers,
      quotaByProvider: acctUsageStore.quotaByProvider,
      quotaByDeviceVendor: acctUsageStore.quotaByDevice[LOCAL_DEVICE_CACHE_KEY],
    };
    const out: QuotaDisplayChannel[] = [];
    let syntheticId = -1;
    for (const v of catalogStore.vendors) {
      if (v.reserved) continue;
      const conn = resolveVendorConnectionState(v.id, connCtx);
      if (!conn.activeForSelection) continue;
      const explicitProvs = acctUsageStore.providers.filter((p) => p.vendor === v.id);
      if (explicitProvs.length > 0) {
        const primary = explicitProvs.find((p) => p.active) ?? explicitProvs[0]!;
        out.push({
          id: primary.id,
          vendor: v.id,
          label: primary.label || '',
          active: primary.active || conn.cliReady,
          healthy: primary.healthy !== false,
        });
      } else {
        out.push({ id: syntheticId--, vendor: v.id, label: '', active: true, healthy: true });
      }
    }
    return out;
  }
  const cachedByDev = acctUsageStore.quotaByDevice[node.deviceId] ?? {};
  const swrSnap = getCachedQuotaSnapshot(node.deviceId);
  const out: QuotaDisplayChannel[] = [];
  let syntheticId = -100;
  for (const v of catalogStore.vendors) {
    if (v.reserved) continue;
    const enabled = node.harnessCaps?.[v.id]?.enabled === true;
    if (!enabled && !cachedByDev[v.id] && !swrSnap.quotasByVendor.has(v.id)) continue;
    out.push({ id: syntheticId--, vendor: v.id, label: '', active: true, healthy: node.online });
  }
  return out;
}

export function resolveQuotaInfoForChannel(
  prov: QuotaDisplayChannel,
  quotasByVendor: ReadonlyMap<VendorId, QuotaInfo>,
  isLocalTarget: boolean,
  activeDeviceId: string,
): QuotaInfo | undefined {
  const direct = quotasByVendor.get(prov.vendor);
  if (direct) return direct;
  const snap = isLocalTarget
    ? (acctUsageStore.quotaByProvider[prov.id] ??
      Object.values(acctUsageStore.quotaByProvider).find((q) => q.vendor === prov.vendor))
    : acctUsageStore.quotaByDevice[activeDeviceId]?.[prov.vendor];
  if (snap && snap.buckets.length > 0) {
    return (
      parseQuotaResponse(prov.vendor, {
        vendor: prov.vendor,
        valid: true,
        stale: Boolean(snap.staleError),
        buckets: snap.buckets,
      }) ?? undefined
    );
  }
  return undefined;
}

export async function syncVendorQuotas(
  vendors: readonly VendorId[],
  prevByVendor: ReadonlyMap<VendorId, QuotaInfo>,
  opts?: { force?: boolean; targetDeviceId?: string; isLocalDevice?: boolean },
): Promise<{
  quotasByVendor: Map<VendorId, QuotaInfo>;
  usageByVendor: Map<VendorId, VendorUsageSummary>;
  budgetLimitUsd: number;
  failedVendors: VendorId[];
  offline: boolean;
  deviceId: string;
}> {
  const nextQuotas = new Map<VendorId, QuotaInfo>(prevByVendor);
  const unique = Array.from(new Set(vendors));
  const force = opts?.force === true;
  const devId = (opts?.targetDeviceId ?? '').trim();
  const isLocal = opts?.isLocalDevice ?? (devId === '');
  const rpcTargetDeviceId = isLocal ? '' : devId;
  const cacheKey = devId || LOCAL_DEVICE_CACHE_KEY;
  const failedVendors: VendorId[] = [];
  let anyOffline = false;

  const [, usageRes, budgetRes] = await Promise.all([
    Promise.all(
      unique.map(async (vendor) => {
        const { res, primaryFailed } = await fetchSingleVendorQuota(vendor, force, rpcTargetDeviceId);
        if (!res) {
          failedVendors.push(vendor);
          return;
        }
        if (
          rpcTargetDeviceId &&
          typeof res.device_id === 'string' &&
          res.device_id.trim() &&
          res.device_id.trim() !== rpcTargetDeviceId
        ) {
          return;
        }
        const prev = prevByVendor.get(vendor);
        const prevValid = prev !== undefined && prev.dataSource !== 'unavailable';
        if (
          res.offline === true ||
          res.data_source === 'offline' ||
          res.error_code === 'DEVICE_OFFLINE'
        ) {
          anyOffline = true;
          acctUsageStore.setDeviceQuotaOffline(devId, true);
          if (prevValid) {
            nextQuotas.set(vendor, { ...prev, offline: true, dataSource: 'estimated' });
          }
          return;
        }
        const parsed = parseQuotaResponse(vendor, res);
        if (parsed && parsed.dataSource !== 'unavailable') {
          nextQuotas.set(vendor, parsed);
          syncParsedQuotaToDeviceStore(devId, vendor, parsed);
          if (isLocal) syncParsedQuotaToAcctStore(vendor, parsed);
          if (primaryFailed) failedVendors.push(vendor);
        } else if (prevValid) {
          failedVendors.push(vendor);
        } else if (parsed) {
          nextQuotas.set(vendor, parsed);
          if (primaryFailed) failedVendors.push(vendor);
        } else if (primaryFailed) {
          failedVendors.push(vendor);
        }
      }),
    ),
    isLocal
      ? rpcClient
          .call<{ turns?: RawUsageTurn[]; items?: RawUsageTurn[] }>('acct.usage.query', {})
          .catch(() => null)
      : Promise.resolve(null),
    isLocal
      ? rpcClient.call<RawBudgetItem>('acct.budget.get', {}).catch(() => null)
      : Promise.resolve(null),
    force && isLocal ? catalogStore.refreshCatalog().catch(() => undefined) : Promise.resolve(),
  ]);

  const turns = isLocal
    ? Array.isArray(usageRes?.turns)
      ? usageRes.turns
      : Array.isArray(usageRes?.items)
        ? usageRes.items
        : (acctUsageStore.usageRecords as unknown as RawUsageTurn[])
    : [];
  const b = budgetRes;
  const budgetLimitUsd = isLocal
    ? b
      ? Math.max(
          asFinite(b.daily_limit_usd ?? b.dailyLimitUsd),
          asFinite(b.project_limit_usd ?? b.projectLimitUsd),
          asFinite(b.block_usd),
          asFinite(b.warn_usd),
        )
      : acctUsageStore.budget.dailyLimitUsd
    : 0;

  const usageByVendor = aggregateVendorUsage(turns);
  const hasStaleVendor = unique.some((v) => nextQuotas.get(v)?.dataSource === 'estimated');
  const lastSyncedAtMs =
    !anyOffline && failedVendors.length === 0 && !hasStaleVendor ? Date.now() : 0;
  if (!anyOffline && failedVendors.length < unique.length) {
    acctUsageStore.setDeviceQuotaOffline(devId, false);
  }
  swrByDevice.set(cacheKey, {
    quotasByVendor: new Map(nextQuotas),
    usageByVendor: new Map(usageByVendor),
    budgetLimitUsd,
    lastSyncedAtMs,
    offline: anyOffline,
  });

  return {
    quotasByVendor: nextQuotas,
    usageByVendor,
    budgetLimitUsd,
    failedVendors,
    offline: anyOffline,
    deviceId: devId,
  };
}

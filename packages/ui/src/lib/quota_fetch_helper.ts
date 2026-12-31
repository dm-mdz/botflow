import { ROLE_TIER, type VendorId } from '@botflow/core/protocol';
import { resolveVendorConnectionState } from './vendor_connection';
import { callSettingsRpc } from '../bindings/actions/settings_rpc_actions';
import { acctUsageStore } from '../bindings/acct_usage.svelte';
import { catalogStore } from '../bindings/catalog.svelte';
import { isNodeHarnessReady, type ClusterNode } from '../bindings/cluster.svelte';
import {
  aggregateVendorUsage, extractBudgetLimit, isVendorId, parseQuotaResponse,
  type QuotaInfo, type RawQuotaRecord, type VendorUsageSummary,
} from './quota_pool_mapper';

export { formatCompactTokens } from './format';
export {
  computeQuotaCardDisplay, formatShortQuotaPoolLabel, getQuotaPoolRank,
  groupQuotaBuckets, resolvePrimaryQuotaBadge, shouldShowQuotaChannel, type PrimaryQuotaBadge,
} from './quota_display_format';
export {
  aggregateVendorUsage, formatResetTime, isCodexNo5hPlan, normalizeQuotaWindowLabel,
  parseQuotaBuckets, parseQuotaResponse, type QuotaBucketDisplay, type QuotaBucketGroupDisplay,
  type QuotaCardDisplay, type QuotaInfo, type VendorUsageSummary,
} from './quota_pool_mapper';

export const QUOTA_CACHE_TTL_MS = 45_000;
export const QUOTA_REFRESH_MIN_SPIN_MS = 720;
const LOCAL_KEY = '__local__';
export const delayMs = (ms: number): Promise<void> => new Promise((r) => setTimeout(r, ms));
export interface QuotaDisplayChannel { id: number; vendor: VendorId; label: string; active: boolean; healthy: boolean }
interface DeviceCacheEntry { quotasByVendor: Map<VendorId, QuotaInfo>; usageByVendor: Map<VendorId, VendorUsageSummary>; budgetLimitUsd: number; lastSyncedAtMs: number; offline: boolean }
const cacheByDevice = new Map<string, DeviceCacheEntry>();

export function getCachedQuotaSnapshot(deviceId = '') {
  const key = deviceId.trim() || LOCAL_KEY;
  const entry = cacheByDevice.get(key);
  const quotasByVendor = new Map<VendorId, QuotaInfo>(entry?.quotasByVendor ?? []);
  for (const [v, snap] of Object.entries(acctUsageStore.quotaByDevice[key] ?? {})) {
    if (isVendorId(v) && snap?.info) quotasByVendor.set(v, snap.info);
  }
  const lastSyncedAtMs = entry?.lastSyncedAtMs ?? 0;
  return {
    quotasByVendor, usageByVendor: new Map<VendorId, VendorUsageSummary>(entry?.usageByVendor ?? []),
    budgetLimitUsd: entry?.budgetLimitUsd ?? 0, lastSyncedAtMs,
    offline: entry?.offline ?? Boolean(acctUsageStore.quotaOfflineByDevice[key]),
    isStale: lastSyncedAtMs === 0 || Date.now() - lastSyncedAtMs > QUOTA_CACHE_TTL_MS,
  };
}

export function clearQuotaSwrCache(deviceId?: string): void {
  if (typeof deviceId === 'string') cacheByDevice.delete(deviceId.trim() || LOCAL_KEY);
  else cacheByDevice.clear();
}

export const sortDesktopComputeNodes = (nodes: readonly ClusterNode[]): ClusterNode[] =>
  [...nodes].sort((a, b) =>
    a.isLocal !== b.isLocal ? (a.isLocal ? -1 : 1) : a.online !== b.online ? (a.online ? -1 : 1) : a.name.localeCompare(b.name),
  );

export function nodeHasEnabledHarness(node: ClusterNode): boolean {
  const caps = Object.values(node.harnessCaps ?? {});
  return caps.length > 0
    ? caps.some((c) => c?.enabled === true)
    : node.isLocal && Object.values(catalogStore.harnessDiag).some((d) => Boolean(d && (d.ready || d.status === 'ok')));
}

export const filterQuotaEligibleNodes = (nodes: readonly ClusterNode[]): ClusterNode[] =>
  sortDesktopComputeNodes(
    nodes.filter((n) => n.online && n.roleTier >= ROLE_TIER.LAPTOP && n.deviceFormFactor === 'desktop' && isNodeHarnessReady(n) && nodeHasEnabledHarness(n)),
  );

export function resolveQuotaChannelsForNode(node: ClusterNode | null): QuotaDisplayChannel[] {
  const out: QuotaDisplayChannel[] = [];
  if (!node || node.isLocal) {
    const connCtx = { harnessDiag: catalogStore.harnessDiag, providers: acctUsageStore.providers, quotaByProvider: acctUsageStore.quotaByProvider, quotaByDeviceVendor: acctUsageStore.quotaByDevice[LOCAL_KEY] };
    let synId = -1;
    for (const v of catalogStore.vendors) {
      if (v.reserved) continue;
      const conn = resolveVendorConnectionState(v.id, connCtx);
      if (!conn.activeForSelection) continue;
      const provs = acctUsageStore.providers.filter((p) => p.vendor === v.id);
      const primary = provs.find((p) => p.active) ?? provs[0];
      out.push(primary ? { id: primary.id, vendor: v.id, label: primary.label || '', active: primary.active || conn.cliReady, healthy: primary.healthy !== false } : { id: synId--, vendor: v.id, label: '', active: true, healthy: true });
    }
    return out;
  }
  const cached = acctUsageStore.quotaByDevice[node.deviceId] ?? {};
  const swrSnap = getCachedQuotaSnapshot(node.deviceId);
  let synId = -100;
  for (const v of catalogStore.vendors) {
    if (!v.reserved && (node.harnessCaps?.[v.id]?.enabled === true || cached[v.id] || swrSnap.quotasByVendor.has(v.id))) {
      out.push({ id: synId--, vendor: v.id, label: '', active: true, healthy: node.online });
    }
  }
  return out;
}

export function resolveQuotaInfoForChannel(
  prov: QuotaDisplayChannel, quotasByVendor: ReadonlyMap<VendorId, QuotaInfo>, isLocalTarget: boolean, activeDeviceId: string,
): QuotaInfo | undefined {
  const devSnap = acctUsageStore.quotaByDevice[isLocalTarget ? LOCAL_KEY : activeDeviceId]?.[prov.vendor];
  const direct = quotasByVendor.get(prov.vendor);
  if (devSnap?.info) return direct?.offline ? { ...devSnap.info, offline: true, dataSource: 'estimated' } : devSnap.info;
  if (direct) return direct;
  const snap = isLocalTarget
    ? (acctUsageStore.quotaByProvider[prov.id] ?? Object.values(acctUsageStore.quotaByProvider).find((q) => q.vendor === prov.vendor))
    : devSnap;
  return snap?.buckets.length ? (parseQuotaResponse(prov.vendor, { vendor: prov.vendor, valid: true, stale: Boolean(snap.staleError), buckets: snap.buckets }) ?? undefined) : undefined;
}

async function fetchQuotaBatch(vendors: readonly VendorId[], force: boolean, rpcTarget: string) {
  const rpc = force ? 'acct.quota.probe' : 'acct.quota.get';
  const targetField = rpcTarget ? { target_device_id: rpcTarget } : {};
  const res = await callSettingsRpc<RawQuotaRecord>(rpc, { vendor: 'all', force, ...targetField }).catch(() => null);
  if (!res) return { items: [] as RawQuotaRecord[], batchOffline: false, batchThrottled: false, batchInFlight: false, batchRetryAfterMs: 0, failed: true };
  const batchThrottled = res.throttled === true;
  const batchInFlight = res.in_flight === true;
  const batchRetryAfterMs = Math.max(0, Number(res.retry_after_ms ?? 0) || 0);
  if (Array.isArray(res.items)) return { items: res.items as RawQuotaRecord[], batchOffline: res.offline === true, batchThrottled, batchInFlight, batchRetryAfterMs, failed: false };
  if (res.offline === true || res.data_source === 'offline' || res.error_code === 'DEVICE_OFFLINE') return { items: [res], batchOffline: true, batchThrottled, batchInFlight, batchRetryAfterMs, failed: false };
  if (vendors.length === 1) return { items: [{ ...res, vendor: res.vendor ?? vendors[0] }], batchOffline: false, batchThrottled, batchInFlight, batchRetryAfterMs, failed: false };
  const skipFirst = res.valid === false && isVendorId(res.vendor) ? res.vendor : null;
  const rem = skipFirst ? vendors.filter((v) => v !== skipFirst) : vendors;
  const single = await Promise.all(rem.map((vendor) => callSettingsRpc<RawQuotaRecord>(rpc, { vendor, force, ...targetField }).catch(() => null)));
  const items = [...(skipFirst ? [res] : []), ...single.filter((r): r is RawQuotaRecord => r !== null)];
  return { items, batchOffline: false, batchThrottled, batchInFlight, batchRetryAfterMs, failed: items.length === 0 };
}

export async function syncVendorQuotas(
  vendors: readonly VendorId[], prevByVendor: ReadonlyMap<VendorId, QuotaInfo>,
  opts?: { force?: boolean; targetDeviceId?: string; isLocalDevice?: boolean },
) {
  const unique = Array.from(new Set(vendors));
  const vendorSet = new Set<VendorId>(unique);
  const force = opts?.force === true;
  const devId = (opts?.targetDeviceId ?? '').trim();
  const isLocal = opts?.isLocalDevice ?? devId === '';
  const rpcTarget = isLocal ? '' : devId;
  const nextQuotas = new Map<VendorId, QuotaInfo>(prevByVendor);
  const failedVendors: VendorId[] = [];
  const dayStart = new Date();
  dayStart.setHours(0, 0, 0, 0);
  const [batch, usageRes, budgetRes] = await Promise.all([
    fetchQuotaBatch(unique, force, rpcTarget),
    isLocal
      ? callSettingsRpc<{ by_vendor?: RawQuotaRecord[]; turns?: RawQuotaRecord[]; items?: RawQuotaRecord[] }>(
          'acct.usage.query', { since_ms: dayStart.getTime(), tz_offset_min: -new Date().getTimezoneOffset(), limit: 1 },
        ).catch(() => null)
      : Promise.resolve(null),
    isLocal ? callSettingsRpc<RawQuotaRecord>('acct.budget.get', {}).catch(() => null) : Promise.resolve(null),
    force && isLocal ? catalogStore.refreshCatalog().catch(() => undefined) : Promise.resolve(),
  ]);
  let anyOffline = batch.batchOffline;
  let anyThrottled = batch.batchThrottled;
  let anyInFlight = batch.batchInFlight;
  let maxRetryAfterMs = batch.batchRetryAfterMs;
  if (batch.failed) failedVendors.push(...unique);
  for (const item of batch.failed ? [] : batch.items) {
    if (rpcTarget && typeof item.device_id === 'string' && item.device_id.trim() && item.device_id.trim() !== rpcTarget) continue;
    const v = isVendorId(item.vendor) ? item.vendor : unique.length === 1 ? unique[0] : null;
    if (!v || !vendorSet.has(v)) continue;
    if (item.throttled === true) anyThrottled = true;
    if (item.in_flight === true) anyInFlight = true;
    const itemRetryMs = Math.max(0, Number(item.retry_after_ms ?? 0) || 0);
    if (itemRetryMs > maxRetryAfterMs) maxRetryAfterMs = itemRetryMs;
    const prev = prevByVendor.get(v);
    const prevValid = prev !== undefined && prev.dataSource !== 'unavailable';
    if (item.offline === true || item.data_source === 'offline' || item.error_code === 'DEVICE_OFFLINE') {
      anyOffline = true;
      if (prevValid) nextQuotas.set(v, { ...prev, offline: true, dataSource: 'estimated' });
      continue;
    }
    const parsed = parseQuotaResponse(v, item);
    if (parsed && parsed.dataSource !== 'unavailable') {
      nextQuotas.set(v, parsed);
      acctUsageStore.syncQuotaInfo(devId, v, parsed, isLocal);
    } else if (item.throttled === true || item.in_flight === true) {
      if (prevValid) nextQuotas.set(v, { ...prev, ...(item.throttled === true ? { throttled: true } : {}), ...(item.in_flight === true ? { inFlight: true } : {}) });
    } else if (prevValid && force) failedVendors.push(v);
    else if (parsed) nextQuotas.set(v, parsed);
  }
  if (anyOffline) acctUsageStore.setDeviceQuotaOffline(devId, true);
  else if (!batch.failed) acctUsageStore.setDeviceQuotaOffline(devId, false);
  const turns = isLocal ? (Array.isArray(usageRes?.turns) ? usageRes.turns : Array.isArray(usageRes?.items) ? usageRes.items : (acctUsageStore.usageRecords as unknown as RawQuotaRecord[])) : [];
  const budgetLimitUsd = isLocal ? extractBudgetLimit(budgetRes, acctUsageStore.budget.dailyLimitUsd) : 0;
  const usageByVendor = aggregateVendorUsage(turns, isLocal ? usageRes?.by_vendor : undefined);
  cacheByDevice.set(devId || LOCAL_KEY, {
    quotasByVendor: new Map(nextQuotas), usageByVendor: new Map(usageByVendor), budgetLimitUsd,
    lastSyncedAtMs: !anyOffline && failedVendors.length === 0 ? Date.now() : 0, offline: anyOffline,
  });
  return { quotasByVendor: nextQuotas, usageByVendor, budgetLimitUsd, failedVendors, offline: anyOffline, throttled: anyThrottled, inFlight: anyInFlight, retryAfterMs: maxRetryAfterMs, deviceId: devId };
}

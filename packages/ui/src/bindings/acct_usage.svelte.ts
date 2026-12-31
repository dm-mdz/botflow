import type { VendorId } from '@botflow/core/protocol';
import { rpcClient } from '../rpc/client';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { clusterStore } from './cluster.svelte';
import { buildQuotaSnapshotBuckets, isVendorId, parseQuotaResponse, type QuotaInfo } from '../lib/quota_pool_mapper';
import {
  DEFAULT_BUDGET_POLICY, DEFAULT_PROXY_CONFIG, mergeBudgetResponse, normalizeProvider,
  normalizeProxyConfig, normalizeProxyUpstream, normalizeUsageRecords,
  type BudgetPolicy, type EnvConflictItem, type ExternalAssetItem, type ProviderAccount,
  type ProviderProbeInfo, type ProxyConfigState, type ProxyUpstreamItem,
  type ProxyUpstreamTestResult, type QuotaBucket, type QuotaSnapshot, type UsageRecord,
} from './acct_usage_helpers';
import {
  buildProxyConfigSetParams, testProxyUpstreamRpc, upsertExternalAssetRpc, upsertProxyUpstreamRpc,
} from './acct_proxy_asset_ops';

export {
  normalizeProxyAuthMode, normalizeProxyProtocol, toWireProxyAuthMode, toWireProxyProtocol,
} from './acct_usage_helpers';
export type {
  BudgetPolicy, EnvConflictItem, ExternalAssetItem, ProviderAccount, ProviderProbeInfo,
  ProxyAuthMode, ProxyCbState, ProxyConfigState, ProxyProtocol, ProxyUpstreamItem,
  ProxyUpstreamTestResult, QuotaBucket, QuotaSnapshot, UsageRecord,
} from './acct_usage_helpers';

const LOCAL_QUOTA_KEY = '__local__';

class AcctUsageStore {
  providers = $state<ProviderAccount[]>([]);
  probesByProvider = $state<Record<number, ProviderProbeInfo>>({});
  quotaByProvider = $state<Record<number, QuotaSnapshot>>({});
  selectedQuotaDeviceId = $state<string>('');
  quotaByDevice = $state<Record<string, Record<string, QuotaSnapshot>>>({});
  quotaOfflineByDevice = $state<Record<string, boolean>>({});
  usageRecords = $state<UsageRecord[]>([]);
  budget = $state<BudgetPolicy>({ ...DEFAULT_BUDGET_POLICY });
  proxyEnabled = $state<boolean>(false);
  proxyListenPort = $state<number>(0);
  proxyConfig = $state<ProxyConfigState>({ ...DEFAULT_PROXY_CONFIG });
  proxyLoading = $state<boolean>(false);
  proxyLoaded = $state<boolean>(false);
  proxyError = $state<string | null>(null);
  proxyUpstreams = $state<ProxyUpstreamItem[]>([]);
  outboundProxyUrl = $state<string>('');
  envConflicts = $state<EnvConflictItem[]>([]);
  assets = $state<ExternalAssetItem[]>([]);
  private unsubAcct: (() => void) | null = null;

  setProbe(info: ProviderProbeInfo): void {
    this.probesByProvider = { ...this.probesByProvider, [info.providerId]: info };
  }

  setSelectedQuotaDevice(deviceId: string): void {
    this.selectedQuotaDeviceId = deviceId.trim();
  }

  recordDeviceQuota(deviceId: string, vendor: VendorId, snap: QuotaSnapshot, offline = false): void {
    const key = deviceId.trim() || LOCAL_QUOTA_KEY;
    this.quotaByDevice = { ...this.quotaByDevice, [key]: { ...(this.quotaByDevice[key] ?? {}), [vendor]: snap } };
    this.quotaOfflineByDevice = { ...this.quotaOfflineByDevice, [key]: offline };
  }

  setDeviceQuotaOffline(deviceId: string, offline: boolean): void {
    this.quotaOfflineByDevice = { ...this.quotaOfflineByDevice, [deviceId.trim() || LOCAL_QUOTA_KEY]: offline };
  }

  syncQuotaInfo(
    deviceId: string, vendor: VendorId, parsed: QuotaInfo, isLocal: boolean, explicitProviderId?: number,
  ): QuotaSnapshot | null {
    if (parsed.dataSource === 'unavailable') return null;
    const buckets = buildQuotaSnapshotBuckets(parsed) as unknown as QuotaBucket[];
    if (buckets.length === 0) return null;
    const snap: QuotaSnapshot = {
      providerId: explicitProviderId ?? 0, vendor, buckets, updatedAtMs: Date.now(), info: parsed,
      ...(parsed.dataSource === 'estimated' ? { staleError: '缓存快照' } : {}),
    };
    this.recordDeviceQuota(deviceId, vendor, snap, false);
    if (isLocal) {
      const targetIds = new Set<number>(explicitProviderId !== undefined ? [explicitProviderId] : []);
      for (const p of this.providers) if (p.vendor === vendor) targetIds.add(p.id);
      for (const [idStr, ex] of Object.entries(this.quotaByProvider)) if (ex?.vendor === vendor) targetIds.add(Number(idStr));
      if (targetIds.size > 0) {
        const nextByProvider = { ...this.quotaByProvider };
        for (const pid of targetIds) nextByProvider[pid] = { ...snap, providerId: pid };
        this.quotaByProvider = nextByProvider;
      }
    }
    return snap;
  }

  ingestQuotaPush(payload: Record<string, unknown>, rawEvent?: string): boolean {
    const ev = String(rawEvent ?? payload.event ?? '');
    const isPeer = ev === 'peer.acct.quota.updated' || payload.event === 'peer.acct.quota.updated';
    const isQuotaEv = isPeer || ev === 'acct.quota.updated' || (typeof payload.vendor === 'string' && Array.isArray(payload.buckets));
    if (!isQuotaEv || !isVendorId(payload.vendor)) return false;
    const pushDevId = typeof payload.device_id === 'string' ? payload.device_id.trim() : '';
    const localId = clusterStore.status.localDeviceId || clusterStore.nodes.find((n) => n.isLocal)?.deviceId || '';
    const isRemote =
      isPeer || Boolean(pushDevId && ((localId && pushDevId !== localId) || clusterStore.nodes.some((n) => n.deviceId === pushDevId && !n.isLocal)));
    if (isRemote && !pushDevId) return true;
    const devId = isRemote ? pushDevId : '';
    const parsed = parseQuotaResponse(payload.vendor, payload);
    if (!parsed) return true;
    if (parsed.offline) this.setDeviceQuotaOffline(devId, true);
    else if (parsed.dataSource !== 'unavailable') this.syncQuotaInfo(devId, payload.vendor, parsed, !isRemote);
    else if (!parsed.throttled && !parsed.inFlight) this.setDeviceQuotaOffline(devId, false);
    return true;
  }

  init(): void {
    if (!this.unsubAcct) {
      this.unsubAcct = pushRouter.onTopic(TOPICS.TOPIC_ACCT, (payload, raw) => {
        if (!this.ingestQuotaPush(payload, raw.event)) void this.refreshProviders().catch(() => {});
      });
    }
  }

  async refreshProviders(): Promise<void> {
    const res = await rpcClient.call<{ providers?: Record<string, unknown>[]; items?: Record<string, unknown>[] }>('acct.provider.list', {});
    const rawList = Array.isArray(res?.providers) ? res.providers : Array.isArray(res?.items) ? res.items : [];
    this.providers = rawList.map((entry) => normalizeProvider(entry ?? {}));
  }

  async refreshAll(projId?: number): Promise<void> {
    await Promise.allSettled([this.refreshProviders(), this.refreshUsageAndBudget(projId), this.refreshAssets()]);
  }

  async upsertProvider(input: { id?: number; vendor: VendorId; label: string; name?: string; baseUrl?: string; apiKey: string }): Promise<void> {
    const displayName = (input.name ?? input.label).trim();
    const apiKey = (input.apiKey ?? '').trim();
    await rpcClient.callSensitive('acct.provider.upsert', {
      ...(input.id ? { id: input.id } : {}), vendor: input.vendor, name: displayName, label: displayName,
      base_url: input.baseUrl ?? '', ...(apiKey ? { api_key: apiKey } : {}),
    });
    await this.refreshProviders();
  }

  async activateProvider(providerId: number, vendor: VendorId, projId = 0, botId = 0): Promise<void> {
    await rpcClient.call('acct.provider.activate', { id: providerId, vendor, proj_id: projId, bot_id: botId });
    this.providers = this.providers.map((p) => (p.vendor === vendor ? { ...p, active: p.id === providerId } : p));
  }

  async deleteProvider(providerId: number, vendor: VendorId): Promise<void> {
    await rpcClient.call('acct.provider.delete', { id: providerId, vendor });
    this.providers = this.providers.filter((p) => p.id !== providerId);
  }

  async refreshQuota(providerId: number, vendor: VendorId, targetDeviceId = ''): Promise<QuotaSnapshot | null> {
    const devId = targetDeviceId.trim();
    const devKey = devId || LOCAL_QUOTA_KEY;
    const prev = devId ? this.quotaByDevice[devKey]?.[vendor] : this.quotaByProvider[providerId];
    try {
      const res = await rpcClient.call<Record<string, unknown>>('acct.quota.probe', {
        provider_id: providerId, vendor, ...(devId ? { target_device_id: devId } : {}),
      });
      if (res.offline === true) {
        this.setDeviceQuotaOffline(devId, true);
        return prev ?? null;
      }
      const parsed = parseQuotaResponse(vendor, res);
      return parsed && parsed.dataSource !== 'unavailable' ? this.syncQuotaInfo(devId, vendor, parsed, !devId, providerId) : (prev ?? null);
    } catch (err) {
      if (!prev) return null;
      const rawErr = err instanceof Error ? err.message : '';
      const staleSnap: QuotaSnapshot = { ...prev, staleError: rawErr && !/DM_|BF_/i.test(rawErr) ? rawErr : '配额刷新失败，保留上次有效快照' };
      if (devId) this.recordDeviceQuota(devId, vendor, staleSnap, this.quotaOfflineByDevice[devKey] ?? false);
      else this.quotaByProvider = { ...this.quotaByProvider, [providerId]: staleSnap };
      return staleSnap;
    }
  }

  async refreshUsageAndBudget(projId?: number): Promise<void> {
    const [uRes, bRes] = await Promise.all([
      rpcClient.call<{ turns?: Record<string, unknown>[]; items?: Record<string, unknown>[] }>('acct.usage.query', projId ? { proj_id: projId } : {}),
      rpcClient.call<Record<string, unknown>>('acct.budget.get', projId ? { scope_type: 'proj', scope_id: projId, period: 'daily' } : { scope_type: 'global', scope_id: 0, period: 'daily' }),
    ]);
    this.usageRecords = normalizeUsageRecords(Array.isArray(uRes?.turns) ? uRes.turns : Array.isArray(uRes?.items) ? uRes.items : []);
    if (bRes && typeof bRes === 'object') this.budget = mergeBudgetResponse(this.budget, bRes);
  }

  async saveBudget(next: BudgetPolicy): Promise<void> {
    const wireScope = (next.scopeType ?? 'global') === 'daily_global' ? 'global' : (next.scopeType ?? 'global');
    const blockUsd = next.blockUsd ?? next.dailyLimitUsd ?? 0;
    const warnUsd = next.warnUsd ?? (blockUsd > 0 ? Math.round(blockUsd * 0.8 * 100) / 100 : 0);
    const warnTokens = next.warnTokens ?? 0;
    const enabled = next.enabled ?? next.blockOnExceed ?? true;
    await rpcClient.call('acct.budget.set', {
      scope_type: wireScope, scope_id: next.scopeId ?? 0, period: next.period ?? 'daily',
      warn_usd: warnUsd, block_usd: blockUsd, warn_tokens: warnTokens, enabled,
    });
    this.budget = { ...next, warnUsd, blockUsd, warnTokens, enabled, blockOnExceed: enabled };
  }

  async refreshProxyPool(): Promise<void> {
    this.proxyLoading = true;
    this.proxyError = null;
    try {
      const [st, list] = await Promise.all([
        rpcClient.call<Record<string, unknown>>('proxy.status', {}),
        rpcClient.call<{ items?: Record<string, unknown>[]; upstreams?: Record<string, unknown>[] }>('proxy.upstream.list', {}),
      ]);
      const nextCfg = normalizeProxyConfig(st, this.proxyConfig, this.proxyListenPort);
      this.proxyEnabled = nextCfg.enabled;
      this.proxyListenPort = nextCfg.listenPort;
      this.proxyConfig = nextCfg;
      const rawItems = Array.isArray(list?.items) ? list.items : Array.isArray(list?.upstreams) ? list.upstreams : [];
      this.proxyUpstreams = rawItems.map((raw) => normalizeProxyUpstream(raw));
      this.proxyLoaded = true;
    } catch (err) {
      this.proxyError = err instanceof Error ? err.message : '读取聚合代理状态失败';
      throw err;
    } finally {
      this.proxyLoading = false;
    }
  }

  async setProxyConfig(enabled: boolean, listenPort?: number, extra?: Partial<Omit<ProxyConfigState, 'enabled' | 'listenPort' | 'listening'>>): Promise<void> {
    const nextPort = listenPort ?? this.proxyListenPort;
    const { params, nextCfg } = buildProxyConfigSetParams(enabled, nextPort, this.proxyConfig, extra);
    await rpcClient.call('proxy.config.set', params);
    this.proxyEnabled = enabled;
    this.proxyListenPort = nextPort;
    this.proxyConfig = nextCfg;
  }

  async upsertProxyUpstream(input: Parameters<typeof upsertProxyUpstreamRpc>[0]): Promise<void> {
    await upsertProxyUpstreamRpc(input);
    await this.refreshProxyPool().catch(() => undefined);
  }

  testProxyUpstream(input: Parameters<typeof testProxyUpstreamRpc>[0]): Promise<ProxyUpstreamTestResult> {
    return testProxyUpstreamRpc(input);
  }

  async deleteProxyUpstream(id: number): Promise<void> {
    await rpcClient.call('proxy.upstream.delete', { id });
    this.proxyUpstreams = this.proxyUpstreams.filter((u) => u.id !== id);
  }

  async resetProxyHealth(id?: number): Promise<number> {
    const res = await rpcClient.call<{ reset?: number }>('proxy.health.reset', id ? { id } : {});
    this.proxyUpstreams = this.proxyUpstreams.map((u) =>
      id === undefined || u.id === id ? { ...u, healthy: true, cbState: 'closed', consecFails: 0 } : u,
    );
    return Number(res?.reset ?? (id !== undefined ? 1 : this.proxyUpstreams.length));
  }

  async loadOutboundProxy(): Promise<string> {
    const res = await rpcClient.call<{ url?: string; proxy_url?: string }>('acct.proxy.get', {});
    this.outboundProxyUrl = String(res.url ?? res.proxy_url ?? '');
    return this.outboundProxyUrl;
  }

  async setOutboundProxy(url: string, password: string): Promise<void> {
    await rpcClient.callSensitive('acct.proxy.set', { url, password });
    this.outboundProxyUrl = url;
  }

  async refreshEnvConflicts(): Promise<void> {
    this.envConflicts = (await rpcClient.call<{ conflicts?: EnvConflictItem[] }>('acct.env.check', {})).conflicts ?? [];
  }

  async refreshAssets(): Promise<void> {
    this.assets = (await rpcClient.call<{ items?: ExternalAssetItem[] }>('acct.asset.list', {})).items ?? [];
  }

  async upsertAsset(input: { id?: number; kind: ExternalAssetItem['kind']; name: string; description: string; configSummary: string }): Promise<ExternalAssetItem> {
    const existingAssigned = this.assets.find((a) => a.id === input.id)?.assignedBotIds ?? [];
    const item = await upsertExternalAssetRpc(input, existingAssigned);
    const idx = this.assets.findIndex((a) => a.id === item.id);
    if (idx >= 0) this.assets[idx] = item;
    else this.assets = [item, ...this.assets];
    return item;
  }

  async toggleAssetAssign(assetId: number, botId: number, assign: boolean): Promise<void> {
    await rpcClient.call(assign ? 'acct.asset.assign' : 'acct.asset.unassign', { asset_id: assetId, bot_id: botId });
    this.assets = this.assets.map((a) => {
      if (a.id !== assetId) return a;
      const set = new Set(a.assignedBotIds);
      if (assign) set.add(botId);
      else set.delete(botId);
      return { ...a, assignedBotIds: [...set] };
    });
  }

  async deleteAsset(assetId: number): Promise<void> {
    await rpcClient.call('acct.asset.delete', { asset_id: assetId });
    this.assets = this.assets.filter((a) => a.id !== assetId);
  }
}

export const acctUsageStore = new AcctUsageStore();

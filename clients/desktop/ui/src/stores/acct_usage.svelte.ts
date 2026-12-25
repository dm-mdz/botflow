import type { VendorId } from '../gen/vendors.gen';
import { rpcClient } from '../rpc/client';
import { pushRouter, TOPICS } from '../rpc/push_router';
import {
  mergeBudgetResponse,
  normalizeProvider,
  normalizeProxyConfig,
  normalizeProxyUpstream,
  normalizeUsageRecords,
  type BudgetPolicy,
  type EnvConflictItem,
  type ExternalAssetItem,
  type ProviderAccount,
  type ProviderProbeInfo,
  type ProxyAuthMode,
  type ProxyConfigState,
  type ProxyUpstreamItem,
  type ProxyUpstreamTestResult,
  type QuotaBucket,
  type QuotaSnapshot,
  type UsageRecord,
} from './acct_usage_helpers';

export type {
  BudgetPolicy,
  EnvConflictItem,
  ExternalAssetItem,
  ProviderAccount,
  ProviderProbeInfo,
  ProxyAuthMode,
  ProxyCbState,
  ProxyConfigState,
  ProxyUpstreamItem,
  ProxyUpstreamTestResult,
  QuotaBucket,
  QuotaSnapshot,
  UsageRecord,
} from './acct_usage_helpers';

class AcctUsageStore {
  providers = $state<ProviderAccount[]>([]);
  probesByProvider = $state<Record<number, ProviderProbeInfo>>({});
  quotaByProvider = $state<Record<number, QuotaSnapshot>>({});
  selectedQuotaDeviceId = $state<string>('');
  quotaByDevice = $state<Record<string, Record<string, QuotaSnapshot>>>({});
  quotaOfflineByDevice = $state<Record<string, boolean>>({});
  usageRecords = $state<UsageRecord[]>([]);
  budget = $state<BudgetPolicy>({
    dailyLimitUsd: 20,
    projectLimitUsd: 100,
    currentDailyUsd: 0,
    currentProjectUsd: 0,
    blockOnExceed: true,
  });
  proxyEnabled = $state<boolean>(false);
  proxyListenPort = $state<number>(0);
  proxyConfig = $state<ProxyConfigState>({
    enabled: false,
    listenPort: 0,
    listening: false,
    defaultCbFails: 3,
    defaultCbCooldownMs: 30000,
    failoverOn429: true,
    failoverOn5xx: true,
    maxFailoverHops: 2,
  });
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

  recordDeviceQuota(
    deviceId: string,
    vendor: VendorId,
    snap: QuotaSnapshot,
    offline = false,
  ): void {
    const key = deviceId.trim() || '__local__';
    this.quotaByDevice = {
      ...this.quotaByDevice,
      [key]: { ...(this.quotaByDevice[key] ?? {}), [vendor]: snap },
    };
    this.quotaOfflineByDevice = { ...this.quotaOfflineByDevice, [key]: offline };
  }

  setDeviceQuotaOffline(deviceId: string, offline: boolean): void {
    const key = deviceId.trim() || '__local__';
    this.quotaOfflineByDevice = { ...this.quotaOfflineByDevice, [key]: offline };
  }

  init(): void {
    if (!this.unsubAcct) {
      this.unsubAcct = pushRouter.onTopic(TOPICS.TOPIC_ACCT, () => {
        void this.refreshProviders().catch(() => {});
      });
    }
  }

  async refreshProviders(): Promise<void> {
    const res = await rpcClient.call<{
      providers?: Record<string, unknown>[];
      items?: Record<string, unknown>[];
    }>('acct.provider.list', {});
    const rawList = Array.isArray(res?.providers)
      ? res.providers
      : Array.isArray(res?.items)
        ? res.items
        : [];
    this.providers = rawList.map((entry) => normalizeProvider(entry ?? {}));
  }

  async refreshAll(projId?: number): Promise<void> {
    await Promise.allSettled([
      this.refreshProviders(),
      this.refreshUsageAndBudget(projId),
      this.refreshAssets(),
    ]);
  }

  async upsertProvider(input: {
    id?: number;
    vendor: VendorId;
    label: string;
    name?: string;
    baseUrl?: string;
    apiKey: string;
  }): Promise<void> {
    const displayName = (input.name ?? input.label).trim();
    const apiKey = (input.apiKey ?? '').trim();
    await rpcClient.callSensitive('acct.provider.upsert', {
      ...(input.id ? { id: input.id } : {}),
      vendor: input.vendor,
      name: displayName,
      label: displayName,
      base_url: input.baseUrl ?? '',
      ...(apiKey ? { api_key: apiKey } : {}),
    });
    await this.refreshProviders();
  }

  async activateProvider(providerId: number, vendor: VendorId, projId = 0, botId = 0): Promise<void> {
    await rpcClient.call('acct.provider.activate', {
      id: providerId,
      vendor,
      proj_id: projId,
      bot_id: botId,
    });
    this.providers = this.providers.map((p) =>
      p.vendor === vendor ? { ...p, active: p.id === providerId } : p,
    );
  }

  async deleteProvider(providerId: number, vendor: VendorId): Promise<void> {
    await rpcClient.call('acct.provider.delete', { id: providerId, vendor });
    this.providers = this.providers.filter((p) => p.id !== providerId);
  }

  async refreshQuota(
    providerId: number,
    vendor: VendorId,
    targetDeviceId = '',
  ): Promise<QuotaSnapshot | null> {
    const devId = targetDeviceId.trim();
    const devKey = devId || '__local__';
    try {
      const res = await rpcClient.call<{
        buckets?: QuotaBucket[];
        offline?: boolean;
        device_id?: string;
      }>('acct.quota.probe', {
        provider_id: providerId,
        vendor,
        ...(devId ? { target_device_id: devId } : {}),
      });
      if (res.offline === true) {
        this.setDeviceQuotaOffline(devId, true);
        return this.quotaByDevice[devKey]?.[vendor] ?? (!devId ? (this.quotaByProvider[providerId] ?? null) : null);
      }
      const snap: QuotaSnapshot = {
        providerId,
        vendor,
        buckets: res.buckets ?? [],
        updatedAtMs: Date.now(),
      };
      this.recordDeviceQuota(devId, vendor, snap, false);
      if (!devId) {
        this.quotaByProvider = { ...this.quotaByProvider, [providerId]: snap };
      }
      return snap;
    } catch (err) {
      const prev = devId ? this.quotaByDevice[devKey]?.[vendor] : this.quotaByProvider[providerId];
      if (prev) {
        const rawErr = err instanceof Error ? err.message : '';
        const safeErr =
          rawErr && !/DM_|BF_/i.test(rawErr) ? rawErr : '配额刷新失败，保留上次有效快照';
        const staleSnap: QuotaSnapshot = { ...prev, staleError: safeErr };
        if (devId) {
          this.recordDeviceQuota(devId, vendor, staleSnap, this.quotaOfflineByDevice[devKey] ?? false);
          return staleSnap;
        }
        this.quotaByProvider = { ...this.quotaByProvider, [providerId]: staleSnap };
        return staleSnap;
      }
      return null;
    }
  }

  async refreshUsageAndBudget(projId?: number): Promise<void> {
    const [uRes, bRes] = await Promise.all([
      rpcClient.call<{ turns?: Record<string, unknown>[]; items?: Record<string, unknown>[] }>(
        'acct.usage.query',
        projId ? { proj_id: projId } : {},
      ),
      rpcClient.call<Record<string, unknown>>(
        'acct.budget.get',
        projId
          ? { scope_type: 'proj', scope_id: projId, period: 'daily' }
          : { scope_type: 'global', scope_id: 0, period: 'daily' },
      ),
    ]);
    const rawTurns = Array.isArray(uRes?.turns)
      ? uRes.turns
      : Array.isArray(uRes?.items)
        ? uRes.items
        : [];
    this.usageRecords = normalizeUsageRecords(rawTurns);
    if (bRes && typeof bRes === 'object') {
      this.budget = mergeBudgetResponse(this.budget, bRes);
    }
  }

  async saveBudget(next: BudgetPolicy): Promise<void> {
    const rawScope = next.scopeType ?? 'global';
    const wireScope = rawScope === 'daily_global' ? 'global' : rawScope;
    const blockUsd = next.blockUsd ?? next.dailyLimitUsd ?? 0;
    const warnUsd = next.warnUsd ?? (blockUsd > 0 ? Math.round(blockUsd * 0.8 * 100) / 100 : 0);
    const warnTokens = next.warnTokens ?? 0;
    const enabled = next.enabled ?? next.blockOnExceed ?? true;
    await rpcClient.call('acct.budget.set', {
      scope_type: wireScope,
      scope_id: next.scopeId ?? 0,
      period: next.period ?? 'daily',
      warn_usd: warnUsd,
      block_usd: blockUsd,
      warn_tokens: warnTokens,
      enabled,
    });
    this.budget = { ...next, warnUsd, blockUsd, warnTokens, enabled, blockOnExceed: enabled };
  }

  async refreshProxyPool(): Promise<void> {
    this.proxyLoading = true;
    this.proxyError = null;
    try {
      const [st, list] = await Promise.all([
        rpcClient.call<Record<string, unknown>>('proxy.status', {}),
        rpcClient.call<{ items?: Record<string, unknown>[]; upstreams?: Record<string, unknown>[] }>(
          'proxy.upstream.list',
          {},
        ),
      ]);
      const nextCfg = normalizeProxyConfig(st, this.proxyConfig, this.proxyListenPort);
      this.proxyEnabled = nextCfg.enabled;
      this.proxyListenPort = nextCfg.listenPort;
      this.proxyConfig = nextCfg;
      const rawItems = Array.isArray(list?.items)
        ? list.items
        : Array.isArray(list?.upstreams)
          ? list.upstreams
          : [];
      this.proxyUpstreams = rawItems.map((raw) => normalizeProxyUpstream(raw));
      this.proxyLoaded = true;
    } catch (err) {
      this.proxyError = err instanceof Error ? err.message : '读取聚合代理状态失败';
      throw err;
    } finally {
      this.proxyLoading = false;
    }
  }

  async setProxyConfig(
    enabled: boolean,
    listenPort?: number,
    extra?: Partial<Omit<ProxyConfigState, 'enabled' | 'listenPort' | 'listening'>>,
  ): Promise<void> {
    const nextPort = listenPort ?? this.proxyListenPort;
    await rpcClient.call('proxy.config.set', {
      enabled,
      listen_port: nextPort,
      default_cb_fails: extra?.defaultCbFails ?? this.proxyConfig.defaultCbFails,
      default_cb_cooldown_ms: extra?.defaultCbCooldownMs ?? this.proxyConfig.defaultCbCooldownMs,
      failover_on_429: extra?.failoverOn429 ?? this.proxyConfig.failoverOn429,
      failover_on_5xx: extra?.failoverOn5xx ?? this.proxyConfig.failoverOn5xx,
      max_failover_hops: extra?.maxFailoverHops ?? this.proxyConfig.maxFailoverHops,
    });
    this.proxyEnabled = enabled;
    this.proxyListenPort = nextPort;
    this.proxyConfig = {
      ...this.proxyConfig,
      enabled,
      listenPort: nextPort,
      listening: enabled && nextPort > 0,
      ...(extra ?? {}),
    };
  }

  async upsertProxyUpstream(input: {
    id?: number;
    vendor?: VendorId;
    name: string;
    baseUrl: string;
    protocol?: ProxyUpstreamItem['protocol'];
    authMode?: ProxyAuthMode;
    priority?: number;
    weight?: number;
    enabled?: boolean;
    modelMap?: Record<string, string>;
    cbFailThreshold?: number;
    cbCooldownMs?: number;
    allowSelfSigned?: boolean;
    crossProtocolTranslate?: boolean;
    apiKey?: string;
  }): Promise<void> {
    await rpcClient.callSensitive('proxy.upstream.upsert', {
      ...(input.id ? { id: input.id } : {}),
      vendor: input.vendor ?? 'claude',
      name: input.name,
      base_url: input.baseUrl,
      protocol: input.protocol ?? 'openai',
      auth_mode: input.authMode ?? 'bearer',
      priority: input.priority ?? 100,
      weight: input.weight ?? 100,
      enabled: input.enabled ?? true,
      ...(input.modelMap ? { model_map_json: JSON.stringify(input.modelMap) } : {}),
      cb_fail_threshold: input.cbFailThreshold ?? 3,
      cb_cooldown_ms: input.cbCooldownMs ?? 30000,
      allow_self_signed: Boolean(input.allowSelfSigned),
      cross_protocol_translate: Boolean(input.crossProtocolTranslate),
      ...(input.apiKey ? { api_key: input.apiKey } : {}),
    });
    await this.refreshProxyPool().catch(() => undefined);
  }

  async testProxyUpstream(input: {
    id?: number;
    baseUrl?: string;
    vendor?: VendorId;
    allowSelfSigned?: boolean;
  }): Promise<ProxyUpstreamTestResult> {
    const res = await rpcClient.call<Record<string, unknown>>('proxy.upstream.test', {
      ...(input.id ? { id: input.id } : {}),
      ...(input.baseUrl ? { base_url: input.baseUrl.trim() } : {}),
      ...(input.vendor ? { vendor: input.vendor } : {}),
      ...(input.allowSelfSigned !== undefined ? { allow_self_signed: Boolean(input.allowSelfSigned) } : {}),
    });
    const reachable = Boolean(res?.reachable ?? res?.ok);
    return {
      ok: Boolean(res?.ok ?? reachable),
      reachable,
      ...(typeof res?.http_status === 'number' ? { httpStatus: res.http_status } : {}),
      ...(typeof res?.latency_ms === 'number' ? { latencyMs: res.latency_ms } : {}),
      ...(typeof res?.resolved_ip === 'string' && res.resolved_ip ? { resolvedIp: res.resolved_ip } : {}),
      ...(typeof res?.tls_version === 'string' && res.tls_version ? { tlsVersion: res.tls_version } : {}),
      ...(typeof res?.error === 'string' && res.error ? { error: res.error } : {}),
    };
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
    const res = await rpcClient.call<{ conflicts?: EnvConflictItem[] }>('acct.env.check', {});
    this.envConflicts = res.conflicts ?? [];
  }

  async refreshAssets(): Promise<void> {
    const res = await rpcClient.call<{ items?: ExternalAssetItem[] }>('acct.asset.list', {});
    this.assets = res.items ?? [];
  }

  async upsertAsset(input: {
    id?: number;
    kind: ExternalAssetItem['kind'];
    name: string;
    description: string;
    configSummary: string;
  }): Promise<ExternalAssetItem> {
    const trimmed = input.name.trim();
    if (!trimmed) throw new Error('资产名称不能为空');
    const res = await rpcClient.call<{ id?: number }>('acct.asset.upsert', {
      id: input.id,
      kind: input.kind,
      name: trimmed,
      source: 'user',
      spec_json: JSON.stringify({
        description: input.description.trim(),
        config: input.configSummary.trim(),
      }),
    });
    const item: ExternalAssetItem = {
      id: Number(res.id ?? input.id ?? Date.now()),
      kind: input.kind,
      name: trimmed,
      description: input.description.trim(),
      configSummary: input.configSummary.trim(),
      assignedBotIds: this.assets.find((a) => a.id === input.id)?.assignedBotIds ?? [],
    };
    const idx = this.assets.findIndex((a) => a.id === item.id);
    if (idx >= 0) this.assets[idx] = item;
    else this.assets = [item, ...this.assets];
    return item;
  }

  async toggleAssetAssign(assetId: number, botId: number, assign: boolean): Promise<void> {
    await rpcClient.call(assign ? 'acct.asset.assign' : 'acct.asset.unassign', {
      asset_id: assetId,
      bot_id: botId,
    });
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

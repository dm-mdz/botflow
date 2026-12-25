import type { VendorId } from '../gen/vendors.gen';

export interface ProviderAccount {
  id: number;
  vendor: VendorId;
  label: string;
  active: boolean;
  authKind?: string;
  baseUrl?: string;
  hasSecret: boolean;
  healthy?: boolean;
}

export interface ProviderProbeInfo {
  providerId: number;
  ok: boolean;
  ttfbMs: number;
  checkedAt: number;
}

export type ProxyAuthMode = 'bearer' | 'x-api-key' | 'query';
export type ProxyCbState = 'closed' | 'half_open' | 'open';

export interface ProxyConfigState {
  enabled: boolean;
  listenPort: number;
  listening: boolean;
  defaultCbFails: number;
  defaultCbCooldownMs: number;
  failoverOn429: boolean;
  failoverOn5xx: boolean;
  maxFailoverHops: number;
}

export interface QuotaBucket {
  bucket: string;
  used: number;
  limit: number;
  resetAt?: string;
}

export interface QuotaSnapshot {
  providerId: number;
  vendor: VendorId;
  buckets: QuotaBucket[];
  updatedAtMs: number;
  staleError?: string;
}

export interface UsageRecord {
  date: string;
  vendor: VendorId;
  inputTokens: number;
  outputTokens: number;
  cacheReadTokens: number;
  costUsd: number;
}

export interface BudgetPolicy {
  dailyLimitUsd: number;
  projectLimitUsd: number;
  currentDailyUsd: number;
  currentProjectUsd: number;
  blockOnExceed: boolean;
  scopeType?: 'daily_global' | 'global' | 'proj' | 'task';
  scopeId?: number;
  period?: string;
  warnUsd?: number;
  blockUsd?: number;
  warnTokens?: number;
  enabled?: boolean;
}

export interface ProxyUpstreamItem {
  id: number;
  vendor?: VendorId;
  name: string;
  baseUrl: string;
  protocol: 'openai' | 'anthropic' | 'gemini';
  authMode?: ProxyAuthMode;
  priority?: number;
  weight?: number;
  cbFailThreshold?: number;
  cbCooldownMs?: number;
  cbState?: ProxyCbState;
  okCount?: number;
  failCount?: number;
  consecFails?: number;
  modelMap?: Record<string, string>;
  modelMapRaw?: string;
  modelMapError?: string | null;
  hasSecret?: boolean;
  allowSelfSigned?: boolean;
  crossProtocolTranslate: boolean;
  enabled: boolean;
  healthy: boolean;
}

export interface ProxyUpstreamTestResult {
  ok: boolean;
  reachable: boolean;
  httpStatus?: number;
  latencyMs?: number;
  resolvedIp?: string;
  tlsVersion?: string;
  error?: string;
}

/** RFC1918 private IPv4, loopback (localhost/127.0.0.0/8/::1), or .local mDNS hostnames. */
export function isLanOrLocalUrl(rawUrl: string): boolean {
  const trimmed = rawUrl.trim();
  if (!trimmed) return false;
  let host = '';
  try {
    host = new URL(trimmed).hostname.toLowerCase();
  } catch {
    return false;
  }
  if (!host) return false;
  if (host === 'localhost' || host === '::1' || host === '[::1]' || host.endsWith('.local')) {
    return true;
  }
  const m = /^(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})$/.exec(host);
  if (!m) return false;
  const a = Number(m[1]), b = Number(m[2]), c = Number(m[3]), d = Number(m[4]);
  if (a > 255 || b > 255 || c > 255 || d > 255) return false;
  if (a === 127 || a === 10) return true;
  if (a === 172 && b >= 16 && b <= 31) return true;
  if (a === 192 && b === 168) return true;
  return false;
}

export interface EnvConflictItem {
  key: string;
  currentValueMasked: string;
  affectedVendors: VendorId[];
  suggestion: string;
}

export interface ExternalAssetItem {
  id: number;
  kind: 'mcp' | 'skill' | 'prompt';
  name: string;
  description: string;
  configSummary: string;
  assignedBotIds: number[];
}

export function normalizeProvider(raw: Record<string, unknown>): ProviderAccount {
  const label = String(raw.label ?? raw.name ?? '');
  const baseUrlRaw = raw.base_url ?? raw.baseUrl;
  const baseUrl = typeof baseUrlRaw === 'string' && baseUrlRaw.trim() ? baseUrlRaw.trim() : undefined;
  const authKindRaw = raw.auth_kind ?? raw.authKind;
  const authKind = typeof authKindRaw === 'string' && authKindRaw.trim() ? authKindRaw.trim() : undefined;
  const secretRef = typeof raw.secret_ref === 'string' ? raw.secret_ref.trim() : '';
  return {
    id: Number(raw.id ?? 0) || 0,
    vendor: String(raw.vendor ?? 'claude') as VendorId,
    label,
    active: Boolean(raw.is_active ?? raw.active),
    ...(authKind ? { authKind } : {}),
    ...(baseUrl ? { baseUrl } : {}),
    hasSecret: Boolean(raw.has_secret ?? raw.hasSecret ?? secretRef),
    ...(typeof raw.healthy === 'boolean' ? { healthy: raw.healthy } : {}),
  };
}

export function normalizeUsageRecords(rawTurns: readonly Record<string, unknown>[]): UsageRecord[] {
  return rawTurns.map((r) => {
    const createdMs = Number(r?.created_ms ?? 0);
    const dateStr =
      typeof r?.date === 'string' && r.date
        ? r.date
        : createdMs > 0
          ? new Date(createdMs).toISOString().slice(0, 10)
          : '';
    return {
      date: dateStr,
      vendor: String(r?.vendor ?? 'claude') as VendorId,
      inputTokens: Number(r?.input_tokens ?? r?.inputTokens ?? 0) || 0,
      outputTokens: Number(r?.output_tokens ?? r?.outputTokens ?? 0) || 0,
      cacheReadTokens: Number(r?.cache_read_tokens ?? r?.cacheReadTokens ?? 0) || 0,
      costUsd: Number(r?.cost_usd ?? r?.costUsd ?? 0) || 0,
    };
  });
}

export function mergeBudgetResponse(prev: BudgetPolicy, bRes: Record<string, unknown>): BudgetPolicy {
  const rawScope = String(bRes.scope_type ?? 'global');
  const normScope =
    rawScope === 'global'
      ? 'daily_global'
      : rawScope === 'proj'
        ? 'proj'
        : rawScope === 'task'
          ? 'task'
          : 'daily_global';
  const blockUsd = Number(bRes.block_usd ?? bRes.dailyLimitUsd ?? prev.dailyLimitUsd) || 0;
  const warnUsd = Number(bRes.warn_usd ?? prev.warnUsd ?? 0) || 0;
  const warnTokens = Number(bRes.warn_tokens ?? prev.warnTokens ?? 0) || 0;
  const enabled =
    bRes.enabled !== undefined ? Boolean(bRes.enabled) : Boolean(bRes.blockOnExceed ?? prev.blockOnExceed);
  return {
    ...prev,
    dailyLimitUsd: blockUsd,
    blockOnExceed: enabled,
    scopeType: normScope,
    scopeId: Number(bRes.scope_id ?? 0) || 0,
    period: String(bRes.period ?? 'daily'),
    warnUsd,
    blockUsd,
    warnTokens,
    enabled,
  };
}

export function normalizeProxyConfig(
  st: Record<string, unknown> | undefined,
  prev: ProxyConfigState,
  prevPort: number,
): ProxyConfigState {
  const enabled = Boolean(st?.enabled);
  const listenPort = typeof st?.listen_port === 'number' ? st.listen_port : prevPort;
  return {
    enabled,
    listenPort,
    listening: Boolean(st?.listening ?? (enabled && listenPort > 0)),
    defaultCbFails: Number(st?.default_cb_fails ?? prev.defaultCbFails),
    defaultCbCooldownMs: Number(st?.default_cb_cooldown_ms ?? prev.defaultCbCooldownMs),
    failoverOn429: st?.failover_on_429 !== false,
    failoverOn5xx: st?.failover_on_5xx !== false,
    maxFailoverHops: Number(st?.max_failover_hops ?? prev.maxFailoverHops),
  };
}

export function normalizeProxyUpstream(raw: Record<string, unknown>): ProxyUpstreamItem {
  const modelMapRaw =
    typeof raw.model_map_json === 'string'
      ? raw.model_map_json
      : typeof raw.modelMapRaw === 'string'
        ? raw.modelMapRaw
        : '{}';
  let modelMap: Record<string, string> = {};
  let modelMapError: string | null = null;
  if (raw.model_map && typeof raw.model_map === 'object' && !Array.isArray(raw.model_map)) {
    modelMap = raw.model_map as Record<string, string>;
  } else if (modelMapRaw.trim()) {
    try {
      const p = JSON.parse(modelMapRaw);
      if (p && typeof p === 'object' && !Array.isArray(p)) modelMap = p as Record<string, string>;
    } catch {
      modelMapError = '模型映射 JSON 格式无效';
    }
  }
  const cbRaw = String(raw.cb_state ?? raw.cbState ?? (raw.healthy === false ? 'open' : 'closed'));
  const cbState: ProxyCbState = cbRaw === 'open' || cbRaw === 'half_open' ? cbRaw : 'closed';
  return {
    id: Number(raw.id ?? 0),
    vendor: (raw.vendor as VendorId | undefined) ?? 'claude',
    name: String(raw.name ?? ''),
    baseUrl: String(raw.base_url ?? raw.baseUrl ?? ''),
    protocol: (raw.protocol as ProxyUpstreamItem['protocol']) ?? 'openai',
    authMode: (raw.auth_mode ?? raw.authMode ?? 'bearer') as ProxyAuthMode,
    priority: Number(raw.priority ?? 100),
    weight: Number(raw.weight ?? 100),
    cbFailThreshold: Number(raw.cb_fail_threshold ?? raw.cbFailThreshold ?? 3),
    cbCooldownMs: Number(raw.cb_cooldown_ms ?? raw.cbCooldownMs ?? 30000),
    cbState,
    okCount: Number(raw.ok_count ?? raw.okCount ?? 0),
    failCount: Number(raw.fail_count ?? raw.failCount ?? 0),
    consecFails: Number(raw.consec_fails ?? raw.consecFails ?? 0),
    modelMap,
    modelMapRaw,
    modelMapError,
    hasSecret: Boolean(raw.has_secret ?? raw.hasSecret),
    allowSelfSigned: Boolean(raw.allow_self_signed ?? raw.allowSelfSigned),
    crossProtocolTranslate: Boolean(raw.cross_protocol_translate ?? raw.crossProtocolTranslate),
    enabled: raw.enabled !== false,
    healthy: raw.healthy !== false && cbState !== 'open',
  };
}

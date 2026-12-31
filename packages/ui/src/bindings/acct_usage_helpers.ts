import type { VendorId } from '@botflow/core/protocol';
import type { QuotaInfo } from '../lib/quota_pool_mapper';

export interface ProviderAccount {
  id: number; vendor: VendorId; label: string; active: boolean;
  authKind?: string; baseUrl?: string; hasSecret: boolean; healthy?: boolean;
}
export interface ProviderProbeInfo { providerId: number; ok: boolean; ttfbMs: number; checkedAt: number }

export type ProxyAuthMode = 'bearer' | 'x-api-key' | 'x_api_key' | 'query';
export type ProxyProtocol = 'openai' | 'anthropic' | 'gemini' | 'openai_compat' | 'anthropic_compat' | 'gemini_compat';
export type ProxyCbState = 'closed' | 'half_open' | 'open';

const PROXY_PROTOCOLS = new Set<ProxyProtocol>([
  'openai', 'anthropic', 'gemini', 'openai_compat', 'anthropic_compat', 'gemini_compat',
]);

export function normalizeProxyAuthMode(raw: unknown): 'bearer' | 'x-api-key' | 'query' {
  const s = String(raw ?? '').trim().toLowerCase();
  if (s === 'x_api_key' || s === 'x-api-key') return 'x-api-key';
  return s === 'query' ? 'query' : 'bearer';
}

export function toWireProxyAuthMode(raw: unknown): 'bearer' | 'x_api_key' | 'query' {
  const norm = normalizeProxyAuthMode(raw);
  return norm === 'x-api-key' ? 'x_api_key' : norm;
}

export function normalizeProxyProtocol(raw: unknown): ProxyProtocol {
  const s = String(raw ?? '').trim().toLowerCase() as ProxyProtocol;
  return PROXY_PROTOCOLS.has(s) ? s : 'openai_compat';
}

export function toWireProxyProtocol(raw: unknown): 'openai_compat' | 'anthropic_compat' | 'gemini_compat' {
  const norm = normalizeProxyProtocol(raw);
  if (norm === 'anthropic' || norm === 'anthropic_compat') return 'anthropic_compat';
  return norm === 'gemini' || norm === 'gemini_compat' ? 'gemini_compat' : 'openai_compat';
}

export interface ProxyConfigState {
  enabled: boolean; listenPort: number; listening: boolean; defaultCbFails: number;
  defaultCbCooldownMs: number; failoverOn429: boolean; failoverOn5xx: boolean; maxFailoverHops: number;
}
export interface QuotaBucket {
  bucket: string; used: number; limit: number; resetAt?: string;
  group?: string; window?: string; remaining_ratio?: number; reset_ms?: number; exhausted?: boolean; plan?: string;
}
export interface QuotaSnapshot {
  providerId: number; vendor: VendorId; buckets: QuotaBucket[];
  updatedAtMs: number; staleError?: string; info?: QuotaInfo;
}
export interface UsageRecord {
  date: string; vendor: VendorId; inputTokens: number; outputTokens: number; cacheReadTokens: number; costUsd: number;
}
export interface BudgetPolicy {
  dailyLimitUsd: number; projectLimitUsd: number; currentDailyUsd: number; currentProjectUsd: number;
  blockOnExceed: boolean; scopeType?: 'daily_global' | 'global' | 'proj' | 'task';
  scopeId?: number; period?: string; warnUsd?: number; blockUsd?: number; warnTokens?: number; enabled?: boolean;
}
export interface ProxyUpstreamItem {
  id: number; vendor?: VendorId; name: string; baseUrl: string; protocol: ProxyProtocol;
  templateId?: string; authMode?: ProxyAuthMode; priority?: number; weight?: number;
  cbFailThreshold?: number; cbCooldownMs?: number; cbState?: ProxyCbState;
  okCount?: number; failCount?: number; consecFails?: number;
  modelMap?: Record<string, string>; modelMapRaw?: string; modelMapError?: string | null;
  hasSecret?: boolean; allowSelfSigned?: boolean; crossProtocolTranslate: boolean; enabled: boolean; healthy: boolean;
}
export interface ProxyUpstreamTestResult {
  ok: boolean; reachable: boolean; httpStatus?: number; latencyMs?: number;
  resolvedIp?: string; tlsVersion?: string; error?: string;
}
export interface EnvConflictItem {
  key: string; currentValueMasked: string; affectedVendors: VendorId[]; suggestion: string;
}
export interface ExternalAssetItem {
  id: number; kind: 'mcp' | 'skill' | 'prompt'; name: string;
  description: string; configSummary: string; assignedBotIds: number[];
}

export const DEFAULT_BUDGET_POLICY: BudgetPolicy = {
  dailyLimitUsd: 20, projectLimitUsd: 100, currentDailyUsd: 0, currentProjectUsd: 0, blockOnExceed: true,
};
export const DEFAULT_PROXY_CONFIG: ProxyConfigState = {
  enabled: false, listenPort: 0, listening: false, defaultCbFails: 3,
  defaultCbCooldownMs: 30000, failoverOn429: true, failoverOn5xx: true, maxFailoverHops: 2,
};

const optStr = (v: unknown): string | undefined => (typeof v === 'string' && v.trim() ? v.trim() : undefined);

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
  if (host === 'localhost' || host === '::1' || host === '[::1]' || host.endsWith('.local')) return true;
  const m = /^(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})$/.exec(host);
  if (!m) return false;
  const octets = m.slice(1).map(Number);
  if (octets.some((n) => n > 255)) return false;
  const [a, b] = octets;
  return a === 127 || a === 10 || (a === 172 && b >= 16 && b <= 31) || (a === 192 && b === 168);
}

export function normalizeProvider(raw: Record<string, unknown>): ProviderAccount {
  const baseUrl = optStr(raw.base_url ?? raw.baseUrl);
  const authKind = optStr(raw.auth_kind ?? raw.authKind);
  return {
    id: Number(raw.id ?? 0) || 0,
    vendor: String(raw.vendor ?? 'claude') as VendorId,
    label: String(raw.label ?? raw.name ?? ''),
    active: Boolean(raw.is_active ?? raw.active),
    ...(authKind ? { authKind } : {}),
    ...(baseUrl ? { baseUrl } : {}),
    hasSecret: Boolean(raw.has_secret ?? raw.hasSecret ?? optStr(raw.secret_ref)),
    ...(typeof raw.healthy === 'boolean' ? { healthy: raw.healthy } : {}),
  };
}

export function normalizeUsageRecords(rawTurns: readonly Record<string, unknown>[]): UsageRecord[] {
  return rawTurns.map((r) => {
    const createdMs = Number(r?.created_ms ?? 0);
    return {
      date: optStr(r?.date) ?? (createdMs > 0 ? new Date(createdMs).toISOString().slice(0, 10) : ''),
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
  const scopeType = rawScope === 'proj' || rawScope === 'task' ? rawScope : 'daily_global';
  const blockUsd = Number(bRes.block_usd ?? bRes.dailyLimitUsd ?? prev.dailyLimitUsd) || 0;
  const warnUsd = Number(bRes.warn_usd ?? prev.warnUsd ?? 0) || 0;
  const warnTokens = Number(bRes.warn_tokens ?? prev.warnTokens ?? 0) || 0;
  const enabled = bRes.enabled !== undefined ? Boolean(bRes.enabled) : Boolean(bRes.blockOnExceed ?? prev.blockOnExceed);
  return {
    ...prev, dailyLimitUsd: blockUsd, blockOnExceed: enabled, scopeType,
    scopeId: Number(bRes.scope_id ?? 0) || 0, period: String(bRes.period ?? 'daily'),
    warnUsd, blockUsd, warnTokens, enabled,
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
    enabled, listenPort, listening: Boolean(st?.listening ?? (enabled && listenPort > 0)),
    defaultCbFails: Number(st?.default_cb_fails ?? prev.defaultCbFails),
    defaultCbCooldownMs: Number(st?.default_cb_cooldown_ms ?? prev.defaultCbCooldownMs),
    failoverOn429: st?.failover_on_429 !== false,
    failoverOn5xx: st?.failover_on_5xx !== false,
    maxFailoverHops: Number(st?.max_failover_hops ?? prev.maxFailoverHops),
  };
}

export function normalizeProxyUpstream(raw: Record<string, unknown>): ProxyUpstreamItem {
  const modelMapRaw =
    typeof raw.model_map_json === 'string' ? raw.model_map_json : typeof raw.modelMapRaw === 'string' ? raw.modelMapRaw : '{}';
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
  const cbRaw = String(raw.cb_state ?? raw.cbState ?? (raw.healthy === false ? 'open' : 'closed')).trim().toLowerCase();
  const cbState: ProxyCbState = cbRaw === 'open' || cbRaw === 'half_open' ? cbRaw : 'closed';
  const templateId = optStr(raw.template_id ?? raw.templateId);
  return {
    id: Number(raw.id ?? 0), vendor: (raw.vendor as VendorId | undefined) ?? 'claude',
    name: String(raw.name ?? ''), baseUrl: String(raw.base_url ?? raw.baseUrl ?? ''),
    protocol: normalizeProxyProtocol(raw.protocol), ...(templateId ? { templateId } : {}),
    authMode: normalizeProxyAuthMode(raw.auth_mode ?? raw.authMode),
    priority: Number(raw.priority ?? 100), weight: Number(raw.weight ?? 100),
    cbFailThreshold: Number(raw.cb_fails ?? raw.cb_fail_threshold ?? raw.cbFailThreshold ?? 3),
    cbCooldownMs: Number(raw.cb_cooldown_ms ?? raw.cbCooldownMs ?? 30000), cbState,
    okCount: Number(raw.ok_count ?? raw.okCount ?? 0),
    failCount: Number(raw.fail_count ?? raw.failCount ?? 0),
    consecFails: Number(raw.consec_fails ?? raw.consecFails ?? 0),
    modelMap, modelMapRaw, modelMapError,
    hasSecret: Boolean(raw.has_secret ?? raw.hasSecret),
    allowSelfSigned: Boolean(raw.allow_self_signed ?? raw.allowSelfSigned),
    crossProtocolTranslate: Boolean(raw.cross_protocol_translate ?? raw.crossProtocolTranslate),
    enabled: raw.enabled !== false, healthy: raw.healthy !== false && cbState !== 'open',
  };
}

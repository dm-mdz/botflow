/**
 * Proxy-pool and external-asset RPC helpers extracted from acct_usage.svelte.ts.
 */
import type { VendorId } from '@botflow/core/protocol';
import { rpcClient } from '../rpc/client';
import {
  toWireProxyAuthMode,
  toWireProxyProtocol,
  type ExternalAssetItem,
  type ProxyAuthMode,
  type ProxyConfigState,
  type ProxyProtocol,
  type ProxyUpstreamTestResult,
} from './acct_usage_helpers';

export function buildProxyConfigSetParams(
  enabled: boolean,
  nextPort: number,
  curConfig: ProxyConfigState,
  extra?: Partial<Omit<ProxyConfigState, 'enabled' | 'listenPort' | 'listening'>>,
): { params: Record<string, unknown>; nextCfg: ProxyConfigState } {
  return {
    params: {
      enabled,
      listen_port: nextPort,
      default_cb_fails: extra?.defaultCbFails ?? curConfig.defaultCbFails,
      default_cb_cooldown_ms: extra?.defaultCbCooldownMs ?? curConfig.defaultCbCooldownMs,
      failover_on_429: extra?.failoverOn429 ?? curConfig.failoverOn429,
      failover_on_5xx: extra?.failoverOn5xx ?? curConfig.failoverOn5xx,
      max_failover_hops: extra?.maxFailoverHops ?? curConfig.maxFailoverHops,
    },
    nextCfg: {
      ...curConfig,
      enabled,
      listenPort: nextPort,
      listening: enabled && nextPort > 0,
      ...(extra ?? {}),
    },
  };
}

export async function upsertProxyUpstreamRpc(input: {
  id?: number;
  vendor?: VendorId;
  name: string;
  baseUrl: string;
  protocol?: ProxyProtocol;
  templateId?: string;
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
  const cbFails = input.cbFailThreshold ?? 3;
  const tpl = input.templateId?.trim();
  const apiKey = input.apiKey?.trim();
  await rpcClient.callSensitive('proxy.upstream.upsert', {
    ...(input.id ? { id: input.id } : {}),
    vendor: input.vendor ?? 'claude',
    name: input.name,
    base_url: input.baseUrl,
    protocol: toWireProxyProtocol(input.protocol ?? 'openai_compat'),
    ...(tpl ? { template_id: tpl } : {}),
    auth_mode: toWireProxyAuthMode(input.authMode),
    priority: input.priority ?? 100,
    weight: input.weight ?? 100,
    enabled: input.enabled ?? true,
    ...(input.modelMap ? { model_map_json: JSON.stringify(input.modelMap) } : {}),
    cb_fails: cbFails,
    cb_fail_threshold: cbFails,
    cb_cooldown_ms: input.cbCooldownMs ?? 30000,
    allow_self_signed: Boolean(input.allowSelfSigned),
    cross_protocol_translate: Boolean(input.crossProtocolTranslate),
    ...(apiKey ? { api_key: apiKey } : {}),
  });
}

export async function testProxyUpstreamRpc(input: {
  id?: number;
  baseUrl?: string;
  vendor?: VendorId;
  protocol?: ProxyProtocol;
  templateId?: string;
  authMode?: ProxyAuthMode;
  probePath?: string;
  allowSelfSigned?: boolean;
  apiKey?: string;
}): Promise<ProxyUpstreamTestResult> {
  const apiKey = input.apiKey?.trim();
  const tpl = input.templateId?.trim();
  const probePath = input.probePath?.trim();
  const payload: Record<string, unknown> = {
    ...(input.id ? { id: input.id } : {}),
    ...(input.baseUrl ? { base_url: input.baseUrl.trim() } : {}),
    ...(input.vendor ? { vendor: input.vendor } : {}),
    ...(input.protocol ? { protocol: toWireProxyProtocol(input.protocol) } : {}),
    ...(tpl ? { template_id: tpl } : {}),
    ...(input.authMode ? { auth_mode: toWireProxyAuthMode(input.authMode) } : {}),
    ...(probePath ? { probe_path: probePath } : {}),
    ...(input.allowSelfSigned !== undefined ? { allow_self_signed: Boolean(input.allowSelfSigned) } : {}),
    ...(apiKey ? { api_key: apiKey } : {}),
  };
  const res = apiKey
    ? await rpcClient.callSensitive<Record<string, unknown>>('proxy.upstream.test', payload)
    : await rpcClient.call<Record<string, unknown>>('proxy.upstream.test', payload);
  const reachable = Boolean(res?.reachable ?? res?.ok);
  const errStr =
    typeof res?.error === 'string' && res.error
      ? res.error
      : res?.auth_failed === true
        ? 'auth_failed'
        : undefined;
  return {
    ok: Boolean(res?.ok ?? reachable),
    reachable,
    ...(typeof res?.http_status === 'number' ? { httpStatus: res.http_status } : {}),
    ...(typeof res?.latency_ms === 'number' ? { latencyMs: res.latency_ms } : {}),
    ...(typeof res?.resolved_ip === 'string' && res.resolved_ip ? { resolvedIp: res.resolved_ip } : {}),
    ...(typeof res?.tls_version === 'string' && res.tls_version ? { tlsVersion: res.tls_version } : {}),
    ...(errStr ? { error: errStr } : {}),
  };
}

export async function upsertExternalAssetRpc(
  input: {
    id?: number;
    kind: ExternalAssetItem['kind'];
    name: string;
    description: string;
    configSummary: string;
  },
  existingAssignedBotIds: readonly number[],
): Promise<ExternalAssetItem> {
  const trimmed = input.name.trim();
  if (!trimmed) {
    throw new Error('资产名称不能为空');
  }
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
  return {
    id: Number(res.id ?? input.id ?? Date.now()),
    kind: input.kind,
    name: trimmed,
    description: input.description.trim(),
    configSummary: input.configSummary.trim(),
    assignedBotIds: [...existingAssignedBotIds],
  };
}

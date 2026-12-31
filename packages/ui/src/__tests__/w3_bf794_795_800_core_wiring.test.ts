/**
 * W3-S1 (#41905): 8-Vendor (Qwen/Kimi), BF-794 7-Field Proxy Pool (6914/6915/6919),
 * PROXY_TEMPLATES SSOT (14 variants / 8 families), and BF-795 managed_only / can_run_bot wiring.
 */
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { PROXY_TEMPLATES, VENDORS, type VendorId } from '@botflow/core/protocol';
import {
  normalizeProxyAuthMode,
  normalizeProxyProtocol,
  normalizeProxyUpstream,
  toWireProxyAuthMode,
  toWireProxyProtocol,
} from '../bindings/acct_usage_helpers';
import { testProxyUpstreamRpc, upsertProxyUpstreamRpc } from '../bindings/acct_proxy_asset_ops';
import { acctUsageStore } from '../bindings/acct_usage.svelte';
import { catalogStore, PRIMARY_VENDORS } from '../bindings/catalog.svelte';
import { isNodeHarnessReady } from '../bindings/cluster.svelte';
import { normalizeClusterNode } from '../bindings/cluster_helpers';
import { extractEmbeddedModelTier, resolveModelTierOptions } from '../components/chat/composer_model_tier';
import { resolveModelContextWindow } from '../components/chat/context_window';
import { resolvePlushRole } from '../components/common/plush_presets';
import { formatModelDisplayLabel, prettifyModelIdFallback } from '../lib/model_display';
import { extractModelBaseAndTier, getVendorDefaultReasoningTiers } from '../lib/model_tiers';
import { getVendorDisplayName, getVendorShortName } from '../lib/vendor_connection';
import { rpcClient } from '../rpc/client';

describe('W3-S1: 8-Vendor (Qwen/Kimi) TS Support & Model Helpers', () => {
  beforeEach(() => {
    catalogStore.reset();
    catalogStore.liveModelsByVendor = {};
    vi.restoreAllMocks();
  });

  afterEach(() => {
    vi.restoreAllMocks();
  });

  it('registers all 8 vendors including qwen & kimi across VENDORS, PRIMARY_VENDORS, names, tiers, windows & plush', () => {
    const ids = VENDORS.map((v) => v.id);
    expect(ids).toHaveLength(8);
    expect(ids).toContain('qwen');
    expect(ids).toContain('kimi');
    expect(PRIMARY_VENDORS).toHaveLength(8);
    expect(PRIMARY_VENDORS).toContain('qwen');
    expect(PRIMARY_VENDORS).toContain('kimi');

    for (const id of ids as readonly VendorId[]) {
      expect(getVendorShortName(id).length).toBeGreaterThan(0);
      expect(getVendorDisplayName(id).length).toBeGreaterThan(0);
    }
    expect(getVendorShortName('qwen')).toBe('Qwen');
    expect(getVendorDisplayName('qwen')).toBe('Qwen Code');
    expect(getVendorShortName('kimi')).toBe('Kimi');
    expect(getVendorDisplayName('kimi')).toBe('Kimi Code');

    expect(prettifyModelIdFallback('qwen3.8-max')).toBe('Qwen3.8 Max');
    expect(prettifyModelIdFallback('kimi-k3.1-pro')).toBe('Kimi K3.1 Pro');
    expect(formatModelDisplayLabel('["qwen","qwen3.8-max"]')).toBe('qwen3.8-max');
    expect(formatModelDisplayLabel('["kimi","kimi-k3.1-pro"]')).toBe('kimi-k3.1-pro');

    // Never misparse qwen3.8-max trailing "-max" as an embedded reasoning tier suffix
    expect(extractModelBaseAndTier('qwen', 'qwen3.8-max')).toEqual({
      baseId: 'qwen3.8-max',
      baseLabel: 'qwen3.8-max',
      tier: '',
      hasEmbeddedTier: false,
    });
    expect(extractEmbeddedModelTier('qwen3.8-max', 'Qwen3.8 Max', 'qwen')).toEqual({
      baseModelId: 'qwen3.8-max',
      tier: '',
      embedded: false,
    });
    expect(extractEmbeddedModelTier('kimi-k3.1-pro', 'Kimi K3.1 Pro', 'kimi')).toEqual({
      baseModelId: 'kimi-k3.1-pro',
      tier: '',
      embedded: false,
    });
    expect(getVendorDefaultReasoningTiers('qwen', [])).toEqual(['low', 'medium', 'high']);
    expect(getVendorDefaultReasoningTiers('kimi', [])).toEqual(['low', 'medium', 'high']);

    const tierResolved = resolveModelTierOptions({
      vendor: 'qwen',
      model: 'qwen3.8-max',
      tier: 'high',
      meta: {
        models: ['qwen3.8-max', 'qwen3-coder-plus'],
        reasoningTiers: ['low', 'medium', 'high'],
        defaultTier: 'medium',
      },
    });
    expect(tierResolved.modelId).toBe('qwen3.8-max');
    expect(tierResolved.effectiveTier).toBe('high');
    expect(tierResolved.embeddedTier).toBe(false);

    expect(resolveModelContextWindow('qwen3.8-max', 'qwen')).toBe(983_616);
    expect(resolveModelContextWindow('kimi-k3.1-pro', 'kimi')).toBe(262_144);
    expect(resolveModelContextWindow('', 'qwen')).toBe(983_616);
    expect(resolveModelContextWindow('', 'kimi')).toBe(262_144);

    expect(resolvePlushRole('Alpha', 'qwen')).toBe('visual');
    expect(resolvePlushRole('Beta', 'kimi')).toBe('qa');
  });

  it('imports PROXY_TEMPLATES SSOT with 14 variants across 8 families', () => {
    expect(PROXY_TEMPLATES).toHaveLength(14);
    const families = new Set(PROXY_TEMPLATES.map((tpl) => tpl.group));
    expect(families.size).toBe(8);
    expect([...families].sort()).toEqual([
      'dashscope',
      'doubao',
      'kimi',
      'minimax',
      'newapi',
      'openrouter',
      'xai',
      'zhipu',
    ]);
    for (const tpl of PROXY_TEMPLATES) {
      expect(tpl.id.length).toBeGreaterThan(0);
      expect(['anthropic_compat', 'openai_compat']).toContain(tpl.protocol);
    }
  });
});

describe('W3-S1: BF-794 Proxy 6914/6915/6919 Bindings & BF-795 managed_only', () => {
  beforeEach(() => {
    vi.restoreAllMocks();
  });

  afterEach(() => {
    vi.restoreAllMocks();
  });

  it('normalizes 6914 proxy.upstream.list payloads (template_id, protocol, cb_fails, x_api_key <-> x-api-key, CB uppercase)', () => {
    expect(normalizeProxyAuthMode('x_api_key')).toBe('x-api-key');
    expect(normalizeProxyAuthMode('x-api-key')).toBe('x-api-key');
    expect(toWireProxyAuthMode('x-api-key')).toBe('x_api_key');
    expect(toWireProxyAuthMode('x_api_key')).toBe('x_api_key');
    expect(normalizeProxyProtocol('anthropic_compat')).toBe('anthropic_compat');
    expect(normalizeProxyProtocol('openai_compat')).toBe('openai_compat');
    expect(normalizeProxyProtocol('gemini_compat')).toBe('gemini_compat');
    expect(toWireProxyProtocol('anthropic')).toBe('anthropic_compat');
    expect(toWireProxyProtocol('openai')).toBe('openai_compat');
    expect(toWireProxyProtocol('gemini')).toBe('gemini_compat');

    const norm = normalizeProxyUpstream({
      id: 42,
      vendor: 'claude',
      name: 'Zhipu GLM',
      base_url: 'https://open.bigmodel.cn/api/anthropic',
      protocol: 'anthropic_compat',
      template_id: 'zhipu-glm-anthropic',
      auth_mode: 'x_api_key',
      cb_fails: 7,
      cb_cooldown_ms: 45_000,
      cb_state: 'HALF_OPEN',
      has_secret: true,
      allow_self_signed: false,
      model_map_json: '{"*":"glm-5.4"}',
      enabled: true,
    });
    expect(norm.templateId).toBe('zhipu-glm-anthropic');
    expect(norm.protocol).toBe('anthropic_compat');
    expect(norm.authMode).toBe('x-api-key');
    expect(norm.cbFailThreshold).toBe(7);
    expect(norm.cbState).toBe('half_open');
    expect(norm.modelMap).toEqual({ '*': 'glm-5.4' });
  });

  it('sends 6915 upsert via callSensitive with template_id, protocol, cb_fails + cb_fail_threshold & x_api_key', async () => {
    const sensSpy = vi.spyOn(rpcClient, 'callSensitive').mockResolvedValue({ ok: true, id: 9 });
    await upsertProxyUpstreamRpc({
      vendor: 'qwen',
      name: 'DashScope Coding',
      baseUrl: 'https://coding.dashscope.aliyuncs.com/v1',
      protocol: 'openai_compat',
      templateId: 'dashscope-qwen-openai',
      authMode: 'x-api-key',
      cbFailThreshold: 5,
      cbCooldownMs: 20_000,
      allowSelfSigned: false,
      modelMap: { '*': 'qwen3.8-max' },
      apiKey: 'sk-test-secret-01',
    });

    expect(sensSpy).toHaveBeenCalledTimes(1);
    expect(sensSpy).toHaveBeenCalledWith(
      'proxy.upstream.upsert',
      expect.objectContaining({
        vendor: 'qwen',
        name: 'DashScope Coding',
        base_url: 'https://coding.dashscope.aliyuncs.com/v1',
        protocol: 'openai_compat',
        template_id: 'dashscope-qwen-openai',
        auth_mode: 'x_api_key',
        cb_fails: 5,
        cb_fail_threshold: 5,
        model_map_json: '{"*":"qwen3.8-max"}',
        api_key: 'sk-test-secret-01',
      }),
    );
  });

  it('routes 6919 proxy.upstream.test via callSensitive when inline apiKey is provided, and call when omitted', async () => {
    const callSpy = vi.spyOn(rpcClient, 'call').mockResolvedValue({
      ok: true,
      reachable: true,
      http_status: 200,
      latency_ms: 42,
      resolved_ip: '203.0.113.10',
      tls_version: 'TLSv1.3',
    });
    const sensSpy = vi.spyOn(rpcClient, 'callSensitive').mockResolvedValue({
      ok: false,
      reachable: false,
      http_status: 401,
      latency_ms: 55,
      auth_failed: true,
      error: 'auth_failed',
    });

    // Without inline apiKey -> standard rpcClient.call
    const savedRes = await testProxyUpstreamRpc({
      id: 42,
      baseUrl: 'https://open.bigmodel.cn/api/anthropic',
      vendor: 'claude',
      protocol: 'anthropic_compat',
      templateId: 'zhipu-glm-anthropic',
      authMode: 'bearer',
    });
    expect(callSpy).toHaveBeenCalledTimes(1);
    expect(sensSpy).not.toHaveBeenCalled();
    expect(savedRes).toMatchObject({
      ok: true,
      reachable: true,
      httpStatus: 200,
      latencyMs: 42,
      resolvedIp: '203.0.113.10',
      tlsVersion: 'TLSv1.3',
    });

    // With inline apiKey -> MUST route via rpcClient.callSensitive (prevents -211005)
    const inlineRes = await acctUsageStore.testProxyUpstream({
      baseUrl: 'https://api.moonshot.cn/v1',
      vendor: 'kimi',
      protocol: 'openai_compat',
      templateId: 'kimi-openai',
      authMode: 'x-api-key',
      allowSelfSigned: false,
      apiKey: 'sk-inline-probe',
    });
    expect(sensSpy).toHaveBeenCalledTimes(1);
    expect(sensSpy).toHaveBeenCalledWith(
      'proxy.upstream.test',
      expect.objectContaining({
        base_url: 'https://api.moonshot.cn/v1',
        vendor: 'kimi',
        protocol: 'openai_compat',
        template_id: 'kimi-openai',
        auth_mode: 'x_api_key',
        api_key: 'sk-inline-probe',
      }),
    );
    expect(inlineRes).toMatchObject({
      ok: false,
      reachable: false,
      httpStatus: 401,
      latencyMs: 55,
      error: 'auth_failed',
    });
  });

  it('BF-795: enforces can_run_bot=false / managed_only nodes as non-harness-ready', () => {
    const managedNode = normalizeClusterNode(
      {
        device_id: 'dev-win-no-cli',
        name: 'WinManagedOnly',
        role_tier: 20,
        device_form_factor: 'desktop',
        online: true,
        bot_cap: 'managed_only',
        can_run_bot: false,
      },
      'dev-mac-pri',
      'dev-mac-pri',
    );
    expect(managedNode.botCap).toBe('managed_only');
    expect(managedNode.canRunBot).toBe(false);
    expect(isNodeHarnessReady(managedNode)).toBe(false);

    const readyNode = normalizeClusterNode(
      {
        device_id: 'dev-mac-pri',
        name: 'MacPrimary',
        role_tier: 30,
        device_form_factor: 'desktop',
        online: true,
        bot_cap: 'harness_ready',
        can_run_bot: true,
      },
      'dev-mac-pri',
      'dev-mac-pri',
    );
    expect(readyNode.botCap).toBe('harness_ready');
    expect(readyNode.canRunBot).toBe(true);
    expect(isNodeHarnessReady(readyNode)).toBe(true);
  });
});

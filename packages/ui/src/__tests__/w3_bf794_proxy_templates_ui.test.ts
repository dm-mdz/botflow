import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, describe, expect, it } from 'vitest';
import { PROXY_TEMPLATES } from '@botflow/core/protocol';
import { acctUsageStore } from '../bindings/acct_usage.svelte';
import { routerStore } from '../bindings/router.svelte';
import { vaultStore } from '../bindings/vault.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot } from '../bindings/workspace_normalizers';
import ProxyPoolPane from '../components/settings/settings/ProxyPoolPane.svelte';
import ProxyUpstreamForm from '../components/settings/settings/ProxyUpstreamForm.svelte';
import VaultSettingsPane from '../components/settings/settings/VaultSettingsPane.svelte';
import { buildProxyTemplateGroups } from '../components/settings/settings/proxy_template_helpers';
import { mockRpcTransport } from './test_harness';

interface CapturedRpc {
  method: string;
  url: string;
  frameFlags: number;
  params: Record<string, unknown>;
}

afterEach(() => {
  mockRpcTransport(null);
});

describe('W3-S2 BF-794 14-Variant Proxy Pool Presets & 8-Vendor (Qwen/Kimi) UI', () => {
  it('renders all 14 SSOT templates across 8 optgroup families plus 8 vendors & 3 protocols', () => {
    const groups = buildProxyTemplateGroups();
    expect(PROXY_TEMPLATES.length).toBe(14);
    expect(groups.length).toBe(8);

    const view = render(ProxyUpstreamForm, {
      open: true,
      editing: null,
      defaultVendor: 'claude',
      onClose: () => {},
    });

    const tplSelect = screen.getByTestId('proxy-up-template-select') as HTMLSelectElement;
    const optgroups = tplSelect.querySelectorAll('optgroup');
    expect(optgroups.length).toBe(8);
    const tplOptions = Array.from(
      tplSelect.querySelectorAll<HTMLOptionElement>('optgroup option'),
    ).map((o) => o.value);
    expect(tplOptions.length).toBe(14);
    for (const item of PROXY_TEMPLATES) {
      expect(tplOptions).toContain(item.id);
    }

    const vendorSelect = screen.getByTestId('proxy-up-vendor-select') as HTMLSelectElement;
    const vendorIds = Array.from(vendorSelect.querySelectorAll('option')).map((o) => o.value);
    expect(vendorIds).toEqual(['claude', 'codex', 'deepseek', 'gemini', 'agy', 'opencode', 'qwen', 'kimi']);

    const protoSelect = screen.getByTestId('proxy-up-protocol-select') as HTMLSelectElement;
    const protoIds = Array.from(protoSelect.querySelectorAll('option')).map((o) => o.value);
    expect(protoIds).toEqual(['anthropic_compat', 'openai_compat', 'gemini_compat']);

    view.unmount();
  });

  it('auto-fills zhipu-glm-anthropic, moonshot-kimi-openai & dashscope-qwen-openai with alt URL & model chips', async () => {
    const view = render(ProxyUpstreamForm, {
      open: true,
      editing: null,
      defaultVendor: 'claude',
      onClose: () => {},
    });

    const tplSelect = screen.getByTestId('proxy-up-template-select') as HTMLSelectElement;
    const vendorSelect = screen.getByTestId('proxy-up-vendor-select') as HTMLSelectElement;
    const protoSelect = screen.getByTestId('proxy-up-protocol-select') as HTMLSelectElement;
    const authSelect = screen.getByTestId('proxy-up-auth-select') as HTMLSelectElement;
    const urlInput = screen.getByTestId('proxy-up-url-input') as HTMLInputElement;
    const mapInput = screen.getByTestId('proxy-up-modelmap-input') as HTMLTextAreaElement;

    // 1) Zhipu GLM (Anthropic compat)
    await fireEvent.change(tplSelect, { target: { value: 'zhipu-glm-anthropic' } });
    expect(protoSelect.value).toBe('anthropic_compat');
    expect(vendorSelect.value).toBe('claude');
    expect(urlInput.value).toBe('https://open.bigmodel.cn/api/anthropic');
    expect(authSelect.value).toBe('bearer');
    expect(mapInput.value).toContain('glm-5.4');
    expect(screen.getByTestId('proxy-up-template-keyhint').textContent).toContain('BigModel');

    // Alt base URL chip switches base URL cleanly
    await fireEvent.click(screen.getByTestId('proxy-up-alt-url-0'));
    expect(urlInput.value).toBe('https://api.z.ai/api/anthropic');

    // Suggested model chip updates wildcard mapping in modelMapText
    await fireEvent.click(screen.getByTestId('proxy-up-suggested-model-glm-5.4'));
    expect(JSON.parse(mapInput.value)['*']).toBe('glm-5.4');

    // 2) Moonshot Kimi (OpenAI compat)
    await fireEvent.change(tplSelect, { target: { value: 'moonshot-kimi-openai' } });
    expect(protoSelect.value).toBe('openai_compat');
    expect(vendorSelect.value).toBe('opencode');
    expect(urlInput.value).toBe('https://api.moonshot.cn/v1');
    expect(authSelect.value).toBe('bearer');
    await fireEvent.click(screen.getByTestId('proxy-up-suggested-model-kimi-k3.1-pro'));
    expect(JSON.parse(mapInput.value)['*']).toBe('kimi-k3.1-pro');

    // 3) Alibaba DashScope Qwen (OpenAI compat)
    await fireEvent.change(tplSelect, { target: { value: 'dashscope-qwen-openai' } });
    expect(protoSelect.value).toBe('openai_compat');
    expect(vendorSelect.value).toBe('opencode');
    expect(urlInput.value).toBe('https://dashscope.aliyuncs.com/compatible-mode/v1');
    expect(authSelect.value).toBe('bearer');
    await fireEvent.click(screen.getByTestId('proxy-up-suggested-model-qwen3-coder-plus'));
    expect(JSON.parse(mapInput.value)['*']).toBe('qwen3-coder-plus');

    view.unmount();
  });

  it('sends template_id+protocol+api_key via 0x04 on upsert/test, wipes DOM input immediately, and formats auth_failed', async () => {
    const calls: CapturedRpc[] = [];
    mockRpcTransport(async (req) => {
      const parsed =
        req.bodyBytes.byteLength > 0
          ? (JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: Record<string, unknown> })
          : {};
      calls.push({
        method: req.method,
        url: req.url,
        frameFlags: req.frameFlags,
        params: parsed.params ?? {},
      });
      if (req.method === 'proxy.upstream.test') {
        return {
          ok: true,
          result: {
            ok: true,
            reachable: false,
            http_status: 401,
            latency_ms: 88,
            auth_failed: true,
            error: 'unauthorized',
          },
        };
      }
      if (req.method === 'proxy.upstream.upsert') {
        return { ok: true, result: { ok: true, id: 91 } };
      }
      if (req.method === 'proxy.upstream.list') {
        return { ok: true, result: { items: [] } };
      }
      return { ok: true, result: { ok: true } };
    });

    let savedCount = 0;
    const view = render(ProxyUpstreamForm, {
      open: true,
      editing: null,
      defaultVendor: 'claude',
      onClose: () => {},
      onSaved: () => {
        savedCount += 1;
      },
    });

    await fireEvent.change(screen.getByTestId('proxy-up-template-select'), {
      target: { value: 'dashscope-qwen-openai' },
    });
    // Explicitly assign upstream to Qwen Code vendor & x-api-key wire auth_mode
    await fireEvent.change(screen.getByTestId('proxy-up-vendor-select'), {
      target: { value: 'qwen' },
    });
    await fireEvent.change(screen.getByTestId('proxy-up-auth-select'), {
      target: { value: 'x-api-key' },
    });

    const apiKeyInput = screen.getByTestId('proxy-up-apikey-input') as HTMLInputElement;
    apiKeyInput.value = 'sk-inline-pre-save-test-secret';

    // Test connection BEFORE saving -> must wipe DOM input immediately & use 0x04 sensitive channel
    await fireEvent.click(screen.getByTestId('proxy-up-form-test-btn'));
    expect(apiKeyInput.value).toBe('');

    await waitFor(() => {
      const txt = screen.getByTestId('proxy-up-test-result').textContent ?? '';
      expect(txt).toContain('auth_failed');
      expect(txt).toContain('HTTP 401');
    });

    const testCall = calls.find((c) => c.method === 'proxy.upstream.test');
    expect(testCall).toBeTruthy();
    expect(testCall?.frameFlags).toBe(4);
    expect(testCall?.url).toContain('/rpc/sensitive');
    expect(testCall?.params).toMatchObject({
      vendor: 'qwen',
      protocol: 'openai_compat',
      template_id: 'dashscope-qwen-openai',
      auth_mode: 'x_api_key',
      api_key: 'sk-inline-pre-save-test-secret',
    });

    // Save upstream (upsert) -> sends template_id + protocol + qwen + sensitive api_key, wipes DOM input
    apiKeyInput.value = 'sk-save-qwen-secret';
    await fireEvent.click(screen.getByTestId('proxy-up-submit-btn'));
    expect(apiKeyInput.value).toBe('');

    await waitFor(() => {
      expect(savedCount).toBe(1);
    });

    const upsertCall = calls.find((c) => c.method === 'proxy.upstream.upsert');
    expect(upsertCall).toBeTruthy();
    expect(upsertCall?.frameFlags).toBe(4);
    expect(upsertCall?.params).toMatchObject({
      vendor: 'qwen',
      protocol: 'openai_compat',
      template_id: 'dashscope-qwen-openai',
      api_key: 'sk-save-qwen-secret',
    });

    view.unmount();
  });

  it('filters qwen & kimi upstreams across all 8 vendor tabs in ProxyPoolPane and shows protocol/template badges', async () => {
    acctUsageStore.proxyConfig = {
      ...acctUsageStore.proxyConfig,
      enabled: true,
      listenPort: 41690,
      listening: true,
    };
    mockRpcTransport(async (req) => {
      if (req.method === 'proxy.status') {
        return { ok: true, result: { enabled: true, listen_port: 41690, listening: true } };
      }
      if (req.method === 'proxy.upstream.list') {
        return {
          ok: true,
          result: {
            items: [
              {
                id: 31,
                vendor: 'qwen',
                name: 'DashScope Qwen',
                base_url: 'https://dashscope.aliyuncs.com/compatible-mode/v1',
                protocol: 'openai_compat',
                template_id: 'dashscope-qwen-openai',
                enabled: true,
                healthy: true,
                has_secret: true,
              },
              {
                id: 32,
                vendor: 'kimi',
                name: 'Moonshot Kimi',
                base_url: 'https://api.moonshot.cn/anthropic',
                protocol: 'anthropic_compat',
                template_id: 'moonshot-kimi-anthropic',
                enabled: true,
                healthy: true,
                has_secret: true,
              },
            ],
          },
        };
      }
      return { ok: true, result: { ok: true } };
    });

    const view = render(ProxyPoolPane);

    await waitFor(() => {
      expect(screen.getByTestId('proxy-up-row-31')).toBeTruthy();
      expect(screen.getByTestId('proxy-up-row-32')).toBeTruthy();
    });

    // All 8 vendor filter tabs exist
    for (const v of ['all', 'claude', 'codex', 'deepseek', 'gemini', 'agy', 'opencode', 'qwen', 'kimi']) {
      expect(screen.getByTestId(`proxy-filter-${v}`)).toBeTruthy();
    }

    // Protocol & template badges visible
    expect(screen.getByTestId('proxy-up-protocol-badge-31').textContent).toContain('OpenAI');
    expect(screen.getByTestId('proxy-up-template-badge-31').textContent).toContain('DashScope');
    expect(screen.getByTestId('proxy-up-protocol-badge-32').textContent).toContain('Anthropic');
    expect(screen.getByTestId('proxy-up-template-badge-32').textContent).toContain('Kimi');

    // Filter qwen
    await fireEvent.click(screen.getByTestId('proxy-filter-qwen'));
    expect(screen.getByTestId('proxy-up-row-31')).toBeTruthy();
    expect(screen.queryByTestId('proxy-up-row-32')).toBeNull();

    // Filter kimi
    await fireEvent.click(screen.getByTestId('proxy-filter-kimi'));
    expect(screen.queryByTestId('proxy-up-row-31')).toBeNull();
    expect(screen.getByTestId('proxy-up-row-32')).toBeTruthy();

    view.unmount();
  });

  it('VaultSettingsPane 4621 pre-auth 30m passes selected bot_id > 0, refreshes leases, and guards 0-bot state', async () => {
    const calls: CapturedRpc[] = [];
    mockRpcTransport(async (req) => {
      const parsed =
        req.bodyBytes.byteLength > 0
          ? (JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: Record<string, unknown> })
          : {};
      calls.push({ method: req.method, url: req.url, frameFlags: req.frameFlags, params: parsed.params ?? {} });
      if (req.method === 'sec.vault.list') {
        return {
          ok: true,
          result: {
            items: [
              { ref_id: 'v_live_1', scope: 'https://dashscope.aliyuncs.com', username: 'qwen_ops', note: 'BF-800', source: 'manual', updated_ms: 1700000000000, last_used_ms: 0 },
            ],
          },
        };
      }
      if (req.method === 'sec.vault.grant.set') {
        return { ok: true, result: { ok: true, grant_id: 'vg_test_1', mode: 'lease', lease_ttl_sec: 1800 } };
      }
      if (req.method === 'sec.vault.grant.list') {
        return { ok: true, result: { grants: [] } };
      }
      return { ok: true, result: { ok: true } };
    });

    // 1) Zero bots -> clean hint, ZERO 4621 RPC calls
    workspaceStore.bots = [];
    routerStore.selectedBotId = 0;
    vaultStore.items = [];
    const view0 = render(VaultSettingsPane);
    await waitFor(() => expect(screen.getByTestId('vault-preauth-btn-v_live_1')).toBeTruthy());
    expect(screen.queryByTestId('vault-preauth-bot-select')).toBeNull();
    await fireEvent.click(screen.getByTestId('vault-preauth-btn-v_live_1'));
    expect(screen.getByTestId('vault-action-error').textContent).toContain('Bot');
    expect(calls.filter((c) => c.method === 'sec.vault.grant.set').length).toBe(0);
    view0.unmount();

    // 2) With bots -> selector defaults to active/first bot, switching bot sends exact bot_id > 0 & refreshes leases
    workspaceStore.bots = [
      normalizeBot({ id: 11, proj_id: 1, name: 'Bot Alpha', role: 'coder', vendor: 'qwen' }),
      normalizeBot({ id: 22, proj_id: 1, name: 'Bot Beta', role: 'qa', vendor: 'kimi' }),
    ];
    routerStore.selectedBotId = 11;
    const view1 = render(VaultSettingsPane);
    await waitFor(() => expect(screen.getByTestId('vault-preauth-bot-select')).toBeTruthy());
    const sel = screen.getByTestId('vault-preauth-bot-select') as HTMLSelectElement;
    expect(sel.value).toBe('11');
    await fireEvent.change(sel, { target: { value: '22' } });
    await fireEvent.click(screen.getByTestId('vault-preauth-btn-v_live_1'));

    await waitFor(() => {
      expect(screen.getByTestId('vault-feedback').textContent).toContain('Bot Beta (#22)');
    });
    const grantCall = calls.find((c) => c.method === 'sec.vault.grant.set');
    expect(grantCall?.params).toMatchObject({
      ref_id: 'v_live_1',
      bot_id: 22,
      usage_kind: '*',
      scope_pattern: '*',
      mode: 'lease',
      ttl_sec: 1800,
    });
    expect(calls.some((c) => c.method === 'sec.vault.grant.list')).toBe(true);
    view1.unmount();
  });
});

import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { describe, expect, it } from 'vitest';
import { acctUsageStore } from '../bindings/acct_usage.svelte';
import { isLanOrLocalUrl } from '../bindings/acct_usage_helpers';
import BotExecPermsPane from '../components/settings/settings/BotExecPermsPane.svelte';
import ProxyUpstreamForm from '../components/settings/settings/ProxyUpstreamForm.svelte';
import { mockRpcTransport } from './test_harness';

describe('BF-526 UI (1A): Platform Accounts retired, Proxy Pool default, LAN self-signed warning & upstream test', () => {
  it('TC-L1-21: removes Platform Accounts tab, defaults to API Proxy Pool, shows self-signed checkbox only for LAN/RFC1918/.local and runs proxy.upstream.test', async () => {
    expect(isLanOrLocalUrl('https://192.168.1.50:8443')).toBe(true);
    expect(isLanOrLocalUrl('https://10.0.0.8/v1')).toBe(true);
    expect(isLanOrLocalUrl('https://172.20.1.2/v1')).toBe(true);
    expect(isLanOrLocalUrl('https://llm.local:443')).toBe(true);
    expect(isLanOrLocalUrl('https://localhost:8080')).toBe(true);
    expect(isLanOrLocalUrl('https://api.openai.com/v1')).toBe(false);
    expect(isLanOrLocalUrl('https://172.32.0.1/v1')).toBe(false);

    const testCalls: Array<Record<string, unknown>> = [];
    acctUsageStore.proxyConfig = {
      ...acctUsageStore.proxyConfig,
      enabled: true,
      listenPort: 41690,
      listening: true,
    };
    mockRpcTransport(async (req) => {
      const body =
        req.bodyBytes.byteLength > 0
          ? (JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: Record<string, unknown> })
          : {};
      if (req.method === 'proxy.status') {
        return { ok: true, result: { enabled: true, listen_port: 41690, listening: true } };
      }
      if (req.method === 'proxy.upstream.list') {
        return {
          ok: true,
          result: {
            items: [
              {
                id: 7,
                vendor: 'claude',
                name: 'LAN Relay',
                base_url: 'https://192.168.1.10:8443',
                protocol: 'anthropic',
                enabled: true,
                healthy: true,
                allow_self_signed: true,
                has_secret: true,
              },
            ],
          },
        };
      }
      if (req.method === 'proxy.upstream.test') {
        testCalls.push(body.params ?? {});
        return {
          ok: true,
          result: { ok: true, reachable: true, http_status: 200, latency_ms: 42, tls_version: 'TLSv1.3' },
        };
      }
      return { ok: true, result: { ok: true } };
    });

    const view = render(BotExecPermsPane, { projId: 1, initialSubTab: 'proxy' });
    expect(screen.queryByTestId('accounts-tab-direct')).toBeNull();
    expect(screen.getByTestId('permissions-tab-bots')).toBeTruthy();
    expect(screen.getByTestId('accounts-tab-proxy')).toBeTruthy();
    expect(screen.getByTestId('accounts-tab-harness')).toBeTruthy();

    await waitFor(() => {
      expect(screen.getByTestId('proxy-up-row-7')).toBeTruthy();
      expect(screen.getByTestId('proxy-up-selfsigned-badge-7')).toBeTruthy();
    });

    await fireEvent.click(screen.getByTestId('proxy-up-test-7'));
    await waitFor(() => {
      expect(screen.getByTestId('proxy-up-test-res-7').textContent).toContain('连通性正常');
    });
    expect(testCalls[0]).toMatchObject({ id: 7 });
    view.unmount();

    // Form shows self-signed checkbox only for LAN/local URLs and hides it for public domains
    const form = render(ProxyUpstreamForm, {
      open: true,
      editing: null,
      defaultVendor: 'claude',
      onClose: () => {},
    });
    const urlInput = screen.getByTestId('proxy-up-url-input');
    await fireEvent.input(urlInput, { target: { value: 'https://api.anthropic.com' } });
    expect(screen.queryByTestId('proxy-up-self-signed-checkbox')).toBeNull();

    await fireEvent.input(urlInput, { target: { value: 'https://gateway.local:8443' } });
    expect(screen.getByTestId('proxy-up-self-signed-checkbox')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('proxy-up-self-signed-checkbox'));

    await fireEvent.click(screen.getByTestId('proxy-up-form-test-btn'));
    await waitFor(() => {
      expect(screen.getByTestId('proxy-up-test-result').textContent).toContain('连通性正常');
    });
    expect(testCalls[1]).toMatchObject({
      base_url: 'https://gateway.local:8443',
      allow_self_signed: true,
    });
    form.unmount();
  });
});

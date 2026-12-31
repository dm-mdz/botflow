import { render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, describe, expect, it } from 'vitest';
import { VENDORS } from '@botflow/core/protocol';
import { formatPermModeLabel, prettifyModelIdFallback } from '../lib/model_display';
import {
  aggregateBaseModels,
  extractModelBaseAndTier,
  getVendorDefaultReasoningTiers,
} from '../lib/model_tiers';
import {
  getVendorDisplayName,
  getVendorShortName,
  resolveVendorConnectionState,
} from '../lib/vendor_connection';
import { prefsStore } from '../bindings/prefs.svelte';
import { resolvePlushRole } from '../components/common/plush_presets';
import { HARNESS_INSTALL_COMMANDS } from '../components/settings/settings/network_helpers';
import ProxyPoolPane from '../components/settings/settings/ProxyPoolPane.svelte';
import ProxyUpstreamForm from '../components/settings/settings/ProxyUpstreamForm.svelte';
import { mockRpcTransport } from './test_harness';

afterEach(() => {
  prefsStore.setLang('zh-CN');
});

describe('BF-451: OpenCode native ACP desktop integration', () => {
  it('registers opencode in generated vendor catalog with build/plan modes and static fallback model', () => {
    const oc = VENDORS.find((v) => v.id === 'opencode');
    expect(oc).toBeDefined();
    expect(oc?.enum_id).toBe(6);
    expect(oc?.exe_name).toBe('opencode');
    expect(oc?.args).toEqual(['acp']);
    expect(oc?.default_model).toBe('opencode/big-pickle');
    expect(oc?.default_perm_mode).toBe('build');
    expect(oc?.perm_modes.map((m) => m.id)).toEqual(['build', 'plan']);
    expect(oc?.models.map((m) => m.id)).toEqual(['opencode/big-pickle']);
  });

  it('resolves vendor names, connection state, install command, and plush role for opencode', () => {
    expect(getVendorShortName('opencode')).toBe('OpenCode');
    expect(getVendorDisplayName('opencode')).toBe('OpenCode');
    expect(HARNESS_INSTALL_COMMANDS.opencode).toBeTruthy();
    expect(resolvePlushRole('Worker', 'opencode')).toBe('dev');

    const ready = resolveVendorConnectionState('opencode', {
      harnessDiag: {
        opencode: {
          vendor: 'opencode',
          status: 'ok',
          version: 'opencode v2.5.1',
          binPath: '/Volumes/Example/Developer/bin/opencode',
          installed: true,
          loggedIn: true,
          enabled: true,
          ready: true,
          unauthenticated: false,
        },
      },
    });
    expect(ready.status).toBe('connected');
    expect(ready.activeForSelection).toBe(true);
    expect(ready.source).toBe('cli');
    expect(ready.cliReady).toBe(true);
  });

  it('never misparses provider/model slash or trailing tokens as embedded reasoning tiers for opencode', () => {
    const parsedNeon = extractModelBaseAndTier(
      'opencode',
      'google-ai-plan/gemini-4-neon',
      'Google AI Ultra plan / Gemini 4 Neon',
    );
    expect(parsedNeon.baseId).toBe('google-ai-plan/gemini-4-neon');
    expect(parsedNeon.tier).toBe('');
    expect(parsedNeon.hasEmbeddedTier).toBe(false);

    const parsedMax = extractModelBaseAndTier('opencode', 'qwen/qwen3-max', 'Qwen / Qwen3 Max');
    expect(parsedMax.baseId).toBe('qwen/qwen3-max');
    expect(parsedMax.tier).toBe('');
    expect(parsedMax.hasEmbeddedTier).toBe(false);

    const parsedSlashHigh = extractModelBaseAndTier('opencode', 'custom/high', 'Custom / High');
    expect(parsedSlashHigh.baseId).toBe('custom/high');
    expect(parsedSlashHigh.hasEmbeddedTier).toBe(false);

    expect(getVendorDefaultReasoningTiers('opencode', [])).toEqual([
      'low',
      'medium',
      'high',
      'xhigh',
    ]);

    const aggregated = aggregateBaseModels({
      vendorId: 'opencode',
      models: ['google-ai-plan/gemini-4-neon', 'opencode/big-pickle', 'qwen/qwen3-max'],
      modelLabels: {
        'google-ai-plan/gemini-4-neon': 'Google AI Ultra plan / Gemini 4 Neon',
        'opencode/big-pickle': 'OpenCode Big Pickle',
      },
      vendorTiers: ['low', 'medium', 'high', 'xhigh'],
      defaultTier: 'medium',
    });
    expect(aggregated).toHaveLength(3);
    expect(aggregated[0]?.baseId).toBe('google-ai-plan/gemini-4-neon');
    expect(aggregated[0]?.isSiblingMapped).toBe(false);
    expect(aggregated[0]?.tiers).toEqual(['low', 'medium', 'high', 'xhigh']);
    expect(aggregated[2]?.baseId).toBe('qwen/qwen3-max');
  });

  it('formats build mode label in zh-CN/en-US and prettifies slash model fallback cleanly', () => {
    prefsStore.setLang('zh-CN');
    expect(formatPermModeLabel('Build', 'build')).toBe('默认');
    expect(formatPermModeLabel('Plan', 'plan')).toBe('只读规划');

    prefsStore.setLang('en-US');
    expect(formatPermModeLabel('Build', 'build')).toBe('Default');
    expect(formatPermModeLabel('Plan', 'plan')).toBe('Read-only Plan');

    expect(prettifyModelIdFallback('opencode/big-pickle')).toBe('OpenCode / Big Pickle');
  });

  it('exposes opencode in ProxyPoolPane filter tabs and ProxyUpstreamForm vendor select', async () => {
    mockRpcTransport(async () => ({ ok: true, result: { enabled: true, upstreams: [] } }));
    const pool = render(ProxyPoolPane, { activeVendor: 'opencode' });
    await waitFor(() => {
      const tabs = Array.from(pool.container.querySelectorAll('.bf-pp-tab')).map((el) =>
        el.textContent?.trim(),
      );
      expect(tabs).toContain('OpenCode');
    });
    pool.unmount();

    const form = render(ProxyUpstreamForm, {
      open: true,
      editing: null,
      defaultVendor: 'opencode',
      onClose: () => {},
    });
    const select = screen.getByTestId('proxy-up-vendor-select') as HTMLSelectElement;
    const values = Array.from(select.options).map((o) => o.value);
    expect(values).toContain('opencode');
    expect(select.value).toBe('opencode');
    form.unmount();
  });
});

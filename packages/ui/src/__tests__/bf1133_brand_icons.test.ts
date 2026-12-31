// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { cleanup, render } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { BrandLogo, QuotaChannelCard } from '../components/common';
import HarnessInstallCard from '../components/settings/settings/HarnessInstallCard.svelte';
import HarnessTermPanel from '../components/settings/settings/HarnessTermPanel.svelte';
import ProxyPoolPane from '../components/settings/settings/ProxyPoolPane.svelte';
import ProxyUpstreamForm from '../components/settings/settings/ProxyUpstreamForm.svelte';
import BudgetEnvPanel from '../components/settings/usage/BudgetEnvPanel.svelte';
import { acctUsageStore } from '../bindings/acct_usage.svelte';
import type { BrandId } from '../lib/model_brand';
import { mockRpcTransport, resetTestHarness } from './test_harness';

const BRAND_LOGO_PATH = path.resolve(__dirname, '../components/common/BrandLogo.svelte');
const TOKENS_CSS_PATH = path.resolve(__dirname, '../styles/tokens.css');

describe('P0 BF-1133: 15/15 Authentic Brand Icons + Full UI Wiring', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
    mockRpcTransport(null);
  });

  it('locks authentic MIT deepseek whale, symmetrical qwen, two-tone opencode, monochrome codex, unchanged doubao, and 0 forbidden elements', () => {
    const src = fs.readFileSync(BRAND_LOGO_PATH, 'utf-8');
    // Codex/GPT & Kimi must be monochrome black/white via var(--color-text-primary)
    expect(src).toMatch(/\.bf-brand-codex\s*\{\s*color:\s*var\(--color-text-primary\);\s*\}/);
    expect(src).not.toMatch(/\.bf-brand-codex\s*\{\s*color:\s*var\(--bot-audio-bg\)/);
    expect(src).toMatch(/\.bf-brand-kimi\s*\{\s*color:\s*var\(--color-text-primary\);\s*\}/);
    expect(src).not.toMatch(/\.bf-brand-kimi\s*\{\s*color:\s*var\(--voice-neon-sky\)/);
    // DeepSeek must use authentic MIT @lobehub/icons whale (not legacy snail/ant blob)
    expect(src).toContain('M23.748 4.482c-.254-.124');
    expect(src).not.toContain('M22.398 5.21c-.392-.392');
    // Qwen must use authentic MIT @lobehub/icons symmetrical path (not legacy jagged clip)
    expect(src).toContain('M19.713 2.825h-5.907');
    expect(src).not.toContain('l.603-.916z');
    // Doubao MUST stay 100% untouched per Boss verbatim
    expect(src).toContain('M5.31 15.756c.172-3.75 1.883-5.999');

    const allBrands: readonly BrandId[] = [
      'agy', 'codex', 'claude', 'gemini', 'opencode', 'deepseek', 'qwen', 'kimi',
      'glm', 'minimax', 'doubao', 'grok', 'llama', 'mistral', 'generic',
    ];
    for (const b of allBrands) {
      const view = render(BrandLogo, { brand: b, size: 16 });
      const svg = view.container.querySelector('svg[data-brand]');
      expect(svg?.getAttribute('data-brand')).toBe(b);
      expect(svg?.getAttribute('viewBox')).toBe('0 0 24 24');
      expect(svg?.querySelectorAll('circle')).toHaveLength(0);
      expect(svg?.querySelectorAll('text')).toHaveLength(0);
      expect(svg?.querySelectorAll('image')).toHaveLength(0);
      const paths = svg?.querySelectorAll('path') ?? [];
      expect(paths.length).toBeGreaterThanOrEqual(b === 'opencode' ? 2 : 1);
      expect((paths[0]?.getAttribute('d') ?? '').length).toBeGreaterThan(30);
      view.unmount();
    }
  });

  it('wires <BrandLogo> across HarnessInstallCard (8/8), HarnessTermPanel, ProxyPoolPane, ProxyUpstreamForm, BudgetEnvPanel, and QuotaChannelCard', async () => {
    const engines = ['claude', 'codex', 'gemini', 'agy', 'opencode', 'deepseek', 'qwen', 'kimi'];
    mockRpcTransport(async (req) => {
      const method = String(req.method);
      if (method === 'tool.diag.harness') {
        return {
          ok: true,
          result: {
            harnesses: engines.map((v) => ({
              vendor: v,
              status: 'ok',
              version: '1.0.0',
              exe_name: `${v}-cli`,
            })),
          },
        };
      }
      if (method === 'tool.diag.env_conflicts') {
        return { ok: true, result: { conflicts: [] } };
      }
      return { ok: true, result: {} };
    });

    const installView = render(HarnessInstallCard);
    await vi.waitFor(() => {
      for (const v of engines) {
        const row = installView.container.querySelector(`[data-testid="harness-row-${v}"]`);
        expect(row?.querySelector(`svg[data-brand="${v}"]`)).toBeTruthy();
      }
    });
    installView.unmount();

    const termView = render(HarnessTermPanel, {
      activeTermId: 12,
      activeTermVendor: 'deepseek',
      activeTermMode: 'install',
      termOutput: 'installing...',
      termErr: null,
      termBusy: false,
      onRefreshHistory: vi.fn(),
      onCloseTerm: vi.fn(),
    });
    expect(termView.container.querySelector('svg[data-brand="deepseek"]')).toBeTruthy();
    termView.unmount();

    acctUsageStore.proxyConfig = {
      enabled: true,
      listening: true,
      listenPort: 41699,
      defaultCbFails: 3,
      defaultCbCooldownMs: 30000,
      failoverOn429: true,
      failoverOn5xx: true,
      maxFailoverHops: 2,
    };
    acctUsageStore.proxyLoaded = true;
    acctUsageStore.proxyUpstreams = [
      {
        id: 1,
        name: 'DeepSeek Direct',
        vendor: 'deepseek',
        protocol: 'openai',
        baseUrl: 'https://api.deepseek.com',
        authMode: 'bearer',
        priority: 10,
        weight: 100,
        cbFailThreshold: 3,
        cbCooldownMs: 30000,
        enabled: true,
        healthy: true,
        hasSecret: true,
        crossProtocolTranslate: false,
        modelMap: {},
      },
    ];
    const poolView = render(ProxyPoolPane, { activeVendor: 'deepseek' });
    expect(poolView.container.querySelector('[data-testid="proxy-filter-claude"] svg[data-brand="claude"]')).toBeTruthy();
    expect(poolView.container.querySelector('[data-testid="proxy-up-row-1"] svg[data-brand="deepseek"]')).toBeTruthy();
    poolView.unmount();

    const formView = render(ProxyUpstreamForm, {
      open: true,
      editing: null,
      defaultVendor: 'qwen',
      onClose: vi.fn(),
    });
    expect(formView.container.querySelector('svg[data-brand="qwen"]')).toBeTruthy();
    formView.unmount();

    const budgetView = render(BudgetEnvPanel, {
      byVendor: [
        { vendor: 'codex', turns: 5, inputTokens: 1000, cacheReadTokens: 200, outputTokens: 300, costUsd: 0.12 },
        { vendor: 'kimi', turns: 3, inputTokens: 500, cacheReadTokens: 0, outputTokens: 100, costUsd: 0.05 },
      ],
      budgets: [],
      scopeType: 'daily_global',
      warnUsd: '10',
      blockUsd: '20',
      warnTokens: '0',
      budgetEnabled: false,
      saving: false,
      feedback: null,
      onScopeChange: vi.fn(),
      onSaveBudget: vi.fn(),
    });
    expect(budgetView.container.querySelector('[data-testid="usage-vendor-table"] svg[data-brand="codex"]')).toBeTruthy();
    expect(budgetView.container.querySelector('[data-testid="usage-vendor-table"] svg[data-brand="kimi"]')).toBeTruthy();
    budgetView.unmount();

    const quotaView = render(QuotaChannelCard, {
      prov: { id: 1, label: 'Claude', vendor: 'claude', active: true, healthy: true },
      vendorQuota: undefined,
      usage: undefined,
      probing: false,
      failed: false,
      budgetLimitUsd: 0,
      controlOnly: false,
    });
    expect(quotaView.container.querySelector('[data-testid="quota-channel-claude"] svg[data-brand="claude"]')).toBeTruthy();
    quotaView.unmount();
  });

  it('BF-1154 v2: renders 4-layer zero-filter Google 4-color icons for agy (3 radialGradients) & gemini (exact MIT lobe-icons 3 linearGradients) with unique $props.id() IDs & 0 hardcoded hex', () => {
    const brandSrc = fs.readFileSync(BRAND_LOGO_PATH, 'utf-8');
    const tokensSrc = fs.readFileSync(TOKENS_CSS_PATH, 'utf-8');

    // BF-ARCH-27c: BrandLogo.svelte must contain ZERO hardcoded #hex literals; tokens live in tokens.css
    expect(brandSrc).not.toMatch(/#[0-9a-fA-F]{3,8}\b/);
    expect(tokensSrc).toContain('--brand-google-blue: #3186ff;');
    expect(tokensSrc).toContain('--brand-google-red: #f94543;');
    expect(tokensSrc).toContain('--brand-google-yellow: #fabc12;');
    expect(tokensSrc).toContain('--brand-google-green: #08b962;');

    // Antigravity: 4 stacked paths (base --brand-google-blue + 3 radialGradients: green/red/yellow), 0 <filter>
    const agyA = render(BrandLogo, { brand: 'agy', size: 24 });
    const agyB = render(BrandLogo, { brand: 'agy', size: 18 });
    const agySvgA = agyA.container.querySelector('svg[data-brand="agy"]');
    const agySvgB = agyB.container.querySelector('svg[data-brand="agy"]');
    expect(agySvgA?.querySelectorAll('filter')).toHaveLength(0);
    expect(agySvgA?.querySelectorAll('feGaussianBlur')).toHaveLength(0);
    const agyRadsA = Array.from(agySvgA?.querySelectorAll('defs radialGradient') ?? []);
    const agyRadsB = Array.from(agySvgB?.querySelectorAll('defs radialGradient') ?? []);
    expect(agyRadsA).toHaveLength(3);
    expect(agyRadsB).toHaveLength(3);
    const agyIdsA = agyRadsA.map((g) => g.getAttribute('id') ?? '');
    const agyIdsB = agyRadsB.map((g) => g.getAttribute('id') ?? '');
    expect(agyIdsA[0]).toMatch(/^bf-agy-g-.+/);
    expect(agyIdsA[1]).toMatch(/^bf-agy-r-.+/);
    expect(agyIdsA[2]).toMatch(/^bf-agy-y-.+/);
    for (let i = 0; i < 3; i++) {
      expect(agyIdsA[i]).not.toBe(agyIdsB[i]);
      expect(agyRadsA[i]?.getAttribute('gradientUnits')).toBe('userSpaceOnUse');
    }
    const agyPathsA = Array.from(agySvgA?.querySelectorAll('path') ?? []);
    expect(agyPathsA).toHaveLength(4);
    expect(agyPathsA[0]?.getAttribute('fill')).toBe('var(--brand-google-blue)');
    expect(agyPathsA[1]?.getAttribute('fill')).toBe(`url(#${agyIdsA[0]})`);
    expect(agyPathsA[2]?.getAttribute('fill')).toBe(`url(#${agyIdsA[1]})`);
    expect(agyPathsA[3]?.getAttribute('fill')).toBe(`url(#${agyIdsA[2]})`);
    const agyStopStyles = Array.from(agySvgA?.querySelectorAll('stop') ?? [])
      .map((s) => s.getAttribute('style') ?? '')
      .join(' ');
    expect(agyStopStyles).toContain('var(--brand-google-green)');
    expect(agyStopStyles).toContain('var(--brand-google-red)');
    expect(agyStopStyles).toContain('var(--brand-google-yellow)');
    agyA.unmount();
    agyB.unmount();

    // Gemini: exact MIT lobe-icons 4-layer zero-filter composition (base blue + 3 alpha linearGradients)
    const gemA = render(BrandLogo, { brand: 'gemini', size: 24 });
    const gemB = render(BrandLogo, { brand: 'gemini', size: 18 });
    const gemSvgA = gemA.container.querySelector('svg[data-brand="gemini"]');
    const gemSvgB = gemB.container.querySelector('svg[data-brand="gemini"]');
    expect(gemSvgA?.querySelectorAll('filter')).toHaveLength(0);
    expect(gemSvgA?.querySelectorAll('feGaussianBlur')).toHaveLength(0);
    const gemGradsA = Array.from(gemSvgA?.querySelectorAll('defs linearGradient') ?? []);
    const gemGradsB = Array.from(gemSvgB?.querySelectorAll('defs linearGradient') ?? []);
    expect(gemGradsA).toHaveLength(3);
    expect(gemGradsB).toHaveLength(3);
    const gemIdsA = gemGradsA.map((g) => g.getAttribute('id') ?? '');
    const gemIdsB = gemGradsB.map((g) => g.getAttribute('id') ?? '');
    expect(gemIdsA[0]).toMatch(/^bf-gem-g-.+/);
    expect(gemIdsA[1]).toMatch(/^bf-gem-r-.+/);
    expect(gemIdsA[2]).toMatch(/^bf-gem-y-.+/);
    for (let i = 0; i < 3; i++) {
      expect(gemIdsA[i]).not.toBe(gemIdsB[i]);
      expect(gemGradsA[i]?.getAttribute('gradientUnits')).toBe('userSpaceOnUse');
    }
    expect([gemGradsA[0]?.getAttribute('x1'), gemGradsA[0]?.getAttribute('y1'), gemGradsA[0]?.getAttribute('x2'), gemGradsA[0]?.getAttribute('y2')]).toEqual(['7', '15.5', '11', '12']);
    expect([gemGradsA[1]?.getAttribute('x1'), gemGradsA[1]?.getAttribute('y1'), gemGradsA[1]?.getAttribute('x2'), gemGradsA[1]?.getAttribute('y2')]).toEqual(['8', '5.5', '11.5', '11']);
    expect([gemGradsA[2]?.getAttribute('x1'), gemGradsA[2]?.getAttribute('y1'), gemGradsA[2]?.getAttribute('x2'), gemGradsA[2]?.getAttribute('y2')]).toEqual(['3.5', '13.5', '17.5', '12']);
    const gemPathsA = Array.from(gemSvgA?.querySelectorAll('path') ?? []);
    expect(gemPathsA).toHaveLength(4);
    expect(gemPathsA[0]?.getAttribute('fill')).toBe('var(--brand-google-blue)');
    expect(gemPathsA[1]?.getAttribute('fill')).toBe(`url(#${gemIdsA[0]})`);
    expect(gemPathsA[2]?.getAttribute('fill')).toBe(`url(#${gemIdsA[1]})`);
    expect(gemPathsA[3]?.getAttribute('fill')).toBe(`url(#${gemIdsA[2]})`);
    gemA.unmount();
    gemB.unmount();

    // All 13 other brands remain solid currentColor with 0 gradients & 0 filters
    const monoBrands: readonly BrandId[] = [
      'codex', 'claude', 'opencode', 'deepseek', 'qwen', 'kimi',
      'glm', 'minimax', 'doubao', 'grok', 'llama', 'mistral', 'generic',
    ];
    for (const b of monoBrands) {
      const view = render(BrandLogo, { brand: b, size: 16 });
      const svg = view.container.querySelector(`svg[data-brand="${b}"]`);
      expect(svg?.querySelectorAll('linearGradient')).toHaveLength(0);
      expect(svg?.querySelectorAll('radialGradient')).toHaveLength(0);
      expect(svg?.querySelectorAll('filter')).toHaveLength(0);
      expect(svg?.querySelector('path')?.getAttribute('fill')).toBe('currentColor');
      view.unmount();
    }
  });

  it('BF-1195: renders Qwen in official electric blue (--brand-qwen-blue, never purple) and Kimi monochrome K with official blue upper-right dot (--brand-kimi-blue)', () => {
    const brandSrc = fs.readFileSync(BRAND_LOGO_PATH, 'utf-8');
    const tokensSrc = fs.readFileSync(TOKENS_CSS_PATH, 'utf-8');

    // Token definitions for light (#082dff) & dark (#3b6dff) Qwen blue + Kimi droplet blue (#1783ff)
    expect(tokensSrc).toContain('--brand-qwen-blue: #082dff;');
    expect(tokensSrc).toContain('--brand-qwen-blue: #3b6dff;');
    expect(tokensSrc).toContain('--brand-kimi-blue: #1783ff;');

    // Qwen uses --brand-qwen-blue instead of legacy purple --bot-visual-bg; 0 hardcoded hex in BrandLogo.svelte
    expect(brandSrc).toMatch(/\.bf-brand-qwen\s*\{\s*color:\s*var\(--brand-qwen-blue\);\s*\}/);
    expect(brandSrc).not.toMatch(/\.bf-brand-qwen\s*\{\s*color:\s*var\(--bot-visual-bg\)/);
    expect(brandSrc).not.toMatch(/#[0-9a-fA-F]{3,8}\b/);

    // Kimi renders 2 <path> layers: monochrome K-body (currentColor) + blue upper-right dot (var(--brand-kimi-blue))
    const kimiView = render(BrandLogo, { brand: 'kimi', size: 20 });
    const kimiSvg = kimiView.container.querySelector('svg[data-brand="kimi"]');
    const kimiPaths = Array.from(kimiSvg?.querySelectorAll('path') ?? []);
    expect(kimiPaths).toHaveLength(2);
    expect(kimiPaths[0]?.getAttribute('fill')).toBe('currentColor');
    expect(kimiPaths[0]?.getAttribute('d')).toContain('M11.065 11.199');
    expect(kimiPaths[1]?.getAttribute('data-brand-accent')).toBe('kimi-dot');
    expect(kimiPaths[1]?.getAttribute('fill')).toBe('var(--brand-kimi-blue)');
    expect(kimiPaths[1]?.getAttribute('d')).toContain('M21.846 0a1.923 1.923');
    kimiView.unmount();

    // Negative/boundary: non-Kimi brands (qwen, codex, deepseek, unknown fallback) never emit kimi-dot accent
    for (const other of ['qwen', 'codex', 'deepseek', 'unknown-vendor-xyz']) {
      const v = render(BrandLogo, { brand: other, size: 16 });
      expect(v.container.querySelector('[data-brand-accent="kimi-dot"]')).toBeNull();
      v.unmount();
    }
  });
});

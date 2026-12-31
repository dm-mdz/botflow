import { render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it } from 'vitest';
import { deriveResponsiveShellMode } from '@botflow/core/viewmodels';

async function readUiText(relFromUiRoot: string): Promise<string> {
  const fsId: string = 'node:fs';
  const fsMod = (await import(/* @vite-ignore */ fsId)) as {
    readFileSync: (p: string, enc: 'utf-8') => string;
  };
  return fsMod.readFileSync(relFromUiRoot, 'utf-8');
}
import { acctUsageStore } from '../bindings/acct_usage.svelte';
import { catalogStore, normalizeHarnessDiagItem } from '../bindings/catalog.svelte';
import { clusterStore } from '../bindings/cluster.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import PhoneLeftDrawer from '../shells/compact/CompactLeftDrawer.svelte';
import QuotaPopover from '../shells/wide/sidebar/QuotaPopover.svelte';
import {
  clearQuotaSwrCache,
  computeQuotaCardDisplay,
  isCodexNo5hPlan,
  parseQuotaResponse,
} from '../lib/quota_fetch_helper';
import { mockRpcTransport } from './test_harness';

describe('BF-764 (iPad Portrait -> PhoneShell + Grip Separation) & BF-766 (Codex Plus vs Pro/No-5h & Exhausted)', () => {
  beforeEach(() => {
    clearQuotaSwrCache();
    prefsStore.setLang('zh-CN');
    acctUsageStore.providers = [
      { id: 77, vendor: 'codex', label: 'Codex CLI', active: true, hasSecret: false, authKind: 'cli' },
    ];
    acctUsageStore.quotaByProvider = {};
    acctUsageStore.quotaByDevice = {};
    acctUsageStore.selectedQuotaDeviceId = '';
    clusterStore.nodes = [];
    catalogStore.harnessDiag = {
      codex: normalizeHarnessDiagItem({
        vendor: 'codex',
        cli: 'codex',
        path: '/usr/local/bin/codex',
        status: 'ok',
        logged_in: true,
        installed: true,
        version: '0.25.0',
      }),
    };
    workspaceStore.bots = [
      {
        id: 201,
        projId: 1,
        groupId: null,
        name: 'Codex Worker',
        role: '研发',
        vendor: 'codex',
        model: 'gpt-5.3-codex',
        reasoningTier: 'high',
        permMode: 'default',
        isManager: false,
        sortOrder: 0,
        hidden: false,
        pinned: false,
        handoffSummary: '',
        execDeviceId: 'local',
        bindEpoch: 1,
        extraDirs: [],
      },
    ];
    routerStore.selectedBotId = 201;
  });

  afterEach(() => {
    mockRpcTransport(null);
    clearQuotaSwrCache();
  });

  it('BF-764: routes iPad Portrait 820x1180 regular to phone_portrait, Landscape to three_pane, and separates .bf-hm-grip from card header pills', async () => {
    expect(
      deriveResponsiveShellMode(
        { width: 820, height: 1180, formFactor: 'tablet', sizeClass: 'regular', orientation: 'portrait' },
        true,
      ),
    ).toBe('phone_portrait');
    expect(
      deriveResponsiveShellMode(
        { width: 1180, height: 820, formFactor: 'tablet', sizeClass: 'regular', orientation: 'landscape' },
        true,
      ),
    ).toBe('three_pane');
    expect(
      deriveResponsiveShellMode(
        { width: 1024, height: 768, formFactor: 'tablet', sizeClass: 'regular', orientation: 'landscape' },
        true,
      ),
    ).toBe('three_pane');
    expect(
      deriveResponsiveShellMode(
        { width: 390, height: 844, formFactor: 'phone', sizeClass: 'compact', orientation: 'portrait' },
        true,
      ),
    ).toBe('phone_portrait');
    expect(
      deriveResponsiveShellMode(
        { width: 820, height: 1180, formFactor: 'desktop', sizeClass: 'regular', orientation: 'portrait' },
        false,
      ),
    ).toBe('three_pane');

    const homeProjectCardCss = await readUiText('src/shells/wide/home/home_project_card.css');
    expect(homeProjectCardCss).toMatch(/\.bf-hm-slot\s*\{[^}]*padding-top:\s*10px/);
    expect(homeProjectCardCss).toMatch(/\.bf-hm-grip\s*\{[^}]*top:\s*-2px/);
  });

  it('BF-766: Codex Plus renders both 5h and 7d windows cleanly on desktop QuotaPopover & phone drawer', async () => {
    const reset5h = Date.now() + 2 * 3600_000 + 15 * 60_000;
    const reset7d = Date.now() + 3 * 86400_000;
    mockRpcTransport(async (req) => {
      if (req.method === 'acct.quota.get' || req.method === 'acct.quota.probe') {
        return {
          ok: true,
          result: {
            vendor: 'codex',
            valid: true,
            stale: false,
            data_source: 'exact',
            plan_type: 'plus',
            remaining_ratio: 0.42,
            buckets: [
              { group: 'Codex', window: '5h', remaining_ratio: 0.42, reset_ms: reset5h },
              { group: 'Codex', window: '7d', remaining_ratio: 0.81, reset_ms: reset7d },
            ],
          },
        };
      }
      if (req.method === 'acct.usage.query') return { ok: true, result: { turns: [] } };
      if (req.method === 'acct.budget.get') return { ok: true, result: {} };
      return { ok: true, result: {} };
    });

    const qp = render(QuotaPopover, { open: true, onClose: () => {} });
    await waitFor(() => {
      const box = screen.getByTestId('quota-buckets-codex');
      expect(box.textContent).toContain('5h');
      expect(box.textContent).toContain('42%');
      expect(box.textContent).toContain('7d');
      expect(box.textContent).toContain('81%');
    });
    qp.unmount();

    const drawer = render(PhoneLeftDrawer, {
      open: true,
      initialQuotaExpanded: true,
      onClose: () => {},
      onOpenSubpage: () => {},
      onOpenPair: () => {},
    });
    await waitFor(() => {
      const box = screen.getByTestId('quota-buckets-codex');
      expect(box.textContent).toContain('5h');
      expect(box.textContent).toContain('42%');
      expect(box.textContent).toContain('7d');
      expect(box.textContent).toContain('81%');
    });
    drawer.unmount();
  });

  it('BF-766: Codex Pro / 10x / 20x / 50x NEVER fabricates a bogus 5h bar on desktop or phone', async () => {
    for (const plan of ['pro', 'codex_pro', 'pro_10x', '20x', '50x']) {
      expect(isCodexNo5hPlan(plan), plan).toBe(true);
    }
    expect(isCodexNo5hPlan('plus')).toBe(false);

    const reset7d = Date.now() + 4 * 86400_000;
    const parsed20x = parseQuotaResponse('codex', {
      vendor: 'codex',
      valid: true,
      plan_type: 'pro_20x',
      windows: [
        { window: '5h', remaining_ratio: 1.0 },
        { window: '7d', used_pct: 35, reset_ms: reset7d },
      ],
    });
    expect(parsed20x?.buckets).toHaveLength(1);
    expect(parsed20x?.buckets?.[0]?.window).toBe('7d');
    expect(parsed20x?.buckets?.[0]?.remainingRatio).toBeCloseTo(0.65, 2);

    mockRpcTransport(async (req) => {
      if (req.method === 'acct.quota.get' || req.method === 'acct.quota.probe') {
        return {
          ok: true,
          result: {
            vendor: 'codex',
            valid: true,
            stale: false,
            data_source: 'exact',
            plan_type: 'pro_50x',
            remaining_ratio: 0.72,
            buckets: [{ group: 'Codex', window: '7d', remaining_ratio: 0.72, reset_ms: reset7d }],
          },
        };
      }
      if (req.method === 'acct.usage.query') return { ok: true, result: { turns: [] } };
      if (req.method === 'acct.budget.get') return { ok: true, result: {} };
      return { ok: true, result: {} };
    });

    const qp = render(QuotaPopover, { open: true, onClose: () => {} });
    await waitFor(() => {
      const box = screen.getByTestId('quota-buckets-codex');
      expect(box.textContent).toContain('7d');
      expect(box.textContent).toContain('72%');
      expect(box.textContent).not.toContain('5h');
    });
    qp.unmount();

    const drawer = render(PhoneLeftDrawer, {
      open: true,
      initialQuotaExpanded: true,
      onClose: () => {},
      onOpenSubpage: () => {},
      onOpenPair: () => {},
    });
    await waitFor(() => {
      const box = screen.getByTestId('quota-buckets-codex');
      expect(box.textContent).toContain('7d');
      expect(box.textContent).toContain('72%');
      expect(box.textContent).not.toContain('5h');
    });
    drawer.unmount();
  });

  it('BF-766: Codex exhausted (remaining_ratio=0 / used_pct=100 / exhausted=true) renders 0% + 已耗尽 + real reset time and NEVER falls back to 100%/满额', async () => {
    const resetMs = Date.now() + 3 * 3600_000 + 20 * 60_000;

    // 1) Overall exhausted payload without buckets (e.g. Codex Pro 10x exhausted)
    const parsedOverall = parseQuotaResponse('codex', {
      vendor: 'codex',
      valid: true,
      plan_type: 'pro_10x',
      used_pct: 100,
      exhausted: true,
      reset_ms: resetMs,
    });
    expect(parsedOverall?.dataSource).toBe('exact');
    expect(parsedOverall?.remainingRatio).toBe(0);
    expect(parsedOverall?.exhausted).toBe(true);
    expect(parsedOverall?.resetAt).toBe(resetMs);

    // 2) Single-source computeQuotaCardDisplay on exhausted overall payload -> 0% / 已耗尽 / real reset, NEVER 100%/满额/5h
    const overallCard = computeQuotaCardDisplay(parsedOverall ?? undefined, undefined, 0, true);
    expect(overallCard.barPct).toBe(0);
    expect(overallCard.exhausted).toBe(true);
    expect(overallCard.badgeText).toContain('0%');
    expect(overallCard.badgeText).toContain('已耗尽');
    expect(overallCard.badgeText).not.toContain('满额');
    expect(overallCard.metaRight).toMatch(/3:2[0-9]|3:1[0-9]/);

    // 3) Live Desktop QuotaPopover + PhoneLeftDrawer exhausted rendering with real reset time
    mockRpcTransport(async (req) => {
      if (req.method === 'acct.quota.get' || req.method === 'acct.quota.probe') {
        return {
          ok: true,
          result: {
            vendor: 'codex',
            valid: true,
            stale: false,
            data_source: 'exact',
            plan_type: 'pro_20x',
            remaining_ratio: 0,
            used_pct: 100,
            exhausted: true,
            reset_ms: resetMs,
            buckets: [
              { group: 'Codex', window: '7d', remaining_ratio: 0, used_pct: 100, exhausted: true, reset_ms: resetMs },
            ],
          },
        };
      }
      if (req.method === 'acct.usage.query') return { ok: true, result: { turns: [] } };
      if (req.method === 'acct.budget.get') return { ok: true, result: {} };
      return { ok: true, result: {} };
    });

    const qp = render(QuotaPopover, { open: true, onClose: () => {} });
    await waitFor(() => {
      const box = screen.getByTestId('quota-buckets-codex');
      expect(box.textContent).toContain('7d');
      expect(box.textContent).toContain('0%');
      expect(box.textContent).toContain('已耗尽');
      expect(box.textContent).not.toContain('5h');
      expect(box.textContent).not.toContain('满额');
      expect(box.textContent).toMatch(/3:2[0-9]|3:1[0-9]/);
    });
    qp.unmount();

    const drawer = render(PhoneLeftDrawer, {
      open: true,
      initialQuotaExpanded: true,
      onClose: () => {},
      onOpenSubpage: () => {},
      onOpenPair: () => {},
    });
    await waitFor(() => {
      const box = screen.getByTestId('quota-buckets-codex');
      expect(box.textContent).toContain('7d');
      expect(box.textContent).toContain('0%');
      expect(box.textContent).toContain('已耗尽');
      expect(box.textContent).not.toContain('5h');
      expect(box.textContent).not.toContain('满额');
      expect(box.textContent).toMatch(/3:2[0-9]|3:1[0-9]/);
    });
    drawer.unmount();
  });
});

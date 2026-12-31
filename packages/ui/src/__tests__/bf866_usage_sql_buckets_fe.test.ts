import fs from 'node:fs';
import path from 'node:path';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import type { RpcMethodName } from '@botflow/core/protocol';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot } from '../bindings/workspace_normalizers';
import UsagePane from '../components/settings/usage/UsagePane.svelte';
import UsageVendorShareCard from '../components/settings/usage/UsageVendorShareCard.svelte';
import UsageVisualCharts from '../components/settings/usage/UsageVisualCharts.svelte';
import { normalizeUsageQueryResponse } from '../components/settings/usage/usage_wire';
import { resetTestHarness } from './test_harness';

function localIsoDay(offsetDays = 0, now: Date = new Date()): string {
  const d = new Date(now.getFullYear(), now.getMonth(), now.getDate() + offsetDays);
  return `${d.getFullYear()}-${String(d.getMonth() + 1).padStart(2, '0')}-${String(d.getDate()).padStart(2, '0')}`;
}

describe('BF-866 S5 SINK-1B: UsagePane direct 4875 SQLite GROUP BY bucket consumption', () => {
  beforeEach(() => {
    resetTestHarness();
    vi.restoreAllMocks();
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
  });

  it('deletes usage_analytics.ts and keeps usage_wire.ts slimmed <= 210 lines', () => {
    const usageDir = path.resolve(__dirname, '../components/settings/usage');
    expect(fs.existsSync(path.join(usageDir, 'usage_analytics.ts'))).toBe(false);
    const wireLines = fs.readFileSync(path.join(usageDir, 'usage_wire.ts'), 'utf8').trimEnd().split(/\r?\n/).length;
    expect(wireLines).toBeLessThanOrEqual(210);
  });

  it('consumes 4875 SQL summary, 24h hourly_buckets, and by_vendor/by_model/by_project/by_bot directly even with empty turns[] and hides sampled badge', async () => {
    const today = localIsoDay(0);
    workspaceStore.projects = [
      { id: 7, projUid: 'p7', name: 'ApolloCore', description: '', workspacePath: '/ws', managerBotId: 21, archived: false, stages: [], homeModulesOrder: [] },
      { id: 8, projUid: 'p8', name: 'OrionMobile', description: '', workspacePath: '/ws2', managerBotId: 22, archived: false, stages: [], homeModulesOrder: [] },
    ];
    workspaceStore.bots = [
      normalizeBot({ id: 21, proj_id: 7, name: 'ArchBot', vendor: 'codex', model: 'gpt-5.4' }),
      normalizeBot({ id: 22, proj_id: 8, name: 'QaBot', vendor: 'claude', model: 'claude-sonnet-4-5' }),
    ];

    const hourlyBuckets = Array.from({ length: 24 }, (_, hour) => ({
      hour,
      date: today,
      turns: hour === 10 ? 150 : hour === 16 ? 350 : 0,
      input_tokens: hour === 10 ? 300_000 : hour === 16 ? 700_000 : 0,
      output_tokens: hour === 10 ? 100_000 : hour === 16 ? 200_000 : 0,
      cache_read_tokens: hour === 10 ? 1_600_000 : hour === 16 ? 4_100_000 : 0,
      cache_creation_tokens: 0,
      reasoning_tokens: 0,
      total_tokens: hour === 10 ? 2_000_000 : hour === 16 ? 5_000_000 : 0,
      cost_usd: hour === 10 ? 3.5 : hour === 16 ? 8.5 : 0,
      cache_hit_ratio: hour === 16 ? 0.854 : 0.842,
      cache_hit_pct: hour === 16 ? 85.4 : hour === 10 ? 84.2 : 0,
      pct: hour === 16 ? 100 : hour === 10 ? 40 : 4,
    }));

    const callRpc = async <T = unknown>(method: RpcMethodName, params?: Record<string, unknown>): Promise<T> => {
      if (method === 'acct.budget.get') return { budgets: [] } as T;
      if (method === 'acct.usage.query') {
        if (params?.limit === 1) return { daily_buckets: [] } as T;
        return {
          summary: {
            row_count: 1500,
            input_tokens: 1_000_000,
            output_tokens: 300_000,
            cache_read_tokens: 5_700_000,
            cache_creation_tokens: 0,
            reasoning_tokens: 0,
            total_tokens: 7_000_000,
            effective_billed_tokens: 1_300_000,
            cache_hit_ratio: 0.8507,
            cache_hit_pct: 85.1,
            cost_usd: 12.0,
          },
          daily_buckets: [
            {
              date: today,
              turns: 1500,
              input_tokens: 1_000_000,
              output_tokens: 300_000,
              cache_read_tokens: 5_700_000,
              cache_creation_tokens: 0,
              reasoning_tokens: 0,
              total_tokens: 7_000_000,
              cost_usd: 12.0,
              cache_hit_pct: 85.1,
            },
          ],
          hourly_buckets: hourlyBuckets,
          by_vendor: [
            { vendor: 'codex', turns: 1000, input_tokens: 700_000, output_tokens: 200_000, cache_read_tokens: 4_100_000, total_tokens: 5_000_000, cost_usd: 8.5, cache_hit_pct: 85.4, pct: 71 },
            { vendor: 'claude', turns: 500, input_tokens: 300_000, output_tokens: 100_000, cache_read_tokens: 1_600_000, total_tokens: 2_000_000, cost_usd: 3.5, cache_hit_pct: 84.2, pct: 29 },
          ],
          by_model: [
            { model: 'gpt-5.4', vendor: 'codex', turns: 1000, input_tokens: 700_000, output_tokens: 200_000, cache_read_tokens: 4_100_000, total_tokens: 5_000_000, cost_usd: 8.5, cache_hit_pct: 85.4, pct: 71 },
            { model: 'claude-sonnet-4-5', vendor: 'claude', turns: 500, input_tokens: 300_000, output_tokens: 100_000, cache_read_tokens: 1_600_000, total_tokens: 2_000_000, cost_usd: 3.5, cache_hit_pct: 84.2, pct: 29 },
          ],
          by_project: [
            { proj_id: 7, turns: 1000, input_tokens: 700_000, output_tokens: 200_000, cache_read_tokens: 4_100_000, total_tokens: 5_000_000, cost_usd: 8.5, cache_hit_pct: 85.4, pct: 71 },
            { proj_id: 8, turns: 500, input_tokens: 300_000, output_tokens: 100_000, cache_read_tokens: 1_600_000, total_tokens: 2_000_000, cost_usd: 3.5, cache_hit_pct: 84.2, pct: 29 },
          ],
          by_bot: [
            { bot_id: 21, turns: 1000, input_tokens: 700_000, output_tokens: 200_000, cache_read_tokens: 4_100_000, total_tokens: 5_000_000, cost_usd: 8.5, cache_hit_pct: 85.4, pct: 71 },
            { bot_id: 22, turns: 500, input_tokens: 300_000, output_tokens: 100_000, cache_read_tokens: 1_600_000, total_tokens: 2_000_000, cost_usd: 3.5, cache_hit_pct: 84.2, pct: 29 },
          ],
          turns: [],
        } as T;
      }
      return {} as T;
    };

    const view = render(UsagePane, { projId: null, callRpc });
    await waitFor(() => {
      expect(screen.getByTestId('usage-hero-total').textContent).toContain('7M');
    });

    // Authoritative 4875 summary metrics rendered directly
    expect(screen.getByTestId('usage-hero-billed').textContent).toContain('1.3M');
    expect(screen.getByTestId('usage-hero-cache-hit').textContent).toContain('85.1%');

    // Vendor / Project / Bot / Model tabs render directly from 4875 SQL buckets with 0 sampled badge
    expect(screen.getByTestId('usage-rank-row-0').textContent).toContain('CODEX');
    expect(screen.getByTestId('usage-rank-row-0').textContent).toContain('71%');
    expect(screen.queryByTestId('usage-sampled-badge')).toBeNull();

    await fireEvent.click(screen.getByTestId('usage-rank-tab-project'));
    await tick();
    expect(screen.queryByTestId('usage-sampled-badge')).toBeNull();
    expect(screen.getByTestId('usage-rank-row-0').textContent).toContain('ApolloCore');
    expect(screen.getByTestId('usage-rank-row-1').textContent).toContain('OrionMobile');

    await fireEvent.click(screen.getByTestId('usage-rank-tab-bot'));
    await tick();
    expect(screen.queryByTestId('usage-sampled-badge')).toBeNull();
    expect(screen.getByTestId('usage-rank-row-0').textContent).toContain('ArchBot');
    expect(screen.getByTestId('usage-rank-row-1').textContent).toContain('QaBot');

    await fireEvent.click(screen.getByTestId('usage-rank-tab-model'));
    await tick();
    expect(screen.queryByTestId('usage-sampled-badge')).toBeNull();
    expect(screen.getByTestId('usage-rank-row-0').textContent).toContain('gpt-5.4');
    expect(screen.getByTestId('usage-rank-row-1').textContent).toContain('claude-sonnet-4-5');

    // 1d range renders 24 SQL hourly_buckets directly (with turns=[]) & tooltip shows SQL cache_hit_pct
    await fireEvent.click(screen.getByTestId('usage-range-1d'));
    await waitFor(() => {
      expect(screen.getByTestId('usage-hourly-bar-chart')).toBeTruthy();
    });
    expect(screen.getByTestId('usage-hourly-bar-chart').querySelectorAll('.bf-bar-col')).toHaveLength(24);
    const bar16 = screen.getByTestId('usage-hour-bar-16');
    await fireEvent.mouseEnter(bar16);
    await tick();
    expect(screen.getByTestId('usage-bar-tooltip').textContent).toContain('5M');
    expect(screen.getByTestId('usage-bar-tooltip').textContent).toContain('85.4%');
    view.unmount();
  });

  it('UsageVendorShareCard uses precomputed SQL pct & totalTokens and UsageVisualCharts renders 24-slot empty fallback when hourlyBuckets omitted', async () => {
    const shareView = render(UsageVendorShareCard, {
      byVendor: [
        { vendor: 'codex', turns: 10, inputTokens: 100, cacheReadTokens: 0, outputTokens: 50, totalTokens: 9_999, pct: 88, costUsd: 1.2 },
      ],
    });
    expect(screen.getByTestId('usage-share-row-codex').textContent).toContain('9,999 tok · 88%');
    shareView.unmount();

    const parsed = normalizeUsageQueryResponse({
      hourly_buckets: [],
      by_model: [{ model: 'm1', vendor: 'v1', turns: 2, input_tokens: 10, output_tokens: 5, cache_read_tokens: 0, total_tokens: 15, cost_usd: 0.01, pct: 100 }],
    });
    expect(parsed.hasAuthoritativeHourly).toBe(true);
    expect(parsed.hasAuthoritativeModel).toBe(true);

    const chartView = render(UsageVisualCharts, { range: '1d', turns: [], byVendor: [] });
    await tick();
    expect(screen.getByTestId('usage-hourly-bar-chart').querySelectorAll('.bf-bar-col')).toHaveLength(24);
    chartView.unmount();
  });
});

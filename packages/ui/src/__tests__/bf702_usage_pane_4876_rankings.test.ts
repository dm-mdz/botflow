import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import type { RpcMethodName } from '@botflow/core/protocol';
import { acctUsageStore } from '../bindings/acct_usage.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot } from '../bindings/workspace_normalizers';
import UsagePane from '../components/settings/usage/UsagePane.svelte';
import { resetTestHarness } from './test_harness';

function localIsoDay(offsetDays: number, now: Date = new Date()): string {
  const d = new Date(now.getFullYear(), now.getMonth(), now.getDate() + offsetDays);
  return `${d.getFullYear()}-${String(d.getMonth() + 1).padStart(2, '0')}-${String(d.getDate()).padStart(2, '0')}`;
}

describe('BF-702 1:1 Prototype Layout & 4875 Outage Snapshot Integrity', () => {
  beforeEach(() => {
    resetTestHarness();
    acctUsageStore.usageRecords = [];
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
  });

  it('renders Boss-signed 4-row grid: split 2-card hero, exact 4 KPI cards incl. 平均单轮消耗, full-width trend w/ 0 duplicate vendor card, and 2-col bottom breakdown + daily table', async () => {
    const now = new Date();
    workspaceStore.projects = [
      { id: 1, projUid: 'p1', name: 'BotFlow_C', description: '', workspacePath: '/ws', managerBotId: 10, archived: false, stages: [], homeModulesOrder: [] },
    ];
    workspaceStore.bots = [
      normalizeBot({ id: 10, proj_id: 1, name: 'DirectorBot', vendor: 'codex', model: 'gpt-5.4' }),
    ];

    const callRpc = async <T = unknown>(
      method: RpcMethodName,
      params?: Record<string, unknown>,
    ): Promise<T> => {
      if (method === 'acct.budget.get') {
        return {
          budgets: [
            { scope_type: 'global', scope_id: 0, warn_usd: 10, block_usd: 20, warn_tokens: 0, enabled: true },
          ],
        } as T;
      }
      if (method === 'acct.usage.query') {
        if (params?.limit === 1) {
          return { daily_buckets: [] } as T;
        }
        return {
          summary: {
            row_count: 1200,
            input_tokens: 2_100_000,
            output_tokens: 800_000,
            cache_read_tokens: 8_000_000,
            cache_creation_tokens: 0,
            reasoning_tokens: 0,
            cost_usd: 24.0,
          },
          daily_buckets: [
            {
              date: localIsoDay(0, now),
              turns: 400,
              input_tokens: 700_000,
              output_tokens: 250_000,
              cache_read_tokens: 2_650_000,
              cache_creation_tokens: 0,
              reasoning_tokens: 0,
              cost_usd: 14.0,
            },
          ],
          by_vendor: [
            {
              vendor: 'codex',
              turns: 1200,
              input_tokens: 2_100_000,
              output_tokens: 800_000,
              cache_read_tokens: 8_000_000,
              total_tokens: 10_900_000,
              cost_usd: 24.0,
              pct: 100,
            },
          ],
          by_model: [
            {
              model: 'gpt-5.4',
              vendor: 'codex',
              turns: 1200,
              input_tokens: 2_100_000,
              output_tokens: 800_000,
              cache_read_tokens: 8_000_000,
              total_tokens: 10_900_000,
              cost_usd: 24.0,
              pct: 100,
            },
          ],
          turns: Array.from({ length: 500 }, (_, i) => ({
            turn_id: i + 1,
            proj_id: 1,
            bot_id: 10,
            vendor: 'codex',
            model: 'gpt-5.4',
            input_tokens: 1000,
            output_tokens: 400,
            cache_read_tokens: 7600,
            cost_usd: 0.02,
            created_ms: now.getTime() - i * 1000,
          })),
        } as T;
      }
      return {} as T;
    };

    const view = render(UsagePane, { projId: 1, callRpc });
    await waitFor(() => {
      expect(screen.getByTestId('usage-hero-total').textContent).toContain('10.9M');
    });

    // Row 1: Split 2-card hero (Left: total + cache hit + submetrics; Right: cost + daily budget progress)
    const heroGrid = screen.getByTestId('usage-hero-grid');
    expect(heroGrid.querySelectorAll('.bf-hero-card')).toHaveLength(2);
    expect(screen.getByTestId('usage-hero-card')).toBeTruthy();
    expect(screen.getByTestId('usage-hero-budget-card')).toBeTruthy();
    expect(screen.getByTestId('usage-kpi-turns').textContent).toContain('1,200');
    expect(screen.getByTestId('usage-hero-cache-saved').textContent).toContain('8M');
    expect(screen.getByTestId('usage-kpi-cost').textContent).toContain('$24.0000');
    expect(screen.getByTestId('usage-hero-budget-card').textContent).toContain('今日 $14.00 / 熔断 $20.00 (70%)');

    // Row 2: Crisp 4-card KPI strip incl. 平均单轮消耗 (NO 5th orphan card!)
    const kpiStrip = screen.getByTestId('usage-kpi-strip');
    expect(kpiStrip.querySelectorAll('.bf-kpi')).toHaveLength(4);
    expect(screen.getByTestId('usage-kpi-avg-per-turn').textContent).toContain('平均单轮消耗');
    expect(screen.getByTestId('usage-kpi-avg-per-turn').textContent).toContain('9.1K');
    expect(screen.getByTestId('usage-kpi-avg-per-turn').textContent).toContain('$0.0200 / 轮');

    // Row 3: Full-width trend chart with NO duplicate 各模型平台消耗占比 card
    expect(screen.getByTestId('usage-visual-charts').classList.contains('is-single')).toBe(true);
    expect(screen.queryByTestId('usage-vendor-share-card')).toBeNull();

    // Row 4: Side-by-side 2-col bottom grid (leaderboard + daily detail table)
    const bottomGrid = screen.getByTestId('usage-bottom-grid');
    expect(bottomGrid.querySelectorAll('.bf-ub-card')).toHaveLength(2);
    expect(screen.getByTestId('usage-leaderboard-card')).toBeTruthy();
    expect(screen.getByTestId('usage-daily-table-card').textContent).toContain('每日清晰明细');
    view.unmount();
  });

  it('preserves last-known-good 10.9M / 1,200-turn authoritative snapshot & gpt-5.4 rankings on forced 4875 RPC failure (never drops to 500-turn/unknown fallback)', async () => {
    const now = new Date();
    // Seed poisoned stale fallback records in acctUsageStore to prove UsagePane NEVER overwrites good data with them!
    acctUsageStore.usageRecords = Array.from({ length: 500 }, (_, i) => ({
      date: localIsoDay(0, now),
      vendor: 'codex',
      inputTokens: 1000,
      outputTokens: 500,
      cacheReadTokens: 7500,
      costUsd: 0.005,
      turns: i + 1,
    }));

    let fail4875 = false;
    const callRpc = async <T = unknown>(
      method: RpcMethodName,
      params?: Record<string, unknown>,
    ): Promise<T> => {
      if (method === 'acct.budget.get') {
        return { budgets: [] } as T;
      }
      if (method === 'acct.usage.query') {
        if (fail4875) throw new Error('core_offline_4875');
        if (params?.limit === 1) return { daily_buckets: [] } as T;
        return {
          summary: {
            row_count: 1200,
            input_tokens: 2_100_000,
            output_tokens: 800_000,
            cache_read_tokens: 8_000_000,
            cost_usd: 24.0,
          },
          daily_buckets: [
            {
              date: localIsoDay(0, now),
              turns: 1200,
              input_tokens: 2_100_000,
              output_tokens: 800_000,
              cache_read_tokens: 8_000_000,
              cost_usd: 24.0,
            },
          ],
          by_vendor: [
            {
              vendor: 'codex',
              turns: 1200,
              input_tokens: 2_100_000,
              output_tokens: 800_000,
              cache_read_tokens: 8_000_000,
              total_tokens: 10_900_000,
              cost_usd: 24.0,
              pct: 100,
            },
          ],
          by_model: [
            {
              model: 'gpt-5.4',
              vendor: 'codex',
              turns: 1200,
              input_tokens: 2_100_000,
              output_tokens: 800_000,
              cache_read_tokens: 8_000_000,
              total_tokens: 10_900_000,
              cost_usd: 24.0,
              pct: 100,
            },
          ],
          turns: Array.from({ length: 500 }, (_, i) => ({
            turn_id: i + 1,
            proj_id: 1,
            bot_id: 10,
            vendor: 'codex',
            model: 'gpt-5.4',
            input_tokens: 1000,
            output_tokens: 400,
            cache_read_tokens: 7600,
            cost_usd: 0.02,
            created_ms: now.getTime() - i * 1000,
          })),
        } as T;
      }
      return {} as T;
    };

    const view = render(UsagePane, { projId: 1, callRpc });
    await waitFor(() => {
      expect(screen.getByTestId('usage-hero-total').textContent).toContain('10.9M');
      expect(screen.getByTestId('usage-kpi-turns').textContent).toContain('1,200');
    });

    // Switch to Model tab so gpt-5.4 ranking is active
    await fireEvent.click(screen.getByTestId('usage-rank-tab-model'));
    await tick();
    expect(screen.getByTestId('usage-rank-row-0').textContent).toContain('gpt-5.4');

    // Force 4875 outage on range switch -> error banner + retry appear while 10.9M / 1,200 turns & gpt-5.4 stay intact!
    fail4875 = true;
    await fireEvent.click(screen.getByTestId('usage-range-30d'));
    await waitFor(() => {
      expect(screen.getByTestId('usage-rpc-error').textContent).toContain('core_offline_4875');
      expect(screen.getByTestId('usage-rpc-retry')).toBeTruthy();
    });
    expect(screen.getByTestId('usage-hero-total').textContent).toContain('10.9M');
    expect(screen.getByTestId('usage-kpi-turns').textContent).toContain('1,200');
    expect(screen.getByTestId('usage-rank-row-0').textContent).toContain('gpt-5.4');
    expect(screen.getByTestId('usage-rank-row-0').textContent).not.toContain('unknown');
    view.unmount();

    // Cold outage with ZERO prior authoritative snapshot renders clean empty/zero state (never poisoned 4.5M fallback)
    const coldView = render(UsagePane, {
      projId: 1,
      callRpc: async () => {
        throw new Error('cold_4875_down');
      },
    });
    await waitFor(() => {
      expect(screen.getByTestId('usage-rpc-error').textContent).toContain('cold_4875_down');
    });
    expect(screen.getByTestId('usage-hero-total').textContent).toBe('0');
    expect(screen.getByTestId('usage-kpi-turns').textContent).toContain('0');
    coldView.unmount();
  });
});

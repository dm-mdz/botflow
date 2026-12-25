import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import type { RpcMethodName } from '../gen/rpc.gen';
import { presenceStore } from '../stores/presence.svelte';
import { tasksStore } from '../stores/tasks.svelte';
import { workspaceStore } from '../stores/workspace.svelte';
import { normalizeBot } from '../stores/workspace_normalizers';
import BotAvatar from '../view/common/BotAvatar.svelte';
import {
  getObservedAvatarCountForDiag,
  observeAvatarVisibility,
} from '../view/common/avatar-visibility-observer';
import HomeBotStrip from '../view/home/HomeBotStrip.svelte';
import UsagePane from '../view/usage/UsagePane.svelte';
import UsageVisualCharts from '../view/usage/UsageVisualCharts.svelte';
import {
  buildBudgetProgress,
  buildDestinationRanking,
  buildHourlyChartBars,
  computeCacheHitRate,
  computeEffectiveBilledTokens,
  computePeriodDelta,
} from '../view/usage/usage-analytics';
import { resetTestHarness } from './test_harness';

function localIsoDay(offsetDays: number, now: Date = new Date()): string {
  const d = new Date(now.getFullYear(), now.getMonth(), now.getDate() + offsetDays);
  return `${d.getFullYear()}-${String(d.getMonth() + 1).padStart(2, '0')}-${String(d.getDate()).padStart(2, '0')}`;
}

describe('Train-4 4D-2: BF-702 UsagePane overhaul & BF-713 Home GPU/CPU pipeline', () => {
  beforeEach(() => {
    resetTestHarness();
    vi.restoreAllMocks();
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
  });

  it('BF-702: pure analytics compute cache hit %, effective billed tokens, period delta, 24h hourly bars, 4-dim rankings & real budget progress', () => {
    const now = new Date(2026, 11, 23, 14, 30, 0);
    expect(
      computeCacheHitRate({ inputTokens: 200, cacheReadTokens: 800, cacheCreationTokens: 0 }),
    ).toBeCloseTo(80, 1);
    expect(
      computeEffectiveBilledTokens({
        inputTokens: 1000,
        outputTokens: 500,
        cacheReadTokens: 9000,
        cacheCreationTokens: 200,
        reasoningTokens: 300,
      }),
    ).toBe(2000);

    const delta = computePeriodDelta(
      [
        { date: localIsoDay(-1, now), turns: 5, inputTokens: 1000, outputTokens: 0, cacheReadTokens: 0, cacheCreationTokens: 0, reasoningTokens: 0, costUsd: 1 },
        { date: localIsoDay(0, now), turns: 5, inputTokens: 800, outputTokens: 0, cacheReadTokens: 0, cacheCreationTokens: 0, reasoningTokens: 0, costUsd: 0.8 },
      ],
      '1d',
      now,
    );
    expect(delta.deltaPct).toBeCloseTo(-20, 1);

    const hourly = buildHourlyChartBars(
      [
        {
          turn_id: 1, proj_id: 1, bot_id: 10, vendor: 'codex', model: 'gpt-5.4',
          input_tokens: 1000, output_tokens: 500, cache_read_tokens: 2000, cost_usd: 0.25,
          created_ms: new Date(2026, 11, 23, 9, 15, 0).getTime(),
        },
        {
          turn_id: 2, proj_id: 1, bot_id: 11, vendor: 'claude', model: 'claude-sonnet-4-5',
          input_tokens: 2000, output_tokens: 1000, cache_read_tokens: 3000, cost_usd: 0.5,
          created_ms: new Date(2026, 11, 23, 14, 5, 0).getTime(),
        },
      ],
      now,
    );
    expect(hourly).toHaveLength(24);
    expect(hourly[9]!.totalTokens).toBe(3500);
    expect(hourly[14]!.totalTokens).toBe(6000);

    const projRank = buildDestinationRanking('project', {
      byVendor: [],
      turns: [
        { turn_id: 1, proj_id: 1, bot_id: 10, vendor: 'codex', model: 'gpt-5.4', input_tokens: 5000, output_tokens: 1000, cost_usd: 0.5 },
        { turn_id: 2, proj_id: 2, bot_id: 11, vendor: 'claude', model: 'claude-4', input_tokens: 1000, output_tokens: 500, cost_usd: 0.2 },
      ],
      projectNameById: new Map([[1, 'AlphaProj'], [2, 'BetaProj']]),
    });
    expect(projRank[0]!.label).toBe('AlphaProj');
    expect(projRank[1]!.label).toBe('BetaProj');

    const disabledBudget = buildBudgetProgress(12, 1_000_000, [], 'daily_global', 0);
    expect(disabledBudget.enabled).toBe(false);
    expect(disabledBudget.tone).toBe('disabled');

    const warnBudget = buildBudgetProgress(
      16,
      1_000_000,
      [{ scope_type: 'daily_global', scope_id: 0, warn_usd: 15, block_usd: 20, warn_tokens: 0, enabled: true }],
      'daily_global',
      0,
    );
    expect(warnBudget.enabled).toBe(true);
    expect(warnBudget.ratioPct).toBe(80);
    expect(warnBudget.tone).toBe('warn');
  });

  it('BF-702: UsagePane renders Hero card, period delta, budget disabled/enabled, sampled badge, 4-tab leaderboard, collapsible SQL daily table, and RPC error retry', async () => {
    const now = new Date();
    workspaceStore.projects = [
      { id: 1, projUid: 'p1', name: 'CoreProj', description: '', workspacePath: '/ws', managerBotId: 10, archived: false, stages: [], homeModulesOrder: [] },
    ];
    workspaceStore.bots = [
      normalizeBot({ id: 10, proj_id: 1, name: 'NeonBot', vendor: 'codex', model: 'gpt-5.4' }),
    ];

    const dailyBuckets = Array.from({ length: 10 }, (_, i) => ({
      date: localIsoDay(-i, now),
      turns: 80,
      input_tokens: 200_000,
      output_tokens: 50_000,
      cache_read_tokens: 750_000,
      cache_creation_tokens: 0,
      reasoning_tokens: 0,
      cost_usd: 1.5,
    }));
    const turns = Array.from({ length: 500 }, (_, i) => ({
      turn_id: i + 1,
      proj_id: 1,
      bot_id: 10,
      vendor: 'codex',
      model: 'gpt-5.4',
      input_tokens: 400,
      output_tokens: 100,
      cache_read_tokens: 1500,
      cost_usd: 0.01,
      created_ms: now.getTime() - (i % 6) * 3600_000,
    }));

    let failNext = false;
    const callRpc = async <T = unknown>(
      method: RpcMethodName,
      params?: Record<string, unknown>,
    ): Promise<T> => {
      if (failNext) throw new Error('rpc_down');
      if (method === 'acct.budget.get') {
        return { budgets: [{ scope_type: 'global', scope_id: 0, warn_usd: 10, block_usd: 20, warn_tokens: 0, enabled: false }] } as T;
      }
      if (method === 'acct.usage.query') {
        if (params?.limit === 1) {
          return {
            summary: { row_count: 1400, input_tokens: 2_800_000, output_tokens: 700_000, cache_read_tokens: 10_500_000, cost_usd: 21 },
            daily_buckets: [
              ...dailyBuckets,
              { date: localIsoDay(-10, now), turns: 100, input_tokens: 500_000, output_tokens: 100_000, cache_read_tokens: 1_400_000, cost_usd: 2 },
            ],
            by_vendor: [],
            turns: [],
          } as T;
        }
        return {
          summary: {
            row_count: 800,
            input_tokens: 2_000_000,
            output_tokens: 500_000,
            cache_read_tokens: 7_500_000,
            cache_creation_tokens: 0,
            reasoning_tokens: 0,
            cost_usd: 15.0,
          },
          daily_buckets: dailyBuckets,
          by_vendor: [
            { vendor: 'codex', turns: 800, input_tokens: 2_000_000, output_tokens: 500_000, cache_read_tokens: 7_500_000, cost_usd: 15.0 },
          ],
          turns,
        } as T;
      }
      return {} as T;
    };

    render(UsagePane, { projId: 1, callRpc });

    await waitFor(() => {
      expect(screen.getByTestId('usage-hero-card')).toBeTruthy();
      expect(screen.getByTestId('usage-kpi-turns').textContent).toContain('800');
    });

    // Budget disabled renders explicit label (0 fake $20 progress bar)
    expect(screen.getByTestId('usage-budget-disabled').textContent).toContain('未启用日预算预警');
    expect(screen.getByTestId('usage-hero-cache-hit').textContent).toContain('78.9%');
    expect(screen.getByTestId('usage-period-delta')).toBeTruthy();

    // 4-tab leaderboard + 500-turn sampled transparency badge on non-vendor tabs
    expect(screen.queryByTestId('usage-sampled-badge')).toBeNull();
    await fireEvent.click(screen.getByTestId('usage-rank-tab-bot'));
    await tick();
    expect(screen.getByTestId('usage-sampled-badge').textContent).toContain('500');
    expect(screen.getByTestId('usage-rank-row-0').textContent).toContain('NeonBot');

    await fireEvent.click(screen.getByTestId('usage-rank-tab-model'));
    await tick();
    expect(screen.getByTestId('usage-rank-row-0').textContent).toContain('gpt-5.4');

    // Collapsible SQL daily table shows 7 rows by default and expands to 10
    expect(screen.getByTestId('usage-daily-table').querySelectorAll('tbody tr')).toHaveLength(7);
    await fireEvent.click(screen.getByTestId('usage-daily-table-toggle'));
    await tick();
    expect(screen.getByTestId('usage-daily-table').querySelectorAll('tbody tr')).toHaveLength(10);

    // 1d range renders 24h hourly bars & floating --z-popover tooltip on hover
    await fireEvent.click(screen.getByTestId('usage-range-1d'));
    await waitFor(() => {
      expect(screen.getByTestId('usage-hourly-bar-chart')).toBeTruthy();
    });
    expect(screen.getByTestId('usage-hourly-bar-chart').querySelectorAll('.bf-bar-col')).toHaveLength(24);
    await fireEvent.mouseEnter(screen.getByTestId('usage-hour-bar-00'));
    await tick();
    expect(screen.getByTestId('usage-bar-tooltip')).toBeTruthy();

    // RPC error state renders usage-rpc-error + retry button
    failNext = true;
    await fireEvent.click(screen.getByTestId('usage-range-30d'));
    await waitFor(() => {
      expect(screen.getByTestId('usage-rpc-error').textContent).toContain('rpc_down');
    });
    failNext = false;
    await fireEvent.click(screen.getByTestId('usage-rpc-retry'));
    await waitFor(() => {
      expect(screen.queryByTestId('usage-rpc-error')).toBeNull();
    });
  });

  it('BF-713: IntersectionObserver pauses offscreen active BotAvatar only, preserves exact 1.1/1.15/1.4/1.8s timings, interactive poke, & HomeBotStrip O(1) containment', async () => {
    let ioCallback: IntersectionObserverCallback | null = null;
    const observed = new Set<Element>();
    const disconnectSpy = vi.fn();

    class MockIntersectionObserver {
      constructor(cb: IntersectionObserverCallback) {
        ioCallback = cb;
      }
      observe(el: Element) {
        observed.add(el);
      }
      unobserve(el: Element) {
        observed.delete(el);
      }
      disconnect() {
        observed.clear();
        disconnectSpy();
      }
    }
    vi.stubGlobal('IntersectionObserver', MockIntersectionObserver);

    // Idle avatar registers 0 observer entries
    const idleView = render(BotAvatar, { name: 'IdleBot', status: 'idle', interactive: true });
    await tick();
    expect(observed.size).toBe(0);
    expect(getObservedAvatarCountForDiag()).toBe(0);
    idleView.unmount();

    // Busy avatar registers 1 observer entry, toggles .bf-avatar-offscreen, preserves interactive poke & 0 blur
    const busyView = render(BotAvatar, {
      name: 'BusyBot',
      status: 'busy',
      showProps: true,
      interactive: true,
    });
    await tick();
    expect(observed.size).toBe(1);
    const avatarEl = screen.getByTestId('bot-avatar');
    expect(avatarEl.classList.contains('bf-avatar-offscreen')).toBe(false);

    ioCallback!(
      [{ target: avatarEl, isIntersecting: false } as unknown as IntersectionObserverEntry],
      {} as IntersectionObserver,
    );
    await tick();
    expect(avatarEl.classList.contains('bf-avatar-offscreen')).toBe(true);

    ioCallback!(
      [{ target: avatarEl, isIntersecting: true } as unknown as IntersectionObserverEntry],
      {} as IntersectionObserver,
    );
    await tick();
    expect(avatarEl.classList.contains('bf-avatar-offscreen')).toBe(false);

    // Interactive poke via click & Enter remains intact (Boss S1223-072211)
    await fireEvent.click(avatarEl);
    await tick();
    expect(screen.getByTestId('bot-poke-bubble').textContent?.trim().length).toBeGreaterThan(0);
    await fireEvent.keyDown(avatarEl, { key: 'Enter' });
    await tick();
    expect(screen.getByTestId('bot-poke-bubble').textContent?.trim().length).toBeGreaterThan(0);

    busyView.unmount();
    await tick();
    expect(observed.size).toBe(0);
    expect(disconnectSpy).toHaveBeenCalledTimes(1);

    // Also test direct observeAvatarVisibility jsdom fallback when IntersectionObserver is undefined
    vi.stubGlobal('IntersectionObserver', undefined);
    const visSpy = vi.fn();
    const stop = observeAvatarVisibility(document.createElement('div'), visSpy);
    expect(visSpy).toHaveBeenCalledWith(true);
    stop();

    // Verify bot-avatar.css preserves exact 1.4s / 1.8s / 1.1s / 1.15s timings & descendant offscreen pause
    const fsMod = (await import(/* @vite-ignore */ ['node', 'fs'].join(':'))) as {
      readFileSync: (p: string, enc: 'utf8') => string;
    };
    const avatarCss = fsMod.readFileSync('src/view/common/bot-avatar.css', 'utf8');
    expect(avatarCss).toContain('bf-plush-busy-soft 1.4s ease-in-out infinite');
    expect(avatarCss).toContain('bf-plush-think 1.8s ease-in-out infinite');
    expect(avatarCss).toContain('bf-prop-float 1.8s ease-in-out infinite');
    expect(avatarCss).toContain('bf-code-pulse 1.1s ease-in-out infinite');
    expect(avatarCss).toContain('bf-dot-wave 1.15s ease-in-out infinite');
    expect(avatarCss).toContain('.bf-avatar-offscreen .bf-prop *');
    expect(avatarCss).toContain('animation-play-state: paused !important;');

    const stripCss = fsMod.readFileSync('src/view/home/home-bot-strip.css', 'utf8');
    expect(stripCss).toContain('contain: layout style;');
    expect(stripCss).toContain('contain: layout paint;');

    // HomeBotStrip renders active bots with O(1) tasksByBotId lookup
    const bot = normalizeBot({ id: 501, proj_id: 1, name: 'WorkerA', vendor: 'codex', model: 'gpt-5.4' });
    presenceStore.byBot = {
      501: {
        botId: 501,
        state: 'STREAMING',
        bootEpoch: 1,
        presenceSeq: 1,
        activeTurnId: 1,
        activeConvId: 1,
        execDeviceId: 'dev-local',
        leaseExpireMs: Date.now() + 60_000,
        canStop: true,
      },
    };
    tasksStore.tasks = [
      {
        id: 1,
        projId: 1,
        title: 'Ship 4D-2',
        description: '',
        batchId: null,
        status: 'IN_PROGRESS',
        assigneeBotId: 501,
        updatedAtMs: Date.now(),
      },
    ];
    const stripView = render(HomeBotStrip, {
      projId: 1,
      projName: 'CoreProj',
      bots: [bot],
      onOpenBotConv: vi.fn(),
    });
    await tick();
    expect(screen.getByTestId('home-bot-work-501').textContent).toContain('Ship 4D-2');
    stripView.unmount();

    // Smoke-check UsageVisualCharts standalone bar-top value rendering
    const chartView = render(UsageVisualCharts, {
      range: '7d',
      byVendor: [],
      turns: [],
      dailyBuckets: [
        { date: localIsoDay(0), turns: 4, inputTokens: 120_000, outputTokens: 30_000, cacheReadTokens: 0, cacheCreationTokens: 0, reasoningTokens: 0, costUsd: 0.4 },
      ],
    });
    await tick();
    expect(screen.getByTestId(`usage-bar-val-${localIsoDay(0)}`).textContent).toContain('150K');
    chartView.unmount();
  });
});

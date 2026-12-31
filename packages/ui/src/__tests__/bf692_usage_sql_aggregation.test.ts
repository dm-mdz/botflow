import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import type { RpcMethodName } from '@botflow/core/protocol';
import { rpcClient } from '../rpc/client';
import { pushRouter, TOPICS, type TopicPayloadHandler } from '../rpc/push_router';
import { acctUsageStore } from '../bindings/acct_usage.svelte';
import UsagePane from '../components/settings/usage/UsagePane.svelte';
import {
  buildDailyChartBars,
  computeTotalTokens,
  computeUsageSinceMsForRange,
  getLocalTzOffsetMin,
  normalizeUsageQueryResponse,
  summarizeUsage,
} from '../components/settings/usage/usage_wire';

function localIsoDay(offsetDays: number, now: Date = new Date()): string {
  const d = new Date(now.getFullYear(), now.getMonth(), now.getDate() + offsetDays);
  return `${d.getFullYear()}-${String(d.getMonth() + 1).padStart(2, '0')}-${String(d.getDate()).padStart(2, '0')}`;
}

describe('BF-692 + B1-NEW-07 + SWEEP-FE-01/04: Desktop/iPad SQL usage aggregation & chart parity', () => {
  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
  });

  it('consumes untruncated SQL summary/daily_buckets/by_vendor, aligns B1-NEW-07 total tokens incl. cache, and switches 1d/7d/30d with single-row grid', async () => {
    const now = new Date();
    const todayIso = localIsoDay(0, now);
    const yestIso = localIsoDay(-1, now);
    const oldIso = localIsoDay(-18, now);
    const queries: Array<{ method: string; params?: Record<string, unknown> }> = [];

    const truncatedTurns = Array.from({ length: 500 }, (_, i) => ({
      turn_id: i + 1,
      proj_id: 1,
      bot_id: 10,
      vendor: 'agy',
      model: 'gemini-4-neon-high',
      input_tokens: 100,
      output_tokens: 50,
      cache_read_tokens: 200,
      cost_usd: 0.001,
      created_ms: now.getTime() - i * 1000,
    }));

    const callRpc = async <T = unknown>(
      method: RpcMethodName,
      params?: Record<string, unknown>,
    ): Promise<T> => {
      queries.push({ method, params });
      if (method === 'acct.budget.get') return { budgets: [] } as T;
      if (method === 'acct.usage.query') {
        const sinceMs = Number(params?.since_ms ?? 0);
        const is1d = sinceMs >= computeUsageSinceMsForRange('1d', now) - 1000;
        const is30d = sinceMs <= computeUsageSinceMsForRange('30d', now) + 1000;
        return {
          summary: {
            row_count: is1d ? 620 : is30d ? 3426 : 1840,
            input_tokens: is1d ? 4_000_000 : 28_070_227,
            output_tokens: is1d ? 1_000_000 : 4_000_000,
            cache_read_tokens: is1d ? 120_000_000 : 772_000_000,
            cache_creation_tokens: is1d ? 100_000 : 400_000,
            reasoning_tokens: is1d ? 50_000 : 89_528,
            cost_usd: is1d ? 12.34 : 188.4567,
          },
          daily_buckets: [
            {
              date: oldIso, turns: 400, input_tokens: 2_000_000, output_tokens: 500_000,
              cache_read_tokens: 90_000_000, cache_creation_tokens: 0, reasoning_tokens: 0, cost_usd: 20,
            },
            {
              date: yestIso, turns: 1220, input_tokens: 10_000_000, output_tokens: 1_500_000,
              cache_read_tokens: 300_000_000, cache_creation_tokens: 100_000, reasoning_tokens: 0, cost_usd: 70,
            },
            {
              date: todayIso, turns: 620, input_tokens: 16_070_227, output_tokens: 2_000_000,
              cache_read_tokens: 382_000_000, cache_creation_tokens: 300_000, reasoning_tokens: 89_528, cost_usd: 98.4567,
            },
          ],
          by_vendor: [
            {
              vendor: 'agy',
              turns: is1d ? 620 : is30d ? 3426 : 1840,
              input_tokens: is1d ? 4_000_000 : 28_070_227,
              output_tokens: is1d ? 1_000_000 : 4_000_000,
              cache_read_tokens: is1d ? 120_000_000 : 772_000_000,
              cache_creation_tokens: is1d ? 100_000 : 400_000,
              reasoning_tokens: is1d ? 50_000 : 89_528,
              cost_usd: is1d ? 12.34 : 188.4567,
            },
          ],
          turns: truncatedTurns,
        } as T;
      }
      return {} as T;
    };

    render(UsagePane, { projId: 1, callRpc });

    // Initial 7d query sends local midnight since_ms + tz_offset_min & renders untruncated summary + B1-NEW-07 total (804,559,755)
    await waitFor(() => {
      expect(screen.getByTestId('usage-kpi-turns').textContent).toContain('1,840');
    });
    expect(screen.getByTestId('usage-kpi-input').textContent).toContain('28,070,227');
    expect(screen.getByTestId('usage-kpi-cache-read').textContent).toContain('772,000,000');
    expect(screen.getByTestId('usage-share-cache-badge').textContent).toContain('含缓存');
    expect(screen.getByTestId('usage-share-row-agy').textContent).toContain('804,559,755 tok');
    expect(screen.getByTestId('usage-trend-title').textContent).toBe('近 7 日 Token 趋势');
    const firstUsageCall = queries.find((q) => q.method === 'acct.usage.query')!;
    expect(firstUsageCall.params?.tz_offset_min).toBe(getLocalTzOffsetMin());
    expect(firstUsageCall.params?.since_ms).toBe(computeUsageSinceMsForRange('7d', now));

    // Switch to 30d -> re-queries with 30d local midnight, renders 3,426 turns & single-row 30-column grid
    await fireEvent.click(screen.getByTestId('usage-range-30d'));
    await waitFor(() => {
      expect(screen.getByTestId('usage-kpi-turns').textContent).toContain('3,426');
    });
    expect(screen.getByTestId('usage-trend-title').textContent).toBe('近 30 日 Token 趋势');
    const barChart30 = screen.getByTestId('usage-daily-bar-chart');
    expect(barChart30.getAttribute('aria-label')).toBe('近 30 日 Token 消耗柱状图');
    expect(barChart30.style.gridTemplateColumns).toMatch(/^repeat\(30,\s*minmax\(0(?:px)?,\s*1fr\)\)$/);
    expect(barChart30.classList.contains('is-dense')).toBe(true);
    expect(barChart30.querySelectorAll('.bf-bar-col')).toHaveLength(30);

    // Switch to 1d -> re-queries with today's local midnight & renders 1-column grid + 今日 title
    await fireEvent.click(screen.getByTestId('usage-range-1d'));
    await waitFor(() => {
      expect(screen.getByTestId('usage-kpi-turns').textContent).toContain('620');
    });
    expect(screen.getByTestId('usage-trend-title').textContent).toBe('今日 Token 趋势');
    expect(screen.getByTestId('usage-daily-bar-chart').style.gridTemplateColumns).toMatch(
      /^repeat\(1,\s*minmax\(0(?:px)?,\s*1fr\)\)$/,
    );
    expect(screen.getByTestId('usage-share-row-agy').textContent).toContain('125,150,000 tok');
  });

  it('distinguishes authoritative 0-row summary from legacy response and never falls back to turns[]', () => {
    const now = new Date();
    const zeroAuth = normalizeUsageQueryResponse({
      summary: {
        row_count: 0, input_tokens: 0, output_tokens: 0, cache_read_tokens: 0,
        cache_creation_tokens: 0, reasoning_tokens: 0, cost_usd: 0,
      },
      daily_buckets: [],
      by_vendor: [],
      turns: [{ turn_id: 1, proj_id: 1, bot_id: 1, vendor: 'agy', model: 'm', input_tokens: 9999, output_tokens: 8888, cost_usd: 5, created_ms: now.getTime() }],
    });
    expect(zeroAuth.hasAuthoritativeSummary).toBe(true);
    expect(zeroAuth.summary.totalTurns).toBe(0);
    expect(zeroAuth.summary.inputTokens).toBe(0);
    expect(zeroAuth.byVendor).toEqual([]);
    const barsZero = buildDailyChartBars('7d', zeroAuth.dailyBuckets, zeroAuth.turns, now);
    expect(barsZero.every((b) => b.tokens === 0)).toBe(true);

    const legacy = normalizeUsageQueryResponse({
      turns: [{ turn_id: 1, proj_id: 1, bot_id: 1, vendor: 'agy', model: 'm', input_tokens: 1200, cache_read_tokens: 8000, output_tokens: 300, cost_usd: 0.05, created_ms: now.getTime() }],
    });
    expect(legacy.hasAuthoritativeSummary).toBe(false);
    expect(legacy.summary.totalTurns).toBe(1);
    expect(computeTotalTokens(legacy.byVendor[0]!)).toBe(9500);
    const barsLegacy = buildDailyChartBars('7d', undefined, legacy.turns, now);
    expect(barsLegacy[barsLegacy.length - 1]!.tokens).toBe(9500);
  });

  it('usageReqSeq guards fulfilled, rejected, and loading=false when rapid range switch leaves stale request rejecting', async () => {
    const deferred: Array<{ resolve: (v: unknown) => void; reject: (e: Error) => void }> = [];
    const callRpc = <T = unknown>(method: RpcMethodName): Promise<T> => {
      if (method === 'acct.budget.get') return Promise.resolve({ budgets: [] } as T);
      return new Promise<T>((resolve, reject) => {
        deferred.push({ resolve: resolve as (v: unknown) => void, reject });
      });
    };

    render(UsagePane, { projId: 1, callRpc });
    await waitFor(() => expect(deferred.length).toBe(1));

    // Rapid switch: 7d (req#1) -> 1d (req#2) -> 30d (req#3)
    await fireEvent.click(screen.getByTestId('usage-range-1d'));
    await waitFor(() => expect(deferred.length).toBe(2));
    await fireEvent.click(screen.getByTestId('usage-range-30d'));
    await waitFor(() => expect(deferred.length).toBe(3));

    // Stale req#2 rejects while req#3 is still in-flight: must NOT show error and must NOT clear loading/show empty-state!
    deferred[1]!.reject(new Error('stale 1d failed'));
    await Promise.resolve();
    await Promise.resolve();
    expect(screen.queryByTestId('usage-load-error')).toBeNull();
    expect(screen.queryByTestId('usage-empty-state')).toBeNull();

    // Stale req#1 resolves: must be ignored
    deferred[0]!.resolve({ summary: { row_count: 999, input_tokens: 1, output_tokens: 1, cache_read_tokens: 0, cost_usd: 1 }, daily_buckets: [], by_vendor: [], turns: [] });
    await Promise.resolve();
    expect(screen.getByTestId('usage-kpi-turns').textContent).not.toContain('999');

    // Latest req#3 resolves: renders 30d result cleanly
    deferred[2]!.resolve({
      summary: { row_count: 3426, input_tokens: 100, output_tokens: 20, cache_read_tokens: 500, cost_usd: 1.5 },
      daily_buckets: [], by_vendor: [], turns: [],
    });
    await waitFor(() => {
      expect(screen.getByTestId('usage-kpi-turns').textContent).toContain('3,426');
    });
    expect(screen.queryByTestId('usage-load-error')).toBeNull();
  });

  it('summarizeUsage preserves strict 6-key VendorBreakdown when cacheCreation/reasoning are 0 and attaches optional keys only when >0', () => {
    const basic = summarizeUsage([
      { turn_id: 1, proj_id: 1, bot_id: 1, vendor: 'agy', model: 'm', input_tokens: 100, cache_read_tokens: 200, output_tokens: 50, cost_usd: 0.01 },
    ]);
    expect(Object.keys(basic.byVendor[0]!).sort()).toEqual([
      'cacheReadTokens', 'costUsd', 'inputTokens', 'outputTokens', 'turns', 'vendor',
    ]);

    const extended = summarizeUsage([
      { turn_id: 2, proj_id: 1, bot_id: 1, vendor: 'claude', model: 'm', input_tokens: 100, cache_read_tokens: 200, cache_creation_tokens: 300, reasoning_tokens: 40, output_tokens: 50, cost_usd: 0.02 },
    ]);
    expect(extended.byVendor[0]).toMatchObject({ cacheCreationTokens: 300, reasoningTokens: 40 });
    expect(computeTotalTokens(extended.byVendor[0]!)).toBe(690);
  });

  it('SWEEP-FE-04: TOPIC_ACCT AbortError during refreshProviders produces zero unhandledRejection', async () => {
    const rejections: unknown[] = [];
    const onUnhandled = (reason: unknown): void => { rejections.push(reason); };
    const proc = (globalThis as unknown as { process: { on: (e: string, fn: (r: unknown) => void) => void; off: (e: string, fn: (r: unknown) => void) => void } }).process;
    proc.on('unhandledRejection', onUnhandled);
    try {
      const abortErr = Object.assign(new Error('The operation was aborted.'), { name: 'AbortError' });
      const callSpy = vi.spyOn(rpcClient, 'call').mockRejectedValueOnce(abortErr);
      acctUsageStore.init();
      let handler: TopicPayloadHandler | null = null;
      const origOnTopic = pushRouter.onTopic.bind(pushRouter);
      vi.spyOn(pushRouter, 'onTopic').mockImplementation((topic, cb) => {
        if (topic === TOPICS.TOPIC_ACCT) handler = cb;
        return origOnTopic(topic, cb);
      });
      // Re-init after clearing subscription via dispose/init cycle
      (acctUsageStore as unknown as { unsubAcct: (() => void) | null }).unsubAcct?.();
      (acctUsageStore as unknown as { unsubAcct: (() => void) | null }).unsubAcct = null;
      acctUsageStore.init();
      const captured = handler as TopicPayloadHandler | null;
      expect(captured).not.toBeNull();
      const payload = { event: 'provider_updated' };
      captured?.(payload, { topic: TOPICS.TOPIC_ACCT, seq: 1, payload });
      await new Promise((r) => setTimeout(r, 10));
      expect(callSpy).toHaveBeenCalledWith('acct.provider.list', {});
      expect(rejections).toEqual([]);
    } finally {
      proc.off('unhandledRejection', onUnhandled);
    }
  });
});

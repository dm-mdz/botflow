import { cleanup, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, describe, expect, it } from 'vitest';
import { prefsStore } from '../bindings/prefs.svelte';
import {
  applyInlineTurnMetrics,
  type StreamMetricTarget,
} from '../bindings/stream_turn_helpers';
import UiIcon from '../components/common/UiIcon.svelte';
import { ICON_NODES } from '../components/common/icon_paths';
import UsagePane from '../components/settings/usage/UsagePane.svelte';
import { normalizeUsageTurns, summarizeUsage } from '../components/settings/usage/usage_wire';

const OFFICIAL_BOTFLOW_CLOUD_PATH =
  'M6.2 14.3C6.2 11.4 8.5 10.0 10.9 10.3C11.9 10.4 12.7 10.9 13.3 11.5C14.7 10.8 16.9 11.3 17.8 13.1C18.2 13.8 18.3 14.5 18.3 15.1C20.2 15.8 20.6 18.4 19.1 19.9C18.1 20.9 16.5 21.1 15.1 20.7C13.9 22.1 10.1 22.1 8.9 20.7C7.5 21.1 5.9 20.9 4.9 19.9C3.4 18.4 3.8 15.5 6.2 14.3Z';

function makeMetricTarget(): StreamMetricTarget {
  return {
    contextUsed: 0,
    contextSize: 0,
    contextRatio: 0,
    ttftMs: 0,
    tps: 0,
    cacheHitRate: 0,
  };
}

describe('W7 BF-575 Part C usage display & BF-566 dao-botflow icon/manifest', () => {
  afterEach(() => {
    cleanup();
    prefsStore.setLang('zh-CN');
  });

  it('TC-W7-575-L1-21: applyInlineTurnMetrics parses usage_schema_v >= 2 uncached_input_tokens and preserves v1 fallback', () => {
    // Schema v2 (inclusive vendor e.g. codex)
    const v2Target = makeMetricTarget();
    applyInlineTurnMetrics(v2Target, {
      usage_schema_v: 2,
      used_tokens: 460_200,
      context_window: 1_000_000,
      context_source: 'authoritative',
      input_tokens: 459_000,
      uncached_input_tokens: 5_000,
      cache_read_tokens: 454_000,
      output_tokens: 1_200,
      cache_hit_rate: 0.9891,
    });
    expect(v2Target.uncachedInputTokens).toBe(5_000);
    expect(v2Target.inputTokens).toBe(459_000);
    expect(v2Target.cachedInputTokens).toBe(454_000);
    expect(v2Target.outputTokens).toBe(1_200);
    expect(v2Target.contextUsed).toBe(460_200);
    expect(v2Target.cacheHitRate).toBeCloseTo(0.9891, 4);

    // Schema v2 explicit zero uncached_input_tokens (100% cache hit)
    const v2Zero = makeMetricTarget();
    applyInlineTurnMetrics(v2Zero, {
      usage_schema_v: 2,
      input_tokens: 20_000,
      uncached_input_tokens: 0,
      cache_read_tokens: 20_000,
      output_tokens: 400,
    });
    expect(v2Zero.uncachedInputTokens).toBe(0);
    expect(v2Zero.cachedInputTokens).toBe(20_000);
    expect(v2Zero.cacheHitRate).toBe(1);

    // Legacy Schema v1 (no usage_schema_v) keeps inputTokens & cacheHitRate without setting uncachedInputTokens
    const v1Target = makeMetricTarget();
    applyInlineTurnMetrics(v1Target, {
      used_tokens: 19_014,
      context_window: 200_000,
      input_tokens: 2_175,
      cached_input_tokens: 16_839,
      output_tokens: 600,
    });
    expect(v1Target.uncachedInputTokens).toBeUndefined();
    expect(v1Target.inputTokens).toBe(2_175);
    expect(v1Target.cachedInputTokens).toBe(16_839);
    expect(v1Target.outputTokens).toBe(600);
    expect(v1Target.cacheHitRate).toBeCloseTo(16_839 / (2_175 + 16_839), 4);

    // Negative / NaN uncached_input_tokens ignored safely
    const invalidTarget = makeMetricTarget();
    applyInlineTurnMetrics(invalidTarget, {
      usage_schema_v: 2,
      input_tokens: 1_000,
      uncached_input_tokens: -50,
    });
    expect(invalidTarget.uncachedInputTokens).toBeUndefined();
  });

  it('TC-W7-575-L1-22: summarizeUsage and normalizeUsageTurns aggregate cacheReadTokens overall and per vendor', () => {
    const rows = normalizeUsageTurns({
      turns: [
        {
          turn_id: 1,
          proj_id: 1,
          bot_id: 10,
          vendor: 'agy',
          model: 'gemini-4-neon-high',
          input_tokens: 5_000,
          cache_read_tokens: 454_000,
          output_tokens: 1_200,
          cost_usd: 0.05,
        },
        {
          turn_id: 2,
          proj_id: 1,
          bot_id: 10,
          vendor: 'agy',
          model: 'gemini-4-neon-high',
          input_tokens: 3_000,
          cache_read_tokens: 100_000,
          output_tokens: 800,
          cost_usd: 0.03,
        },
        {
          turn_id: 3,
          proj_id: 1,
          bot_id: 11,
          vendor: 'claude',
          model: 'claude-sonnet-4-5',
          input_tokens: 2_000,
          cache_read_tokens: -10,
          output_tokens: 500,
          cost_usd: 0.01,
        },
      ],
    });

    const summary = summarizeUsage(rows);
    expect(summary.totalTurns).toBe(3);
    expect(summary.inputTokens).toBe(10_000);
    expect(summary.cacheReadTokens).toBe(554_000);
    expect(summary.outputTokens).toBe(2_500);
    expect(summary.costUsd).toBeCloseTo(0.09, 6);
    expect(summary.byVendor).toEqual([
      {
        vendor: 'agy',
        turns: 2,
        inputTokens: 8_000,
        cacheReadTokens: 554_000,
        outputTokens: 2_000,
        costUsd: 0.08,
      },
      {
        vendor: 'claude',
        turns: 1,
        inputTokens: 2_000,
        cacheReadTokens: 0,
        outputTokens: 500,
        costUsd: 0.01,
      },
    ]);
  });

  it('TC-W7-575-L1-23: UsagePane and BudgetEnvPanel display uncached input, cache read, and output columns clearly', async () => {
    const callRpc = async <T = unknown>(method: string): Promise<T> => {
      if (method === 'acct.usage.query') {
        return {
          turns: [
            {
              turn_id: 1,
              proj_id: 1,
              bot_id: 10,
              vendor: 'agy',
              model: 'gemini-4-neon-high',
              input_tokens: 5_000,
              cache_read_tokens: 454_000,
              output_tokens: 1_200,
              cost_usd: 0.05,
              created_ms: Date.now(),
            },
          ],
        } as T;
      }
      if (method === 'acct.budget.get') {
        return {
          scope_type: 'daily_global',
          scope_id: 0,
          warn_usd: 5,
          block_usd: 20,
          warn_tokens: 500_000,
          enabled: true,
        } as T;
      }
      return {} as T;
    };

    const view = render(UsagePane, { projId: 1, callRpc });
    await waitFor(() => {
      expect(screen.getByTestId('usage-kpi-input').textContent).toContain('5,000');
    });

    const inputKpi = screen.getByTestId('usage-kpi-input');
    const cacheKpi = screen.getByTestId('usage-kpi-cache-read');
    const outputKpi = screen.getByTestId('usage-kpi-output');
    const costKpi = screen.getByTestId('usage-kpi-cost');

    expect(inputKpi.textContent).toContain('新增输入 Token');
    expect(inputKpi.textContent).toContain('5,000');
    expect(cacheKpi.textContent).toContain('缓存读取 Token');
    expect(cacheKpi.textContent).toContain('454,000');
    expect(outputKpi.textContent).toContain('输出 Token');
    expect(outputKpi.textContent).toContain('1,200');
    expect(costKpi.textContent).toContain('$0.0500');

    const table = screen.getByTestId('usage-vendor-table');
    const headers = Array.from(table.querySelectorAll('thead th')).map((th) => th.textContent?.trim());
    expect(headers).toEqual(['平台', '对话轮数', '新增输入 Token', '缓存读 Token', '输出 Token', '费用']);

    const cells = Array.from(table.querySelectorAll('tbody tr td')).map((td) => td.textContent?.trim());
    expect(cells[1]).toBe('1');
    expect(cells[2]).toBe('5,000');
    expect(cells[3]).toBe('454,000');
    expect(cells[4]).toBe('1,200');
    expect(cells[5]).toBe('$0.0500');
    view.unmount();
  });

  it('TC-W7-575-L1-24: UsagePane and BudgetEnvPanel translate all new token labels in en-US with zero CJK leftovers', async () => {
    prefsStore.setLang('en-US');
    const callRpc = async <T = unknown>(method: string): Promise<T> => {
      if (method === 'acct.usage.query') {
        return {
          turns: [
            {
              turn_id: 1,
              proj_id: 1,
              bot_id: 10,
              vendor: 'agy',
              model: 'gemini-4-neon-high',
              input_tokens: 5_000,
              cache_read_tokens: 454_000,
              output_tokens: 1_200,
              cost_usd: 0.05,
              created_ms: Date.now(),
            },
          ],
        } as T;
      }
      return {
        scope_type: 'daily_global',
        scope_id: 0,
        warn_usd: 5,
        block_usd: 20,
        warn_tokens: 500_000,
        enabled: true,
      } as T;
    };

    const view = render(UsagePane, { projId: 1, callRpc });
    await waitFor(() => {
      expect(screen.getByTestId('usage-kpi-cache-read').textContent).toContain('454,000');
    });

    expect(screen.getByTestId('usage-kpi-input').textContent).toContain('Uncached Input Tokens');
    expect(screen.getByTestId('usage-kpi-cache-read').textContent).toContain('Cache Read Tokens');
    const headers = Array.from(
      screen.getByTestId('usage-vendor-table').querySelectorAll('thead th'),
    ).map((th) => th.textContent?.trim());
    expect(headers).toContain('Uncached Input Tokens');
    expect(headers).toContain('Cache Read Tokens');
    expect(view.container.textContent?.match(/[\u4e00-\u9fff]+/g) ?? []).toEqual([]);
    view.unmount();
  });

  it('TC-W7-566-L1-01: DAO_BOTFLOW_BRAND_NODE uses exact 6-path Plan A 5-petal cloud + vertical eyes', () => {
    const botflow = ICON_NODES['dao-botflow'];
    const daoCode = ICON_NODES['dao-code'];
    expect(botflow).toHaveLength(6);
    expect(botflow.slice(0, 3)).toEqual(daoCode.slice(0, 3));
    expect(botflow[3]).toEqual(['path', { d: OFFICIAL_BOTFLOW_CLOUD_PATH }]);
    expect(botflow[3][1].d).not.toContain('M12 10.6l6.2');
    expect(botflow[4]).toEqual(['path', { d: 'M10.5 16.0v1.6' }]);
    expect(botflow[5]).toEqual(['path', { d: 'M13.5 16.0v1.6' }]);

    const iconView = render(UiIcon, { name: 'dao-botflow', size: 20 });
    const svg = iconView.container.querySelector('svg[data-icon="dao-botflow"]');
    expect(svg).toBeTruthy();
    expect(svg?.getAttribute('width')).toBe('20');
    expect(svg?.getAttribute('height')).toBe('20');
    const renderedPaths = Array.from(svg?.querySelectorAll('path') ?? []).map((p) =>
      p.getAttribute('d'),
    );
    expect(renderedPaths).toHaveLength(6);
    expect(renderedPaths[3]).toBe(OFFICIAL_BOTFLOW_CLOUD_PATH);
    expect(renderedPaths[4]).toBe('M10.5 16.0v1.6');
    expect(renderedPaths[5]).toBe('M13.5 16.0v1.6');
    iconView.unmount();
  });

  it('TC-W7-566-L1-02: dao-botflow manifest.json sets runtime.args with --flow ti', async () => {
    const fsMod = (await import(/* @vite-ignore */ ['node', 'fs'].join(':'))) as {
      readFileSync: (p: string, enc: 'utf8') => string;
    };
    const pathMod = (await import(/* @vite-ignore */ ['node', 'path'].join(':'))) as {
      resolve: (...parts: string[]) => string;
    };
    const manifestPath = pathMod.resolve('..', '..', 'clients', 'desktop', 'plugins', 'dao-botflow', 'manifest.json');
    const manifest = JSON.parse(fsMod.readFileSync(manifestPath, 'utf8')) as {
      id: string;
      icon: string;
      runtime: { command: string; args: string[]; cwd: string };
    };
    expect(manifest.id).toBe('dao-botflow');
    expect(manifest.icon).toBe('dao-botflow');
    expect(manifest.runtime.command).toBe('dao');
    expect(manifest.runtime.args).toEqual([
      '--flow',
      'ti',
      'serve',
      '--port',
      '${PORT}',
      '--exit-on-stdin-eof',
    ]);
  });
});

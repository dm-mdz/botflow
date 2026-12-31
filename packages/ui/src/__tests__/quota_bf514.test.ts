import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { beforeEach, describe, expect, it } from 'vitest';
import { acctUsageStore } from '../bindings/acct_usage.svelte';
import { catalogStore, normalizeHarnessDiagItem } from '../bindings/catalog.svelte';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { pushRouter, TOPICS } from '../rpc/push_router';
import QuotaPopover from '../shells/wide/sidebar/QuotaPopover.svelte';
import {
  clearQuotaSwrCache,
  getCachedQuotaSnapshot,
  parseQuotaResponse,
} from '../lib/quota_fetch_helper';
import { mockRpcTransport } from './test_harness';

const textDecoder = new TextDecoder();

function decodeParams(bytes: Uint8Array): Record<string, unknown> {
  if (!bytes || bytes.length === 0) return {};
  try {
    const parsed = JSON.parse(textDecoder.decode(bytes)) as Record<string, unknown>;
    if (parsed && typeof parsed.params === 'object' && parsed.params !== null) {
      return parsed.params as Record<string, unknown>;
    }
    return parsed && typeof parsed === 'object' ? parsed : {};
  } catch {
    return {};
  }
}

describe('BF-514: Antigravity weekly/5h quota accuracy, stale SWR upgrade & force refresh', () => {
  beforeEach(() => {
    clearQuotaSwrCache();
    acctUsageStore.providers = [
      { id: 42, vendor: 'agy', label: 'Antigravity CLI', active: true, hasSecret: false, authKind: 'cli' },
    ];
    acctUsageStore.quotaByProvider = {};
    catalogStore.harnessDiag = {
      agy: normalizeHarnessDiagItem({
        vendor: 'agy',
        cli: 'agy',
        path: '/usr/local/bin/agy',
        status: 'ok',
        logged_in: true,
        installed: true,
        version: '1.6.0',
      }),
    };
    workspaceStore.bots = [
      {
        id: 101,
        projId: 1,
        groupId: null,
        name: 'Gemini 主控',
        role: '架构师',
        vendor: 'agy',
        model: 'gemini-4-neon-high',
        reasoningTier: 'high',
        permMode: 'default',
        isManager: true,
        sortOrder: 0,
        hidden: false,
        pinned: false,
        handoffSummary: '',
        execDeviceId: 'local',
        bindEpoch: 1,
        extraDirs: [],
      },
    ];
    routerStore.selectedBotId = 101;
  });

  it('parses live agy weekly/5h buckets accurately including 0.5647, 0.9915, 0.5 and exact 0', () => {
    const parsed = parseQuotaResponse('agy', {
      vendor: 'agy',
      valid: true,
      stale: false,
      data_source: 'exact',
      plan: 'Antigravity',
      remaining_ratio: 0,
      buckets: [
        {
          group: 'Gemini Models',
          window: 'weekly',
          remaining_ratio: 0.5647,
          reset_ms: Date.parse('2026-12-20T00:50:58Z'),
        },
        {
          group: 'Gemini Models',
          window: '5h',
          remaining_ratio: 0.9915,
          reset_ms: Date.parse('2026-12-15T18:14:36Z'),
        },
        {
          group: 'Claude and GPT models',
          window: 'weekly',
          remaining_ratio: 0.5,
          reset_ms: Date.parse('2026-12-22T12:27:50Z'),
        },
        {
          group: 'Claude and GPT models',
          window: '5h',
          remaining_ratio: 0,
          reset_ms: Date.parse('2026-12-15T17:27:50Z'),
        },
      ],
    });
    expect(parsed).not.toBeNull();
    expect(parsed?.dataSource).toBe('exact');
    expect(parsed?.buckets).toHaveLength(4);
    expect(parsed?.buckets?.[0]).toMatchObject({
      group: 'Gemini Models',
      window: '7d',
      remainingRatio: 0.5647,
    });
    expect(parsed?.buckets?.[1]).toMatchObject({
      group: 'Gemini Models',
      window: '5h',
      remainingRatio: 0.9915,
    });
    expect(parsed?.buckets?.[2]).toMatchObject({
      group: 'Claude and GPT models',
      window: '7d',
      remainingRatio: 0.5,
    });
    expect(parsed?.buckets?.[3]).toMatchObject({
      group: 'Claude and GPT models',
      window: '5h',
      remainingRatio: 0,
    });
  });

  it('reads 4869 cache on open (0 auto-probe), upgrades live via TOPIC_ACCT push, and runs 4880 probe on manual refresh', async () => {
    const rpcLog: Array<{ method: string; force: unknown }> = [];
    acctUsageStore.init();

    mockRpcTransport(async (req) => {
      const body = decodeParams(req.bodyBytes);
      if (req.method === 'acct.quota.get' || req.method === 'acct.quota.probe') {
        rpcLog.push({ method: req.method, force: body.force });
        if (req.method === 'acct.quota.get') {
          return {
            ok: true,
            result: {
              vendor: 'agy',
              valid: true,
              stale: true,
              data_source: 'estimated',
              buckets: [
                { group: 'Gemini Models', window: '7d', remaining_ratio: 0.88 },
                { group: 'Gemini Models', window: '5h', remaining_ratio: 1.0 },
                { group: 'Claude and GPT models', window: '7d', remaining_ratio: 0.9 },
                { group: 'Claude and GPT models', window: '5h', remaining_ratio: 0.95 },
              ],
            },
          };
        }
        return {
          ok: true,
          result: {
            vendor: 'agy',
            valid: true,
            stale: false,
            data_source: 'exact',
            buckets: [
              {
                group: 'Gemini Models',
                window: '7d',
                remaining_ratio: 0.51,
                reset_ms: Date.parse('2026-12-20T00:50:58Z'),
              },
              {
                group: 'Gemini Models',
                window: '5h',
                remaining_ratio: 0.9915,
                reset_ms: Date.parse('2026-12-15T18:14:36Z'),
              },
              {
                group: 'Claude and GPT models',
                window: '7d',
                remaining_ratio: 0.5,
                reset_ms: Date.parse('2026-12-22T12:27:50Z'),
              },
              {
                group: 'Claude and GPT models',
                window: '5h',
                remaining_ratio: 0,
                reset_ms: Date.parse('2026-12-15T17:27:50Z'),
              },
            ],
          },
        };
      }
      if (req.method === 'acct.usage.query') return { ok: true, result: { turns: [] } };
      if (req.method === 'acct.budget.get') return { ok: true, result: {} };
      return { ok: true, result: {} };
    });

    const qp = render(QuotaPopover, { open: true, onClose: () => {} });

    // BF-866: open reads 4869 cache ONLY (0ms, renders 88% immediately, NEVER auto-calls 4880 probe)
    await waitFor(() => {
      expect(screen.getByTestId('quota-pool-current').textContent).toContain('88%');
    });
    expect(rpcLog).toEqual([{ method: 'acct.quota.get', force: false }]);

    // Backend 10m patrol emits TOPIC_ACCT acct.quota.updated -> O(1) push updates live UI to 56% / 99% / 50% / 0%
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_ACCT,
      event: 'acct.quota.updated',
      payload: {
        event: 'acct.quota.updated',
        vendor: 'agy',
        valid: true,
        stale: false,
        data_source: 'exact',
        buckets: [
          { group: 'Gemini Models', window: '7d', remaining_ratio: 0.5647, reset_ms: Date.parse('2026-12-20T00:50:58Z') },
          { group: 'Gemini Models', window: '5h', remaining_ratio: 0.9915, reset_ms: Date.parse('2026-12-15T18:14:36Z') },
          { group: 'Claude and GPT models', window: '7d', remaining_ratio: 0.5, reset_ms: Date.parse('2026-12-22T12:27:50Z') },
          { group: 'Claude and GPT models', window: '5h', remaining_ratio: 0, reset_ms: Date.parse('2026-12-15T17:27:50Z') },
        ],
      },
    });
    await waitFor(() => {
      expect(screen.getByTestId('quota-pool-current').textContent).toContain('56%');
    });
    expect(screen.queryByTestId('quota-channel-badge-agy')).toBeNull();
    expect(qp.container.textContent).toContain('99%');
    expect(qp.container.textContent).toContain('50%');
    expect(qp.container.textContent).toContain('0%');
    expect(rpcLog).toHaveLength(1);

    // Store & SWR cache stay synced with fresh weekly quota
    expect(getCachedQuotaSnapshot().isStale).toBe(false);
    expect(acctUsageStore.quotaByProvider[42]?.buckets).toHaveLength(4);
    expect(acctUsageStore.quotaByProvider[42]?.buckets[0]?.used).toBeCloseTo(43.5, 1);

    // Manual refresh triggers exactly one acct.quota.probe(force: true) -> 51% (no redundant 2nd call)
    const refBtn = screen.getByTestId('quota-refresh-btn') as HTMLButtonElement;
    await waitFor(() => expect(refBtn.disabled).toBe(false));
    await fireEvent.click(refBtn);
    await waitFor(() => {
      expect(screen.getByTestId('quota-pool-current').textContent).toContain('51%');
    });
    expect(screen.queryByTestId('quota-channel-badge-agy')).toBeNull();
    expect(rpcLog).toHaveLength(2);
    expect(rpcLog[1]).toEqual({ method: 'acct.quota.probe', force: true });
    qp.unmount();
  });
});

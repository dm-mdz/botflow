import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { beforeEach, describe, expect, it } from 'vitest';
import { acctUsageStore } from '../stores/acct_usage.svelte';
import { catalogStore, normalizeHarnessDiagItem } from '../stores/catalog.svelte';
import { routerStore } from '../stores/router.svelte';
import { workspaceStore } from '../stores/workspace.svelte';
import QuotaPopover from '../view/sidebar/QuotaPopover.svelte';
import {
  clearQuotaSwrCache,
  getCachedQuotaSnapshot,
  parseQuotaResponse,
} from '../view/sidebar/quota-fetch-helper';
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

  it('upgrades stale SWR snapshot automatically via acct.quota.probe and syncs fresh weekly quota to acctUsageStore', async () => {
    const rpcLog: Array<{ method: string; force: unknown }> = [];
    let probeStage = 0;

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
        probeStage += 1;
        const weeklyRatio = probeStage === 1 ? 0.5647 : 0.51;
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
                remaining_ratio: weeklyRatio,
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

    // Initial stale SWR triggers automatic follow-up acct.quota.probe(force: true) and lands 56% / 99% / 50% / 0%
    // ANOM-7: bucketGroups.length > 0 omits duplicate top-row quota-channel-badge-agy; verify live 56% in current bucket pool
    await waitFor(() => {
      expect(screen.getByTestId('quota-pool-current').textContent).toContain('56%');
    });
    expect(screen.queryByTestId('quota-channel-badge-agy')).toBeNull();
    expect(qp.container.textContent).toContain('99%');
    expect(qp.container.textContent).toContain('50%');
    expect(qp.container.textContent).toContain('0%');
    expect(rpcLog).toEqual([
      { method: 'acct.quota.get', force: undefined },
      { method: 'acct.quota.probe', force: true },
    ]);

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
    expect(rpcLog).toHaveLength(3);
    expect(rpcLog[2]).toEqual({ method: 'acct.quota.probe', force: true });
    qp.unmount();
  });
});

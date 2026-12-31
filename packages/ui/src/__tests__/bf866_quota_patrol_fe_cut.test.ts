// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { ROLE_TIER } from '@botflow/core/protocol';
import { acctUsageStore } from '../bindings/acct_usage.svelte';
import { catalogStore, normalizeHarnessDiagItem } from '../bindings/catalog.svelte';
import { clusterStore, type ClusterNode } from '../bindings/cluster.svelte';
import * as qh from '../lib/quota_fetch_helper';
import { pushRouter, TOPICS } from '../rpc/push_router';
import CompactLeftDrawer from '../shells/compact/CompactLeftDrawer.svelte';
import QuotaPopover from '../shells/wide/sidebar/QuotaPopover.svelte';
import { mockRpcTransport, resetTestHarness } from './test_harness';

const UI_SRC_ROOT = path.resolve(process.cwd(), 'src');

function decodeParams(bytes: Uint8Array): Record<string, unknown> {
  if (!bytes || bytes.length === 0) return {};
  const parsed = JSON.parse(new TextDecoder().decode(bytes)) as { params?: Record<string, unknown> };
  return parsed?.params ?? {};
}

function makeNode(deviceId: string, name: string, isLocal: boolean): ClusterNode {
  return {
    deviceId,
    name,
    platform: 'macos',
    osLabel: 'macOS',
    rttMs: isLocal ? 0 : 8,
    remoteControlAllowed: true,
    online: true,
    isPrimary: isLocal,
    isLocal,
    roleTier: ROLE_TIER.WORKSTATION,
    deviceFormFactor: 'desktop',
    botCap: 'harness_ready',
    harnessCaps: {
      agy: { enabled: true },
      codex: { enabled: true },
      claude: { enabled: true },
    },
  };
}

describe('BF-866 S5 Quota Frontend Offload (4869 0ms cache + TOPIC_ACCT push + 4880 manual probe + 4875 by_vendor)', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    qh.clearQuotaSwrCache();
    acctUsageStore.init();
    acctUsageStore.providers = [
      { id: 1, vendor: 'agy', label: 'AGY', active: true, hasSecret: false, authKind: 'cli' },
      { id: 2, vendor: 'codex', label: 'Codex', active: true, hasSecret: false, authKind: 'cli' },
      { id: 3, vendor: 'claude', label: 'Claude', active: true, hasSecret: false, authKind: 'cli' },
    ];
    acctUsageStore.quotaByProvider = {};
    acctUsageStore.quotaByDevice = {};
    acctUsageStore.quotaOfflineByDevice = {};
    acctUsageStore.setSelectedQuotaDevice('');
    catalogStore.harnessDiag = {
      agy: normalizeHarnessDiagItem({ vendor: 'agy', cli: 'agy', status: 'ok', logged_in: true, installed: true }),
      codex: normalizeHarnessDiagItem({ vendor: 'codex', cli: 'codex', status: 'ok', logged_in: true, installed: true }),
      claude: normalizeHarnessDiagItem({ vendor: 'claude', cli: 'claude', status: 'ok', logged_in: true, installed: true }),
    };
    clusterStore.status = { ...clusterStore.status, localDeviceId: 'dev-mac-local' };
    clusterStore.nodes = [makeNode('dev-mac-local', 'MacMini', true)];
  });

  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    qh.clearQuotaSwrCache();
    vi.restoreAllMocks();
  });

  it('deletes legacy quota_parser.ts & 1L sidebar/quota_pool_mapper.ts shim cleanly', () => {
    expect(fs.existsSync(path.join(UI_SRC_ROOT, 'lib/quota_parser.ts'))).toBe(false);
    expect(fs.existsSync(path.join(UI_SRC_ROOT, 'shells/wide/sidebar/quota_pool_mapper.ts'))).toBe(false);
    expect(fs.existsSync(path.join(UI_SRC_ROOT, 'lib/quota_pool_mapper.ts'))).toBe(true);
  });

  it('calls single 4869 acct.quota.get(vendor="all", force=false) on open, consumes 4875 by_vendor[], and NEVER auto-calls 4880 probe even when stale', async () => {
    const rpcCalls: Array<{ method: string; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      const params = decodeParams(req.bodyBytes);
      rpcCalls.push({ method: req.method, params });
      if (req.method === 'acct.quota.get') {
        return {
          ok: true,
          result: {
            device_id: 'dev-mac-local',
            offline: false,
            patrol_interval_ms: 600000,
            next_patrol_ms: Date.now() + 300000,
            items: [
              {
                device_id: 'dev-mac-local',
                offline: false,
                vendor: 'agy',
                supported: true,
                valid: true,
                stale: true,
                in_flight: false,
                throttled: false,
                data_source: 'estimated',
                plan: 'Antigravity',
                buckets: [{ group: 'Gemini Models', window: '7d', remaining_ratio: 0.82 }],
              },
              {
                device_id: 'dev-mac-local',
                offline: false,
                vendor: 'codex',
                supported: true,
                valid: true,
                stale: false,
                in_flight: false,
                throttled: false,
                data_source: 'exact',
                plan: 'pro_20x',
                buckets: [{ group: 'Codex', window: '7d', remaining_ratio: 0.68 }],
              },
              {
                device_id: 'dev-mac-local',
                offline: false,
                vendor: 'claude',
                supported: true,
                valid: true,
                stale: false,
                in_flight: false,
                throttled: false,
                data_source: 'exact',
                plan: 'Max',
                buckets: [{ group: 'Claude', window: '5h', remaining_ratio: 0.91 }],
              },
            ],
          },
        };
      }
      if (req.method === 'acct.usage.query') {
        return {
          ok: true,
          result: {
            by_vendor: [
              { vendor: 'agy', turns: 6, input_tokens: 400_000, output_tokens: 50_000, total_tokens: 450_000, cost_usd: 0.42, cache_hit_pct: 75 },
            ],
            turns: [],
          },
        };
      }
      return { ok: true, result: {} };
    });

    const qp = render(QuotaPopover, { open: true, onClose: vi.fn() });
    await waitFor(() => {
      expect(screen.getByTestId('quota-buckets-agy').textContent).toContain('82%');
      expect(screen.getByTestId('quota-buckets-codex').textContent).toContain('68%');
      expect(screen.getByTestId('quota-buckets-claude').textContent).toContain('91%');
      expect(screen.getByTestId('quota-channel-today-agy').textContent).toContain('450K tok');
    });

    // Exactly ONE batch 4869 call with vendor='all' & force=false, ZERO 4880 probe calls!
    const getCalls = rpcCalls.filter((c) => c.method === 'acct.quota.get');
    const probeCalls = rpcCalls.filter((c) => c.method === 'acct.quota.probe');
    expect(getCalls).toHaveLength(1);
    expect(getCalls[0]?.params).toMatchObject({ vendor: 'all', force: false });
    expect(probeCalls).toHaveLength(0);
    qp.unmount();
  });

  it('ingests local acct.quota.updated & remote peer.acct.quota.updated via TOPIC_ACCT in O(1) without calling acct.provider.list', async () => {
    clusterStore.nodes = [
      makeNode('dev-mac-local', 'MacMini', true),
      makeNode('dev-win-remote', 'WorkPC', false),
    ];
    const providerListCalls: string[] = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'acct.provider.list') {
        providerListCalls.push(req.method);
        return { ok: true, result: { providers: [] } };
      }
      if (req.method === 'acct.quota.get') {
        return {
          ok: true,
          result: {
            device_id: 'dev-mac-local',
            offline: false,
            items: [
              {
                vendor: 'agy',
                valid: true,
                stale: false,
                data_source: 'exact',
                buckets: [{ group: 'Gemini Models', window: '5h', remaining_ratio: 0.7 }],
              },
            ],
          },
        };
      }
      return { ok: true, result: {} };
    });

    const qp = render(QuotaPopover, { open: true, onClose: vi.fn() });
    await waitFor(() => expect(screen.getByTestId('quota-buckets-agy').textContent).toContain('70%'));

    // 1) Local patrol push updates open popover immediately without touching acct.provider.list
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_ACCT,
      event: 'acct.quota.updated',
      payload: {
        event: 'acct.quota.updated',
        device_id: 'dev-mac-local',
        vendor: 'agy',
        valid: true,
        stale: false,
        in_flight: false,
        data_source: 'exact',
        buckets: [{ group: 'Gemini Models', window: '5h', remaining_ratio: 0.44 }],
      },
    });
    await waitFor(() => expect(screen.getByTestId('quota-buckets-agy').textContent).toContain('44%'));
    expect(providerListCalls).toHaveLength(0);

    // 2) Remote peer push isolates into quotaByDevice['dev-win-remote'] without mutating local UI (stays 44%)
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_ACCT,
      event: 'peer.acct.quota.updated',
      payload: {
        event: 'acct.quota.updated',
        device_id: 'dev-win-remote',
        vendor: 'agy',
        valid: true,
        stale: false,
        data_source: 'exact',
        buckets: [{ group: 'Gemini Models', window: '5h', remaining_ratio: 0.19 }],
      },
    });
    expect(screen.getByTestId('quota-buckets-agy').textContent).toContain('44%');
    expect(acctUsageStore.quotaByDevice['dev-win-remote']?.agy?.info?.remainingRatio).toBeCloseTo(0.19, 2);
    expect(providerListCalls).toHaveLength(0);

    // 3) Switching to dev-win-remote hydrates pushed 19% immediately
    await fireEvent.click(screen.getByTestId('quota-host-switcher-btn'));
    await fireEvent.click(screen.getByTestId('quota-host-opt-dev-win-remote'));
    await waitFor(() => expect(screen.getByTestId('quota-buckets-agy').textContent).toContain('19%'));

    // 4) Non-quota TOPIC_ACCT event still refreshes providers
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_ACCT,
      event: 'acct.provider.updated',
      payload: { event: 'acct.provider.updated' },
    });
    await waitFor(() => expect(providerListCalls).toHaveLength(1));
    qp.unmount();
  });

  it('preserves last valid snapshot with ZERO bogus error badge when 4880 manual probe is throttled (10s cooldown) or in_flight', async () => {
    let probeCount = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'acct.quota.get') {
        return {
          ok: true,
          result: {
            device_id: 'dev-mac-local',
            offline: false,
            items: [
              {
                vendor: 'agy',
                valid: true,
                stale: false,
                data_source: 'exact',
                buckets: [{ group: 'Gemini Models', window: '7d', remaining_ratio: 0.77 }],
              },
            ],
          },
        };
      }
      if (req.method === 'acct.quota.probe') {
        probeCount += 1;
        return {
          ok: true,
          result: {
            device_id: 'dev-mac-local',
            offline: false,
            items: [
              {
                vendor: 'agy',
                valid: false,
                stale: true,
                in_flight: true,
                throttled: true,
                retry_after_ms: 8500,
                data_source: 'unavailable',
                buckets: [],
              },
            ],
          },
        };
      }
      return { ok: true, result: {} };
    });

    const drawer = render(CompactLeftDrawer, {
      open: true,
      initialQuotaExpanded: true,
      onClose: vi.fn(),
      onOpenSubpage: vi.fn(),
      onOpenPair: vi.fn(),
    });
    await waitFor(() => expect(screen.getByTestId('quota-buckets-agy').textContent).toContain('77%'));

    // Manual refresh hits 10s backend cooldown (throttled: true, in_flight: true) -> keeps 77%, ZERO stale/error badge
    await fireEvent.click(screen.getByLabelText('刷新额度'));
    await waitFor(() => expect(probeCount).toBe(1));
    await waitFor(() => expect((screen.getByLabelText('刷新额度') as HTMLButtonElement).disabled).toBe(false));
    expect(screen.getByTestId('quota-buckets-agy').textContent).toContain('77%');
    expect(screen.queryByTestId('quota-stale-badge-agy')).toBeNull();
    drawer.unmount();
  });
});

import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { beforeEach, describe, expect, it } from 'vitest';
import { ROLE_TIER } from '@botflow/core/protocol';
import { acctUsageStore } from '../bindings/acct_usage.svelte';
import { catalogStore, normalizeHarnessDiagItem } from '../bindings/catalog.svelte';
import { clusterStore, type ClusterNode } from '../bindings/cluster.svelte';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import QuotaPopover from '../shells/wide/sidebar/QuotaPopover.svelte';
import {
  clearQuotaSwrCache,
  filterQuotaEligibleNodes,
  getCachedQuotaSnapshot,
  nodeHasEnabledHarness,
  parseQuotaResponse,
  syncVendorQuotas,
} from '../lib/quota_fetch_helper';
import { mockRpcTransport } from './test_harness';

const decoder = new TextDecoder();

function decodeParams(bytes: Uint8Array): Record<string, unknown> {
  if (!bytes || bytes.length === 0) return {};
  try {
    const parsed = JSON.parse(decoder.decode(bytes)) as Record<string, unknown>;
    if (parsed && typeof parsed.params === 'object' && parsed.params !== null) {
      return parsed.params as Record<string, unknown>;
    }
    return parsed && typeof parsed === 'object' ? parsed : {};
  } catch {
    return {};
  }
}

function makeNode(overrides: Partial<ClusterNode> & { deviceId: string; name: string }): ClusterNode {
  return {
    deviceId: overrides.deviceId,
    name: overrides.name,
    platform: overrides.platform ?? 'macos',
    osLabel: overrides.osLabel ?? 'macOS',
    rttMs: overrides.rttMs ?? 12,
    remoteControlAllowed: overrides.remoteControlAllowed ?? true,
    online: overrides.online ?? true,
    isPrimary: overrides.isPrimary ?? false,
    isLocal: overrides.isLocal ?? false,
    roleTier: overrides.roleTier ?? ROLE_TIER.WORKSTATION,
    deviceFormFactor: overrides.deviceFormFactor ?? 'desktop',
    botCap: overrides.botCap ?? 'harness_ready',
    harnessCaps: overrides.harnessCaps ?? {
      agy: { enabled: true },
    },
    isMetered: false,
    isManaged: true,
    scopeMask: 0x07,
  };
}

function makeMultiHostNodes(): ClusterNode[] {
  return [
    makeNode({ deviceId: 'macpc', name: 'macpc', isLocal: true, isPrimary: true, online: true }),
    makeNode({ deviceId: 'desktop-win-01', name: 'desktop-win-01', platform: 'windows', osLabel: 'Windows', online: true }),
    makeNode({ deviceId: 'linux-host-01', name: 'linux-host-01', platform: 'windows', osLabel: 'Windows', online: false }),
    makeNode({
      deviceId: 'barepc',
      name: 'barepc',
      platform: 'linux',
      osLabel: 'Linux',
      online: true,
      botCap: 'managed_only',
      harnessCaps: {},
    }),
    makeNode({
      deviceId: 'disabledpc',
      name: 'disabledpc',
      platform: 'windows',
      osLabel: 'Windows',
      online: true,
      harnessCaps: { agy: { enabled: false }, codex: { enabled: false } },
    }),
    makeNode({
      deviceId: 'iphone13',
      name: 'iPhone 13',
      platform: 'ios',
      osLabel: 'iOS',
      roleTier: ROLE_TIER.PORTABLE_CTRL,
      deviceFormFactor: 'phone',
      botCap: 'control_only',
      online: true,
    }),
  ];
}

function bucketRemainingRatio(bucket: unknown): number | undefined {
  if (!bucket || typeof bucket !== 'object') return undefined;
  const rec = bucket as { remaining_ratio?: number; used?: number; limit?: number };
  if (typeof rec.remaining_ratio === 'number') return rec.remaining_ratio;
  if (typeof rec.limit === 'number' && rec.limit > 0 && typeof rec.used === 'number') {
    return (rec.limit - rec.used) / rec.limit;
  }
  return undefined;
}

function makeQuotaResult(deviceId: string, ratio: number) {
  return {
    device_id: deviceId,
    vendor: 'agy',
    valid: true,
    stale: false,
    offline: false,
    data_source: 'exact',
    plan: 'Antigravity',
    remaining_ratio: ratio,
    buckets: [
      { group: 'Gemini Models', window: '7d', remaining_ratio: ratio },
      { group: 'Gemini Models', window: '5h', remaining_ratio: ratio },
    ],
  };
}

describe('BF-640: Multi-Host Quota Switcher (Desktop & iPad QuotaPopover)', () => {
  beforeEach(() => {
    clearQuotaSwrCache();
    acctUsageStore.providers = [
      { id: 42, vendor: 'agy', label: 'Antigravity CLI', active: true, hasSecret: false, authKind: 'cli' },
    ];
    acctUsageStore.quotaByProvider = {};
    acctUsageStore.quotaByDevice = {};
    acctUsageStore.quotaOfflineByDevice = {};
    acctUsageStore.setSelectedQuotaDevice('');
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
    workspaceStore.bots = [];
    routerStore.selectedBotId = 0;
    clusterStore.nodes = makeMultiHostNodes();
  });

  it('1. renders compact host switcher inside 268px popover with ONLY online + enabled-harness desktop nodes (excluding offline, no-harness, disabled-harness, and mobile/control-only nodes)', async () => {
    mockRpcTransport(async (req) => {
      if (req.method === 'acct.quota.get' || req.method === 'acct.quota.probe') {
        return { ok: true, result: makeQuotaResult('macpc', 0.82) };
      }
      return { ok: true, result: {} };
    });

    const fsModName = 'node:fs';
    const fsMod = (await import(/* @vite-ignore */ fsModName)) as {
      readFileSync: (u: URL, enc: string) => string;
    };
    const cssRel = '../shells/wide/sidebar/quota_popover.css';
    const cssText = fsMod.readFileSync(new URL(cssRel, import.meta.url), 'utf8');
    expect(cssText).toMatch(/\.bf-pop\s*\{[^}]*width:\s*268px;/);

    const view = render(QuotaPopover, { open: true });
    const btn = screen.getByTestId('quota-host-switcher-btn');
    expect(btn.textContent).toContain('macpc');

    await fireEvent.click(btn);
    const list = screen.getByTestId('quota-host-list');
    expect(list.getAttribute('role')).toBe('radiogroup');
    expect(screen.getByTestId('quota-host-opt-macpc')).toBeTruthy();
    expect(screen.getByTestId('quota-host-opt-desktop-win-01')).toBeTruthy();
    expect(screen.queryByTestId('quota-host-opt-linux-host-01')).toBeNull();
    expect(screen.queryByTestId('quota-host-opt-barepc')).toBeNull();
    expect(screen.queryByTestId('quota-host-opt-disabledpc')).toBeNull();
    expect(screen.queryByTestId('quota-host-opt-iphone13')).toBeNull();
    expect(list.textContent).not.toContain('离线');
    expect(list.textContent).not.toContain('Offline');
    expect(list.querySelector('.is-off, .is-offline')).toBeNull();
    expect(btn.querySelector('.is-off, .is-offline')).toBeNull();
    view.unmount();
  });

  it('2. switching macpc -> desktop-win-01 sends target_device_id="desktop-win-01" and isolates quotaByDevice without mutating local quotaByProvider', async () => {
    const calls: Array<{ method: string; target_device_id: unknown }> = [];
    mockRpcTransport(async (req) => {
      const p = decodeParams(req.bodyBytes);
      if (req.method === 'acct.quota.get' || req.method === 'acct.quota.probe') {
        calls.push({ method: req.method, target_device_id: p.target_device_id });
        const dev = typeof p.target_device_id === 'string' ? p.target_device_id : 'macpc';
        return { ok: true, result: makeQuotaResult(dev, dev === 'desktop-win-01' ? 0.37 : 0.88) };
      }
      return { ok: true, result: {} };
    });

    const view = render(QuotaPopover, { open: true });
    await waitFor(() => expect(screen.getByTestId('quota-buckets-agy').textContent).toContain('88%'));
    const localSnapshotBefore = bucketRemainingRatio(acctUsageStore.quotaByProvider[42]?.buckets?.[0]);
    expect(localSnapshotBefore).toBe(0.88);

    await fireEvent.click(screen.getByTestId('quota-host-switcher-btn'));
    await fireEvent.click(screen.getByTestId('quota-host-opt-desktop-win-01'));

    await waitFor(() => expect(screen.getByTestId('quota-buckets-agy').textContent).toContain('37%'));
    expect(calls.some((c) => c.target_device_id === 'desktop-win-01')).toBe(true);
    expect(bucketRemainingRatio(acctUsageStore.quotaByDevice['desktop-win-01']?.agy?.buckets?.[0])).toBe(0.37);
    expect(bucketRemainingRatio(acctUsageStore.quotaByProvider[42]?.buckets?.[0])).toBe(0.88);
    view.unmount();
  });

  it('3. switching back desktop-win-01 -> macpc renders cached macpc snapshot immediately with zero cross-talk', async () => {
    let quotaRpcCount = 0;
    mockRpcTransport(async (req) => {
      const p = decodeParams(req.bodyBytes);
      if (req.method === 'acct.quota.get' || req.method === 'acct.quota.probe') {
        quotaRpcCount += 1;
        const dev = typeof p.target_device_id === 'string' ? p.target_device_id : 'macpc';
        return { ok: true, result: makeQuotaResult(dev, dev === 'desktop-win-01' ? 0.41 : 0.91) };
      }
      return { ok: true, result: {} };
    });

    const view = render(QuotaPopover, { open: true });
    await waitFor(() => expect(screen.getByTestId('quota-buckets-agy').textContent).toContain('91%'));

    await fireEvent.click(screen.getByTestId('quota-host-switcher-btn'));
    await fireEvent.click(screen.getByTestId('quota-host-opt-desktop-win-01'));
    await waitFor(() => expect(screen.getByTestId('quota-buckets-agy').textContent).toContain('41%'));

    const countBeforeReturn = quotaRpcCount;
    await fireEvent.click(screen.getByTestId('quota-host-switcher-btn'));
    await fireEvent.click(screen.getByTestId('quota-host-opt-macpc'));

    // Immediate cached hydration with zero extra RPC and zero cross-talk
    expect(screen.getByTestId('quota-buckets-agy').textContent).toContain('91%');
    expect(screen.getByTestId('quota-buckets-agy').textContent).not.toContain('41%');
    expect(quotaRpcCount).toBe(countBeforeReturn);
    view.unmount();
  });

  it('4. slow out-of-order desktop-win-01 response arriving after switching back to macpc is ignored in UI (syncGen guard) while cached under desktop-win-01', async () => {
    let resolveDesktopWin!: (val: { ok: true; result: ReturnType<typeof makeQuotaResult> }) => void;
    const desktopWinPromise = new Promise<{ ok: true; result: ReturnType<typeof makeQuotaResult> }>((r) => {
      resolveDesktopWin = r;
    });

    mockRpcTransport(async (req) => {
      const p = decodeParams(req.bodyBytes);
      if (req.method === 'acct.quota.get' || req.method === 'acct.quota.probe') {
        if (p.target_device_id === 'desktop-win-01') return desktopWinPromise;
        return { ok: true, result: makeQuotaResult('macpc', 0.93) };
      }
      return { ok: true, result: {} };
    });

    const view = render(QuotaPopover, { open: true });
    await waitFor(() => expect(screen.getByTestId('quota-buckets-agy').textContent).toContain('93%'));

    // Switch to desktop-win-01 (starts slow in-flight RPC), then immediately switch back to macpc
    await fireEvent.click(screen.getByTestId('quota-host-switcher-btn'));
    await fireEvent.click(screen.getByTestId('quota-host-opt-desktop-win-01'));
    await fireEvent.click(screen.getByTestId('quota-host-switcher-btn'));
    await fireEvent.click(screen.getByTestId('quota-host-opt-macpc'));

    // Resolve slow desktop-win-01 response out of order
    resolveDesktopWin({ ok: true, result: makeQuotaResult('desktop-win-01', 0.19) });
    await waitFor(() => expect(getCachedQuotaSnapshot('desktop-win-01').quotasByVendor.get('agy')?.remainingRatio).toBe(0.19));

    // Active UI stays pinned to macpc (93%), NOT overwritten by 19%
    expect(screen.getByTestId('quota-buckets-agy').textContent).toContain('93%');
    expect(screen.getByTestId('quota-buckets-agy').textContent).not.toContain('19%');
    expect(bucketRemainingRatio(acctUsageStore.quotaByDevice['desktop-win-01']?.agy?.buckets?.[0])).toBe(0.19);
    view.unmount();
  });

  it('5. clicking quota-refresh-btn invokes acct.quota.probe ONLY for currently selected target_device_id', async () => {
    const probeTargets: Array<unknown> = [];
    mockRpcTransport(async (req) => {
      const p = decodeParams(req.bodyBytes);
      if (req.method === 'acct.quota.probe') {
        probeTargets.push(p.target_device_id ?? '__local__');
      }
      if (req.method === 'acct.quota.get' || req.method === 'acct.quota.probe') {
        const dev = typeof p.target_device_id === 'string' ? p.target_device_id : 'macpc';
        return { ok: true, result: makeQuotaResult(dev, dev === 'desktop-win-01' ? 0.64 : 0.85) };
      }
      return { ok: true, result: {} };
    });

    const view = render(QuotaPopover, { open: true });
    await waitFor(() => expect(screen.getByTestId('quota-buckets-agy').textContent).toContain('85%'));

    await fireEvent.click(screen.getByTestId('quota-host-switcher-btn'));
    await fireEvent.click(screen.getByTestId('quota-host-opt-desktop-win-01'));
    await waitFor(() => expect(screen.getByTestId('quota-buckets-agy').textContent).toContain('64%'));

    probeTargets.length = 0;
    await fireEvent.click(screen.getByTestId('quota-refresh-btn'));
    await waitFor(() => expect(probeTargets).toContain('desktop-win-01'));
    expect(probeTargets).toEqual(['desktop-win-01']);
    view.unmount();
  });

  it('6. transient runtime offline response shows offline banner & preserves cached snapshot; once cluster marks host offline it is filtered out and falls back to local host', async () => {
    let desktopWinOfflineRpc = false;
    mockRpcTransport(async (req) => {
      const p = decodeParams(req.bodyBytes);
      if (req.method === 'acct.quota.get' || req.method === 'acct.quota.probe') {
        if (p.target_device_id === 'desktop-win-01') {
          if (desktopWinOfflineRpc) {
            return {
              ok: true,
              result: {
                device_id: 'desktop-win-01',
                vendor: 'agy',
                offline: true,
                data_source: 'offline',
                error_code: 'DEVICE_OFFLINE',
                buckets: [],
              },
            };
          }
          return { ok: true, result: makeQuotaResult('desktop-win-01', 0.52) };
        }
        return { ok: true, result: makeQuotaResult('macpc', 0.84) };
      }
      return { ok: true, result: {} };
    });

    // Seed cached snapshot for desktop-win-01 before transient disconnect
    await syncVendorQuotas(['agy'], new Map(), { targetDeviceId: 'desktop-win-01', isLocalDevice: false });
    expect(getCachedQuotaSnapshot('desktop-win-01').quotasByVendor.get('agy')?.remainingRatio).toBe(0.52);

    const parsedOff = parseQuotaResponse('agy', {
      device_id: 'desktop-win-01',
      vendor: 'agy',
      offline: true,
      data_source: 'offline',
      error_code: 'DEVICE_OFFLINE',
      buckets: [],
    });
    expect(parsedOff?.offline).toBe(true);
    expect(parsedOff?.deviceId).toBe('desktop-win-01');

    const view = render(QuotaPopover, { open: true });
    await waitFor(() => expect(screen.getByTestId('quota-buckets-agy').textContent).toContain('84%'));

    // Switch to desktop-win-01 while still listed online, then trigger manual refresh after transient disconnect
    await fireEvent.click(screen.getByTestId('quota-host-switcher-btn'));
    await fireEvent.click(screen.getByTestId('quota-host-opt-desktop-win-01'));
    await waitFor(() => expect(screen.getByTestId('quota-buckets-agy').textContent).toContain('52%'));

    desktopWinOfflineRpc = true;
    await fireEvent.click(screen.getByTestId('quota-refresh-btn'));
    await waitFor(() => expect(screen.getByTestId('quota-host-offline-banner').textContent).toContain('离线'));
    // Wait for refresh min-spin to settle; online cluster node keeps refresh button enabled (#32749)
    await waitFor(() => expect((screen.getByTestId('quota-refresh-btn') as HTMLButtonElement).disabled).toBe(false));
    expect(screen.getByTestId('quota-buckets-agy').textContent).toContain('52%');

    // Once cluster node list updates desktop-win-01 -> online: false, desktop-win-01 is filtered out & UI falls back to macpc (84%)
    clusterStore.nodes = clusterStore.nodes.map((n) =>
      n.deviceId === 'desktop-win-01' ? { ...n, online: false } : n,
    );
    await waitFor(() => {
      expect(screen.queryByTestId('quota-host-switcher-btn')).toBeNull();
      expect(screen.queryByTestId('quota-host-single')).toBeNull();
      expect(screen.getByTestId('quota-buckets-agy').textContent).toContain('84%');
      expect(acctUsageStore.selectedQuotaDeviceId).toBe('macpc');
    });
    expect(screen.queryByTestId('quota-host-offline-banner')).toBeNull();
    view.unmount();
  });

  it('7. BF-859: single eligible host (including when peers are offline or lack harnesses) and 0-node standalone omit host bar cleanly without .bf-qp-host-single noise', async () => {
    mockRpcTransport(async (req) => {
      if (req.method === 'acct.quota.get' || req.method === 'acct.quota.probe') {
        return { ok: true, result: makeQuotaResult('macpc', 0.77) };
      }
      return { ok: true, result: {} };
    });

    // 1 online+harness host + 1 offline host + 1 online no-harness host -> omits host switcher & single-host noise
    clusterStore.nodes = [
      makeNode({ deviceId: 'macpc', name: 'macpc', isLocal: true, online: true }),
      makeNode({ deviceId: 'linux-host-01', name: 'linux-host-01', online: false }),
      makeNode({ deviceId: 'barepc', name: 'barepc', online: true, botCap: 'managed_only', harnessCaps: {} }),
    ];
    const singleView = render(QuotaPopover, { open: true });
    expect(screen.queryByTestId('quota-host-single')).toBeNull();
    expect(screen.queryByTestId('quota-host-switcher-btn')).toBeNull();
    expect(screen.queryByTestId('quota-host-list')).toBeNull();
    expect(singleView.container.querySelector('.bf-qp-host-bar')).toBeNull();
    singleView.unmount();

    // 0-node standalone mode
    clusterStore.nodes = [];
    const emptyView = render(QuotaPopover, { open: true });
    expect(screen.queryByTestId('quota-host-single')).toBeNull();
    expect(screen.queryByTestId('quota-host-switcher-btn')).toBeNull();
    expect(emptyView.container.querySelector('.bf-qp-host-bar')).toBeNull();
    emptyView.unmount();
  });

  it('8. interactive switcher and refresh buttons expose aria-label with ZERO native HTML title attribute', async () => {
    mockRpcTransport(async (req) => {
      if (req.method === 'acct.quota.get' || req.method === 'acct.quota.probe') {
        return { ok: true, result: makeQuotaResult('macpc', 0.81) };
      }
      return { ok: true, result: {} };
    });

    const view = render(QuotaPopover, { open: true });
    const switcherBtn = screen.getByTestId('quota-host-switcher-btn');
    const refreshBtn = screen.getByTestId('quota-refresh-btn');

    expect(switcherBtn.getAttribute('aria-label')).toBeTruthy();
    expect(switcherBtn.getAttribute('title')).toBeNull();
    expect(refreshBtn.getAttribute('aria-label')).toBeTruthy();
    expect(refreshBtn.getAttribute('title')).toBeNull();
    view.unmount();
  });

  it('9. filterQuotaEligibleNodes & nodeHasEnabledHarness enforce strict online + harness_ready + enabled-harness contract across all node shapes', () => {
    const nodes: ClusterNode[] = [
      makeNode({ deviceId: 'local-diag', name: 'LocalDiag', isLocal: true, online: true, botCap: 'harness_ready', harnessCaps: {} }),
      makeNode({ deviceId: 'remote-ok-managed-cap', name: 'RemoteManagedOnly', online: true, botCap: 'managed_only', harnessCaps: { codex: { enabled: true } } }),
      makeNode({ deviceId: 'remote-offline', name: 'RemoteOff', online: false, harnessCaps: { agy: { enabled: true } } }),
      makeNode({ deviceId: 'remote-empty-caps', name: 'RemoteEmpty', online: true, botCap: 'harness_ready', harnessCaps: {} }),
      makeNode({ deviceId: 'remote-disabled', name: 'RemoteDis', online: true, harnessCaps: { agy: { enabled: false } } }),
      makeNode({ deviceId: 'mobile-ctrl', name: 'iPad', online: true, roleTier: ROLE_TIER.PORTABLE_CTRL, deviceFormFactor: 'tablet', botCap: 'control_only', harnessCaps: { agy: { enabled: true } } }),
    ];

    // Local harness_ready node with empty harnessCaps falls back to local ready catalogStore.harnessDiag; managed_only is strictly excluded (BF-645)
    expect(nodeHasEnabledHarness(nodes[0]!)).toBe(true);
    const eligible = filterQuotaEligibleNodes(nodes);
    expect(eligible.map((n) => n.deviceId)).toEqual(['local-diag']);

    // If local harnessDiag is also empty and local harnessCaps is empty, local node is excluded too (managed_only stays excluded)
    catalogStore.harnessDiag = {};
    expect(nodeHasEnabledHarness(nodes[0]!)).toBe(false);
    expect(filterQuotaEligibleNodes(nodes).map((n) => n.deviceId)).toEqual([]);
  });

  it('10. [P1-2] initial mount/open with stale dropped/offline selectedQuotaDeviceId unconditionally syncs store to fallback host', async () => {
    mockRpcTransport(async (req) => {
      if (req.method === 'acct.quota.get' || req.method === 'acct.quota.probe') {
        return { ok: true, result: makeQuotaResult('macpc', 0.79) };
      }
      return { ok: true, result: {} };
    });

    // Pre-populate stale offline host ID before QuotaPopover mounts (hadPrevHost === false)
    acctUsageStore.setSelectedQuotaDevice('linux-host-01');
    expect(acctUsageStore.selectedQuotaDeviceId).toBe('linux-host-01');

    const view = render(QuotaPopover, { open: true });
    await waitFor(() => {
      expect(acctUsageStore.selectedQuotaDeviceId).toBe('macpc');
    });
    expect(screen.getByTestId('quota-host-switcher-btn').textContent).toContain('macpc');
    view.unmount();

    // Also clears stale dropped host ID to '' when 0 eligible nodes exist on mount
    clusterStore.nodes = [];
    acctUsageStore.setSelectedQuotaDevice('linux-host-01');
    const emptyView = render(QuotaPopover, { open: true });
    await waitFor(() => {
      expect(acctUsageStore.selectedQuotaDeviceId).toBe('');
    });
    emptyView.unmount();
  });

  it('11. [P1-3] transient offline flag clears explicitly on non-offline recovery even when dataSource is unavailable or buckets are empty, keeping refresh button unlocked', async () => {
    let mode: 'offline' | 'unavailable' | 'empty_buckets' = 'offline';
    mockRpcTransport(async (req) => {
      const p = decodeParams(req.bodyBytes);
      if (req.method === 'acct.quota.get' || req.method === 'acct.quota.probe') {
        const dev = typeof p.target_device_id === 'string' ? p.target_device_id : 'macpc';
        if (dev === 'desktop-win-01') {
          if (mode === 'offline') {
            return {
              ok: true,
              result: {
                device_id: 'desktop-win-01',
                vendor: 'agy',
                offline: true,
                data_source: 'offline',
                error_code: 'DEVICE_OFFLINE',
                buckets: [],
              },
            };
          }
          if (mode === 'unavailable') {
            return {
              ok: true,
              result: {
                device_id: 'desktop-win-01',
                vendor: 'agy',
                valid: false,
                offline: false,
                data_source: 'unavailable',
                buckets: [],
              },
            };
          }
          return {
            ok: true,
            result: {
              device_id: 'desktop-win-01',
              vendor: 'agy',
              valid: true,
              offline: false,
              data_source: 'exact',
              remaining_ratio: 0.75,
              buckets: [],
            },
          };
        }
        return { ok: true, result: makeQuotaResult('macpc', 0.86) };
      }
      return { ok: true, result: {} };
    });

    // 1) Transient offline marks quotaOfflineByDevice['desktop-win-01'] = true
    const offRes = await syncVendorQuotas(['agy'], new Map(), {
      targetDeviceId: 'desktop-win-01',
      isLocalDevice: false,
    });
    expect(offRes.offline).toBe(true);
    expect(acctUsageStore.quotaOfflineByDevice['desktop-win-01']).toBe(true);

    // 2) Recovery with dataSource === 'unavailable' (syncParsedQuotaToDeviceStore skipped) clears sticky offline
    mode = 'unavailable';
    const unavailRes = await syncVendorQuotas(['agy'], new Map(), {
      targetDeviceId: 'desktop-win-01',
      isLocalDevice: false,
    });
    expect(unavailRes.offline).toBe(false);
    expect(acctUsageStore.quotaOfflineByDevice['desktop-win-01']).toBe(false);

    // 3) Re-trigger offline, then recover with valid response having empty buckets (early return in syncParsedQuotaToDeviceStore)
    mode = 'offline';
    await syncVendorQuotas(['agy'], new Map(), {
      targetDeviceId: 'desktop-win-01',
      isLocalDevice: false,
    });
    expect(acctUsageStore.quotaOfflineByDevice['desktop-win-01']).toBe(true);

    mode = 'empty_buckets';
    const emptyBucketsRes = await syncVendorQuotas(['agy'], new Map(), {
      targetDeviceId: 'desktop-win-01',
      isLocalDevice: false,
    });
    expect(emptyBucketsRes.offline).toBe(false);
    expect(acctUsageStore.quotaOfflineByDevice['desktop-win-01']).toBe(false);

    // 4) QuotaPopover for desktop-win-01 sees offline=false and keeps quota-refresh-btn enabled
    acctUsageStore.setSelectedQuotaDevice('desktop-win-01');
    const view = render(QuotaPopover, { open: true });
    await waitFor(() => {
      expect(screen.queryByTestId('quota-host-offline-banner')).toBeNull();
      expect((screen.getByTestId('quota-refresh-btn') as HTMLButtonElement).disabled).toBe(false);
    });
    view.unmount();
  });

  it('12. [#32749] transient RPC offline on online node keeps quota-refresh-btn clickable; direct click and close/reopen both emit RPC and clear offline banner without switching host', async () => {
    let desktopWinOfflineRpc = false;
    let desktopWinRpcCount = 0;
    mockRpcTransport(async (req) => {
      const p = decodeParams(req.bodyBytes);
      if (req.method === 'acct.quota.get' || req.method === 'acct.quota.probe') {
        if (p.target_device_id === 'desktop-win-01') {
          desktopWinRpcCount += 1;
          if (desktopWinOfflineRpc) {
            return {
              ok: true,
              result: {
                device_id: 'desktop-win-01',
                vendor: 'agy',
                offline: true,
                data_source: 'offline',
                error_code: 'DEVICE_OFFLINE',
                buckets: [],
              },
            };
          }
          return { ok: true, result: makeQuotaResult('desktop-win-01', 0.73) };
        }
        return { ok: true, result: makeQuotaResult('macpc', 0.89) };
      }
      return { ok: true, result: {} };
    });

    // Start directly on online desktop-win-01
    acctUsageStore.setSelectedQuotaDevice('desktop-win-01');
    const view = render(QuotaPopover, { open: true });
    await waitFor(() => expect(screen.getByTestId('quota-buckets-agy').textContent).toContain('73%'));

    // 1) Trigger transient RPC offline while desktop-win-01 stays online in clusterStore
    desktopWinOfflineRpc = true;
    await fireEvent.click(screen.getByTestId('quota-refresh-btn'));
    await waitFor(() => {
      expect(screen.getByTestId('quota-host-offline-banner').textContent).toContain('离线');
      expect((screen.getByTestId('quota-refresh-btn') as HTMLButtonElement).disabled).toBe(false);
    });
    expect(acctUsageStore.quotaOfflineByDevice['desktop-win-01']).toBe(true);

    // 2) Recover via direct click on quota-refresh-btn without switching host
    desktopWinOfflineRpc = false;
    const countBeforeClick = desktopWinRpcCount;
    await fireEvent.click(screen.getByTestId('quota-refresh-btn'));
    await waitFor(() => {
      expect(desktopWinRpcCount).toBeGreaterThan(countBeforeClick);
      expect(screen.queryByTestId('quota-host-offline-banner')).toBeNull();
      expect(acctUsageStore.quotaOfflineByDevice['desktop-win-01']).toBe(false);
      expect((screen.getByTestId('quota-refresh-btn') as HTMLButtonElement).disabled).toBe(false);
    });

    // 3) Re-trigger transient RPC offline, close & reopen QuotaPopover without switching host -> auto-retries RPC and clears flag
    desktopWinOfflineRpc = true;
    await fireEvent.click(screen.getByTestId('quota-refresh-btn'));
    await waitFor(() => {
      expect(screen.getByTestId('quota-host-offline-banner').textContent).toContain('离线');
      expect((screen.getByTestId('quota-refresh-btn') as HTMLButtonElement).disabled).toBe(false);
    });
    expect(acctUsageStore.quotaOfflineByDevice['desktop-win-01']).toBe(true);

    desktopWinOfflineRpc = false;
    const countBeforeReopen = desktopWinRpcCount;
    await view.rerender({ open: false });
    await view.rerender({ open: true });
    await waitFor(() => {
      expect(desktopWinRpcCount).toBeGreaterThan(countBeforeReopen);
      expect(screen.queryByTestId('quota-host-offline-banner')).toBeNull();
      expect(acctUsageStore.quotaOfflineByDevice['desktop-win-01']).toBe(false);
    });
    expect(screen.getByTestId('quota-buckets-agy').textContent).toContain('73%');
    view.unmount();
  });

  it('13. [BF-859] anchors QuotaPopover dynamically from triggerEl on left/right rails instead of hardcoded left: 58px', async () => {
    mockRpcTransport(async (req) => {
      if (req.method === 'acct.quota.get' || req.method === 'acct.quota.probe') {
        return { ok: true, result: makeQuotaResult('macpc', 0.8) };
      }
      return { ok: true, result: {} };
    });

    const rail = document.createElement('nav');
    rail.className = 'bf-rail';
    const btn = document.createElement('button');
    rail.appendChild(btn);
    document.body.appendChild(rail);

    // Left rail shifted by safe-area-inset-left (left: 44, right: 98)
    rail.getBoundingClientRect = () => ({ left: 44, right: 98, top: 0, bottom: 800, width: 54, height: 800, x: 44, y: 0, toJSON: () => ({}) });
    btn.getBoundingClientRect = () => ({ left: 53, right: 89, top: 710, bottom: 746, width: 36, height: 36, x: 53, y: 710, toJSON: () => ({}) });

    const leftView = render(QuotaPopover, { open: true, triggerEl: btn });
    await waitFor(() => {
      const pop = screen.getByTestId('quota-popover') as HTMLElement;
      expect(pop.style.left).toBe('102px');
    });
    leftView.unmount();

    // Right rail at viewport right edge (vw=1024 default in jsdom -> rail left=970)
    const vw = window.innerWidth || 1024;
    rail.getBoundingClientRect = () => ({ left: vw - 54, right: vw, top: 0, bottom: 800, width: 54, height: 800, x: vw - 54, y: 0, toJSON: () => ({}) });
    btn.getBoundingClientRect = () => ({ left: vw - 45, right: vw - 9, top: 710, bottom: 746, width: 36, height: 36, x: vw - 45, y: 710, toJSON: () => ({}) });

    const rightView = render(QuotaPopover, { open: true, triggerEl: btn });
    await waitFor(() => {
      const pop = screen.getByTestId('quota-popover') as HTMLElement;
      expect(pop.style.left).toBe(`${vw - 54 - 268 - 4}px`);
    });
    rightView.unmount();
    rail.remove();
  });
});

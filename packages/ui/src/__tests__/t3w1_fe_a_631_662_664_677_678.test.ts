// @vitest-environment jsdom
import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { ROLE_TIER } from '@botflow/core/protocol';
import { rpcClient } from '../rpc/client';
import { acctUsageStore } from '../bindings/acct_usage.svelte';
import { catalogStore } from '../bindings/catalog.svelte';
import { clusterStore, type ClusterNode } from '../bindings/cluster.svelte';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import QuotaPopover from '../shells/wide/sidebar/QuotaPopover.svelte';
import SidebarBotRow from '../shells/wide/sidebar/SidebarBotRow.svelte';
import { computeQuotaCardDisplay } from '../lib/quota_display_format';
import { clearQuotaSwrCache } from '../lib/quota_fetch_helper';
import UsageVisualCharts from '../components/settings/usage/UsageVisualCharts.svelte';
import { buildDailyChartBars, formatCompactTokens } from '../components/settings/usage/usage_wire';
import BotDevicesTab from '../components/workbench/workbench/BotDevicesTab.svelte';
import DeviceSquareCard from '../components/workbench/workbench/DeviceSquareCard.svelte';

function makeNode(overrides: Partial<ClusterNode> = {}): ClusterNode {
  return {
    deviceId: 'desktop-win-01',
    name: 'desktop-win-01',
    osLabel: 'Windows',
    deviceFormFactor: 'desktop',
    roleTier: ROLE_TIER.WORKSTATION,
    online: true,
    rttMs: 4,
    isLocal: false,
    isPrimary: false,
    remoteControlAllowed: true,
    botCap: 'harness_ready',
    harnessCaps: { agy: { enabled: true } },
    ...overrides,
  };
}

describe('Train-3 W1 FE-S4-A: BF-631 / BF-664-FE / BF-677 / BF-678', () => {
  const prevBfHost = window.bfHost;

  beforeEach(() => {
    clearQuotaSwrCache();
    clusterStore.nodes = [];
    acctUsageStore.providers = [];
    acctUsageStore.quotaByProvider = {};
    acctUsageStore.quotaByDevice = {};
    acctUsageStore.quotaOfflineByDevice = {};
    acctUsageStore.setSelectedQuotaDevice('');
    catalogStore.harnessDiag = { agy: { ready: true, status: 'ok' } as never };
    catalogStore.vendors = [{ id: 'agy', name: 'AGY', reserved: false } as never];
    routerStore.selectedBotId = 0;
  });

  afterEach(() => {
    window.bfHost = prevBfHost;
    vi.restoreAllMocks();
  });

  it('BF-631: controlOnly (iPad) replaces 本机 with 当前连接 & 当前连接官方登录 and keeps remote switcher visible', async () => {
    window.bfHost = { hostPlatform: 'ipad_control_only', isControlOnly: true } as never;
    const cardDisplay = computeQuotaCardDisplay(undefined, undefined, 0, true, {
      healthy: true,
      controlOnly: true,
    });
    expect(cardDisplay.metaRight).toBe('当前连接官方登录');
    expect(cardDisplay.metaRight).not.toContain('本机');

    clusterStore.nodes = [
      makeNode({ deviceId: 'desktop-win-01-1', name: 'desktop-win-01', isLocal: true, isPrimary: true }),
      makeNode({ deviceId: 'macpc-1', name: 'MacMini', isLocal: false, isPrimary: false }),
    ];
    vi.spyOn(rpcClient, 'call').mockResolvedValue({ valid: true, remaining_ratio: 0.75, buckets: [] });

    const qp = render(QuotaPopover, { open: true });
    const switcher = screen.getByTestId('quota-host-switcher-btn');
    expect(switcher.textContent).toContain('desktop-win-01');
    expect(switcher.textContent).toContain('当前连接');
    expect(switcher.textContent).not.toContain('本机');
    qp.unmount();

    const sq = render(DeviceSquareCard, {
      node: makeNode({ deviceId: 'desktop-win-01-1', name: '本机', isLocal: true, isPrimary: true }),
      managed: true,
      isCurrent: true,
      onToggleManaged: () => {},
      onConnect: () => {},
    });
    expect(screen.getByTestId('device-connected-chip-desktop-win-01-1').textContent).toBe('当前连接');
    expect(sq.container.textContent).not.toContain('本机');
    expect(screen.getByTestId('device-connect-btn-desktop-win-01-1')).toBeTruthy();
    sq.unmount();

    workspaceStore.bots = [
      { id: 10, projId: 1, name: 'Worker', vendor: 'agy', execDeviceId: 'desktop-win-01-1' } as never,
    ];
    const devTab = render(BotDevicesTab, { botId: 10 });
    expect(screen.getByTestId('bot-devices-tab').getAttribute('data-control-only')).toBe('true');
    expect(screen.getByTestId('device-square-card-macpc-1')).toBeTruthy();
    devTab.unmount();
  });

  it('BF-677: QuotaPopover refreshes cluster nodes on open when <= 1 eligible host is cached', async () => {
    window.bfHost = { hostPlatform: 'electron', isControlOnly: false } as never;
    clusterStore.nodes = [makeNode({ deviceId: 'desktop-win-01-1', name: 'desktop-win-01', isLocal: true })];
    const refreshSpy = vi.spyOn(clusterStore, 'refreshNodes').mockResolvedValue();
    vi.spyOn(rpcClient, 'call').mockResolvedValue({ valid: true, remaining_ratio: 0.8, buckets: [] });

    const qp = render(QuotaPopover, { open: true });
    await waitFor(() => {
      expect(refreshSpy).toHaveBeenCalledTimes(1);
    });
    qp.unmount();
  });

  it('BF-678: SidebarBotRow renders [busySubCount][blue dot] inside right-aligned inline-flex cluster in strict DOM order', () => {
    const view = render(SidebarBotRow, {
      projId: 1,
      bot: {
        id: 26412,
        projId: 1,
        name: '前端架构师',
        vendor: 'agy',
        status: 'IDLE',
      } as never,
      mode: 'lead',
      isDirector: false,
      unread: true,
      busySubCount: 3,
      onSelectBot: () => {},
      onOpenBotMenu: () => {},
    });

    const cluster = screen.getByTestId('sidebar-bot-indicators-26412');
    const children = Array.from(cluster.children);
    expect(children).toHaveLength(2);
    expect(children[0]?.classList.contains('bf-foreman-busy-count')).toBe(true);
    expect(children[0]?.textContent?.trim()).toBe('3');
    expect(children[1]?.classList.contains('bf-unread-dot')).toBe(true);
    view.unmount();
  });

  it('BF-664-FE: UsageVisualCharts bars are clickable/toggleable with header breakdown and Esc reset, reusing formatCompactTokens', async () => {
    expect(formatCompactTokens(12500)).toBe('12.5K');
    const now = new Date(2026, 11, 21, 12, 0, 0);
    const bars = buildDailyChartBars(
      '7d',
      [
        {
          date: '2026-12-20',
          turns: 4,
          inputTokens: 1000,
          outputTokens: 500,
          cacheReadTokens: 2500,
          cacheCreationTokens: 0,
          reasoningTokens: 0,
          costUsd: 0.1234,
        },
        {
          date: '2026-12-21',
          turns: 2,
          inputTokens: 400,
          outputTokens: 200,
          cacheReadTokens: 400,
          cacheCreationTokens: 0,
          reasoningTokens: 0,
          costUsd: 0.05,
        },
      ],
      [],
      now,
    );
    const day20 = bars.find((b) => b.date === '2026-12-20');
    expect(day20?.totalTokens).toBe(4000);
    expect(day20?.inputTokens).toBe(1000);
    expect(day20?.outputTokens).toBe(500);
    expect(day20?.cacheReadTokens).toBe(2500);
    expect(day20?.costUsd).toBeCloseTo(0.1234);

    const todayIso = `${new Date().getFullYear()}-${String(new Date().getMonth() + 1).padStart(2, '0')}-${String(new Date().getDate()).padStart(2, '0')}`;
    const view = render(UsageVisualCharts, {
      range: '7d',
      turns: [],
      byVendor: [],
      dailyBuckets: [
        {
          date: todayIso,
          turns: 3,
          inputTokens: 1200,
          outputTokens: 800,
          cacheReadTokens: 3000,
          cacheCreationTokens: 0,
          reasoningTokens: 0,
          costUsd: 0.25,
        },
      ],
    });

    const summary = screen.getByTestId('usage-trend-summary');
    expect(summary.textContent).toContain('5K tok');
    expect(summary.textContent).toContain('3 轮');

    const barBtn = screen.getByTestId(`usage-bar-${todayIso}`);
    expect(barBtn.getAttribute('aria-pressed')).toBe('false');

    await fireEvent.click(barBtn);
    expect(barBtn.getAttribute('aria-pressed')).toBe('true');
    expect(summary.textContent).toContain(todayIso);
    expect(summary.textContent).toContain('in 1.2K');
    expect(summary.textContent).toContain('out 800');
    expect(summary.textContent).toContain('cache 3K');

    await fireEvent.keyDown(barBtn, { key: 'Escape' });
    expect(barBtn.getAttribute('aria-pressed')).toBe('false');
    expect(summary.textContent).not.toContain(todayIso);

    await fireEvent.click(barBtn);
    expect(barBtn.getAttribute('aria-pressed')).toBe('true');
    await fireEvent.click(barBtn);
    expect(barBtn.getAttribute('aria-pressed')).toBe('false');
    view.unmount();
  });
});

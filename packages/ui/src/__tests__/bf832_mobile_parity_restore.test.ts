import fs from 'node:fs';
import path from 'node:path';
import { tick } from 'svelte';
import { describe, expect, it, vi } from 'vitest';
import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { accountStore } from '../bindings/account.svelte';
import { acctUsageStore } from '../bindings/acct_usage.svelte';
import { normalizeProvider } from '../bindings/acct_usage_helpers';
import { catalogStore } from '../bindings/catalog.svelte';
import { clusterStore, normalizeClusterNode } from '../bindings/cluster.svelte';
import { connStore } from '../bindings/conn.svelte';
import { remoteDeskStore } from '../bindings/remote_desk.svelte';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot, normalizeProject } from '../bindings/workspace_normalizers';
import * as qh from '../lib/quota_fetch_helper';
import CompactDeviceDetailSheet from '../shells/compact/CompactDeviceDetailSheet.svelte';
import CompactLeftDrawer from '../shells/compact/CompactLeftDrawer.svelte';
import CompactShell from '../shells/compact/CompactShell.svelte';
import CompactWorkbenchOverlay from '../shells/compact/CompactWorkbenchOverlay.svelte';
import { mockRpcTransport } from './test_harness';

describe('BF-832: 1:1 f03e761b mobile avatar dropdown, drawer, device sheet & right computer CSS parity', () => {
  it('restores solid scrim tokens, removes dead launchpad CSS, and deduplicates BotSpace files into Library tab', async () => {
    const shellCss = fs.readFileSync(
      path.resolve(__dirname, '../shells/compact/compact_shell.css'),
      'utf8',
    );
    const launchpadCss = fs.readFileSync(
      path.resolve(__dirname, '../components/workbench/workbench/bot_computer_launchpad.css'),
      'utf8',
    );
    expect(shellCss).toContain('--ph-scrim-bg');
    expect(shellCss).toContain('--ph-sheet-scrim-bg');
    expect(shellCss).not.toContain('.ph-mascot-quick-scrim');
    expect(launchpadCss).not.toContain('.bf-cl-dev-card');
    expect(launchpadCss.split('\n').length).toBeLessThanOrEqual(102);

    mockRpcTransport(async (req) => {
      if (req.method === 'tool.file.attach.list') {
        return {
          ok: true,
          result: {
            items: [
              { id: 7, proj_id: 1, bot_id: 10, name: 'spec.pdf', mime_type: 'application/pdf', size_bytes: 1200, file_path: '/tmp/spec.pdf' },
            ],
          },
        };
      }
      return { ok: true, result: { ok: true } };
    });
    workspaceStore.projects = [normalizeProject({ id: 1, name: 'P1', work_dir: '/tmp', manager_bot_id: 10 })];
    workspaceStore.bots = [normalizeBot({ id: 10, proj_id: 1, name: 'AlphaBot', vendor: 'agy', is_manager: true })];
    connStore.status = 'connected';

    const { unmount } = render(CompactWorkbenchOverlay, {
      props: { open: true, botId: 10, projId: 1, onClose: vi.fn() },
    });
    expect(screen.getByTestId('phone-bot-space-overlay')).toBeTruthy();
    expect(screen.getByTestId('workbench-pane').classList.contains('is-portrait')).toBe(true);
    expect(screen.queryByTestId('bot-library-tab')).toBeNull();
    await fireEvent.click(screen.getByTestId('wb-pill-library'));
    await waitFor(() => expect(screen.getByTestId('bot-library-tab').textContent).toContain('spec.pdf'));
    unmount();
    mockRpcTransport(null);
  });

  it('BF-933: retapping center mascot on master opens primary Bot chat directly (0 mascot quick card / 0 voice sheet)', async () => {
    workspaceStore.projects = [normalizeProject({ id: 1, name: '主项目', work_dir: '/tmp', manager_bot_id: 10 })];
    workspaceStore.bots = [normalizeBot({ id: 10, proj_id: 1, name: '大管家', vendor: 'agy', is_manager: true, dm_conv_id: 910 })];
    routerStore.projId = 1;
    routerStore.convId = 0;
    routerStore.activePane = 'home';
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.conv.create') {
        return { ok: true, result: { conv: { id: 910, proj_id: 1, title: '大管家', kind: 'dm_human' } } };
      }
      return { ok: true, result: { items: [], messages: [] } };
    });

    const { unmount } = render(CompactShell, { props: { initialTab: 'master' } });
    const masterBtn = screen.getByTestId('phone-nav-master');
    await fireEvent.pointerDown(masterBtn, { clientX: 100, clientY: 100 });
    await fireEvent.pointerUp(masterBtn, { clientX: 100, clientY: 100 });
    await waitFor(() => expect(routerStore.activePane).toBe('chat'));
    expect(routerStore.convId).toBe(910);
    expect(screen.queryByTestId('phone-mascot-quick-card')).toBeNull();
    expect(screen.queryByTestId('phone-voice-command-sheet')).toBeNull();
    unmount();
    mockRpcTransport(null);
  });

  it('resets CompactLeftDrawer quota accordion on close, removes hardcoded mdz fallback, and wires AccountLoginModal button', async () => {
    accountStore.accountName = '';
    accountStore.enrolled = false;
    routerStore.accountLoginOpen = false;
    const onClose = vi.fn();
    const view = render(CompactLeftDrawer, {
      props: { open: true, initialQuotaExpanded: false, onClose, onOpenSubpage: vi.fn(), onOpenPair: vi.fn() },
    });
    expect(screen.getByTestId('phone-drawer-account-btn').textContent).not.toContain('mdz');
    expect(screen.getByTestId('phone-drawer-account-btn').textContent).toContain('未登录');

    await fireEvent.click(screen.getByTestId('phone-drawer-quota-toggle'));
    await tick();
    expect(screen.getByTestId('phone-drawer-quota-expanded')).toBeTruthy();

    await view.rerender({ open: false, initialQuotaExpanded: false, onClose, onOpenSubpage: vi.fn(), onOpenPair: vi.fn() });
    await tick();
    await view.rerender({ open: true, initialQuotaExpanded: false, onClose, onOpenSubpage: vi.fn(), onOpenPair: vi.fn() });
    await tick();
    expect(screen.queryByTestId('phone-drawer-quota-expanded')).toBeNull();

    expect(screen.queryByTestId('phone-drawer-account-login-btn')).toBeNull();
    await fireEvent.click(screen.getByTestId('phone-drawer-account-btn'));
    await tick();
    expect(routerStore.accountLoginOpen).toBe(true);
    routerStore.accountLoginOpen = false;
    view.unmount();
  });

  it('resets probedAllowed in CompactDeviceDetailSheet when node goes offline or clears', async () => {
    const probeSpy = vi.spyOn(remoteDeskStore, 'refreshHostCapability').mockResolvedValue(false);
    clusterStore.status.primaryDeviceId = 'dev-a';
    const onlineNode = normalizeClusterNode(
      {
        device_id: 'dev-a', device_name: 'HostA', os: 'macOS',
        online: true, is_local: false, is_primary: true, rtt_ms: 8, allow_desktop_takeover: true,
      },
      'dev-mobile',
      'dev-a',
    );
    const offlineNode = { ...onlineNode, online: false };

    const view = render(CompactDeviceDetailSheet, {
      props: { node: onlineNode, onClose: vi.fn(), onOpenRemoteDesk: vi.fn(), onRequestSetPrimary: vi.fn() },
    });
    await waitFor(() => expect(probeSpy).toHaveBeenCalledWith('dev-a'));
    await tick();
    expect((screen.getByTestId('phone-device-detail-remote-btn') as HTMLButtonElement).disabled).toBe(true);

    probeSpy.mockResolvedValue(true);
    await view.rerender({ node: offlineNode, onClose: vi.fn(), onOpenRemoteDesk: vi.fn(), onRequestSetPrimary: vi.fn() });
    await tick();
    await view.rerender({ node: onlineNode, onClose: vi.fn(), onOpenRemoteDesk: vi.fn(), onRequestSetPrimary: vi.fn() });
    await waitFor(() => expect((screen.getByTestId('phone-device-detail-remote-btn') as HTMLButtonElement).disabled).toBe(false));
    probeSpy.mockRestore();
    view.unmount();
  });

  it('S5A-MOB-01: CompactLeftDrawer auto-refreshes quota at most once per openEpoch when totalQuotaWindows===0 (no infinite loop) and keeps manual Refresh working', async () => {
    qh.clearQuotaSwrCache();
    acctUsageStore.providers = [normalizeProvider({ id: 1, vendor: 'agy', name: 'Agy' })];
    acctUsageStore.quotaByProvider = {};
    acctUsageStore.quotaByDevice = {};
    acctUsageStore.setSelectedQuotaDevice('');
    clusterStore.nodes = [];
    catalogStore.harnessDiag = {};

    const rpcCalls: Array<{ method: string; force: unknown }> = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'acct.quota.get' || req.method === 'acct.quota.probe') {
        const raw = new TextDecoder().decode(req.bodyBytes || new Uint8Array());
        const parsed = raw ? (JSON.parse(raw) as { params?: { force?: unknown }; force?: unknown }) : {};
        rpcCalls.push({ method: req.method, force: parsed.params?.force ?? parsed.force });
        return {
          ok: true,
          result: { vendor: 'agy', valid: false, data_source: 'unavailable', buckets: [] },
        };
      }
      return { ok: true, result: { turns: [] } };
    });

    const syncSpy = vi.spyOn(qh, 'syncVendorQuotas');
    const view = render(CompactLeftDrawer, {
      props: { open: true, initialQuotaExpanded: true, onClose: vi.fn(), onOpenSubpage: vi.fn(), onOpenPair: vi.fn() },
    });

    try {
      for (let i = 0; i < 8; i += 1) await tick();
      await new Promise((r) => setTimeout(r, 35));
      expect(syncSpy).toHaveBeenCalledTimes(1);
      expect(syncSpy.mock.calls[0]?.[2]?.force).toBe(false);
      const vendorCount = syncSpy.mock.calls[0]?.[0]?.length ?? 0;
      expect(vendorCount).toBeGreaterThanOrEqual(1);
      expect(rpcCalls.filter((c) => c.method === 'acct.quota.get')).toHaveLength(vendorCount);
      expect(rpcCalls.filter((c) => c.method === 'acct.quota.probe')).toHaveLength(0);

      // Manual Refresh button triggers one force=true probe per channel
      const refreshBtn = screen.getByRole('button', { name: '刷新额度' });
      await fireEvent.click(refreshBtn);
      await waitFor(() => expect(syncSpy).toHaveBeenCalledTimes(2));
      for (let i = 0; i < 4; i += 1) await tick();
      await new Promise((r) => setTimeout(r, 20));
      expect(syncSpy).toHaveBeenCalledTimes(2);
      expect(syncSpy.mock.calls[1]?.[2]?.force).toBe(true);
      expect(rpcCalls.filter((c) => c.method === 'acct.quota.probe' && c.force === true)).toHaveLength(vendorCount);
    } finally {
      syncSpy.mockRestore();
      mockRpcTransport(null);
      qh.clearQuotaSwrCache();
      view.unmount();
    }
  });

  it('Item 4: CompactLeftDrawer plays bidirectional is-closing retract & unmounts after 240ms, refines 0.42/0.22 scrim, adds sheet/subpage motion, and enforces 0 blur', async () => {
    vi.useFakeTimers();
    const tokensCss = fs.readFileSync(path.resolve(__dirname, '../styles/tokens.css'), 'utf8');
    const drawerCss = fs.readFileSync(path.resolve(__dirname, '../shells/compact/compact_drawer.css'), 'utf8');
    const shellCss = fs.readFileSync(path.resolve(__dirname, '../shells/compact/compact_shell.css'), 'utf8');
    const subpageSvelte = fs.readFileSync(path.resolve(__dirname, '../shells/compact/CompactSubpageSheet.svelte'), 'utf8');

    expect(tokensCss).toContain('--ph-scrim-bg: rgba(0, 0, 0, 0.42);');
    expect(tokensCss).toContain('--ph-scrim-bg: rgba(0, 0, 0, 0.22);');
    expect(drawerCss).toContain('box-shadow: var(--ph-shadow-dock);');
    expect(drawerCss).toContain('ph-drawer-in 260ms cubic-bezier(0.22, 1, 0.36, 1)');
    expect(drawerCss).toContain('ph-drawer-out 220ms cubic-bezier(0.4, 0, 0.2, 1)');
    expect(drawerCss).toContain('prefers-reduced-motion');
    expect(shellCss).toContain('ph-scrim-in');
    expect(shellCss).toContain('ph-scrim-out');
    expect(shellCss).toContain('ph-sheet-up 260ms cubic-bezier(0.22, 1, 0.36, 1)');
    expect(shellCss).toContain('prefers-reduced-motion');
    expect(subpageSvelte).toContain('ph-subpage-in 220ms');
    expect(subpageSvelte).toContain('prefers-reduced-motion');
    expect(drawerCss).not.toMatch(/backdrop-filter\s*:/i);
    expect(shellCss).not.toMatch(/backdrop-filter\s*:/i);
    expect(subpageSvelte).not.toMatch(/backdrop-filter\s*:/i);

    const view = render(CompactLeftDrawer, {
      props: { open: true, initialQuotaExpanded: false, onClose: vi.fn(), onOpenSubpage: vi.fn(), onOpenPair: vi.fn() },
    });
    await tick();
    await Promise.resolve();
    await tick();
    expect(screen.getByTestId('phone-left-drawer')).toBeTruthy();
    expect(screen.getByTestId('phone-drawer-scrim')).toBeTruthy();

    await view.rerender({ open: false, initialQuotaExpanded: false, onClose: vi.fn(), onOpenSubpage: vi.fn(), onOpenPair: vi.fn() });
    await tick();
    expect(screen.queryByTestId('phone-left-drawer')).toBeNull();
    expect(screen.queryByTestId('phone-drawer-scrim')).toBeNull();
    expect(view.container.querySelector('.ph-drawer.is-closing')).toBeTruthy();
    expect(view.container.querySelector('.ph-scrim.is-closing')).toBeTruthy();

    vi.advanceTimersByTime(250);
    await tick();
    expect(view.container.querySelector('.ph-drawer')).toBeNull();
    expect(view.container.querySelector('.ph-scrim')).toBeNull();

    view.unmount();
    vi.useRealTimers();
  });
});

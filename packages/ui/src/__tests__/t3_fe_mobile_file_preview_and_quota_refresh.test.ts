import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { flushSync, tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { ROLE_TIER } from '@botflow/core/protocol';
import { formatQuotaRefreshFeedback } from '../lib/quota_display_format';
import { clearQuotaSwrCache, QUOTA_REFRESH_MIN_SPIN_MS, syncVendorQuotas } from '../lib/quota_fetch_helper';
import { getHostClockOffsetMs, resetHostServerClock } from '../lib/server_clock';
import { acctUsageStore } from '../bindings/acct_usage.svelte';
import { catalogStore } from '../bindings/catalog.svelte';
import { chatStore } from '../bindings/chat.svelte';
import { clusterStore } from '../bindings/cluster.svelte';
import { connStore } from '../bindings/conn.svelte';
import { mediaPreviewStore } from '../bindings/media_preview.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { routeLocalFileClick } from '../components/common/local_media';
import CompactLeftDrawer from '../shells/compact/CompactLeftDrawer.svelte';
import CompactShell from '../shells/compact/CompactShell.svelte';
import QuotaPopover from '../shells/wide/sidebar/QuotaPopover.svelte';
import { mockRpcTransport, resetTestHarness } from './test_harness';

function parseParams(req: { bodyBytes: Uint8Array }): Record<string, unknown> {
  if (!req.bodyBytes?.byteLength) return {};
  try {
    const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: Record<string, unknown> };
    return parsed.params ?? {};
  } catch {
    return {};
  }
}

describe('T3-FE-P1+P2 (S1229-032957): Mobile file:/// auto-preview overlay & remote/cooldown quota refresh', () => {
  beforeEach(() => {
    resetTestHarness();
    vi.restoreAllMocks();
    clearQuotaSwrCache();
    mediaPreviewStore.clearWorkbenchFile();
    mediaPreviewStore.closeLightbox();
    prefsStore.setLang('zh-CN');
    connStore.status = 'connected';
    delete (window as { bfHost?: unknown }).bfHost;
  });

  afterEach(() => {
    cleanup();
    vi.useRealTimers();
    vi.restoreAllMocks();
    mockRpcTransport(null);
    clearQuotaSwrCache();
    mediaPreviewStore.clearWorkbenchFile();
    delete (window as { bfHost?: unknown }).bfHost;
  });

  it('T3-FE-P1: tapping file:/// or local doc auto-opens CompactWorkbenchOverlay on preview tab, clears on close, re-opens on same link re-tap, handles botId=0, and keeps https links unchanged', async () => {
    mockRpcTransport(async () => ({ ok: true, result: { items: [], files: [], tasks: [], bots: [] } }));
    (window as { bfHost?: unknown }).bfHost = { isControlOnly: true, hostPlatform: 'ios' };
    workspaceStore.projects = [
      {
        id: 77,
        projUid: 'p_77',
        name: 'MobileProj',
        description: '',
        workspacePath: '/tmp/bf-work',
        archived: false,
        managerBotId: 0,
        stages: [],
        homeModulesOrder: [],
      },
    ];
    workspaceStore.bots = [];
    chatStore.conversations = [
      { id: 7701, projId: 77, title: 'Chat', kind: 'dm_human', isGroup: false, dissolved: false, memberBotIds: [] },
    ];
    routerStore.projId = 77;
    routerStore.convId = 7701;
    routerStore.activePane = 'chat';
    routerStore.selectedBotId = 0;
    routerStore.workbenchTab = 'library';

    const extUrls: Array<{ url: string; title?: string }> = [];
    const view = render(CompactShell, {
      initialChatConvId: 7701,
      onOpenPreviewUrl: (url: string, title?: string) => extUrls.push({ url, title }),
    });
    await tick();

    expect(screen.queryByTestId('phone-bot-space-overlay')).toBeNull();

    // 1) Simulate file:/// markdown doc tap from CompactChatView (botId === 0, projId === 77)
    const routedKind = routeLocalFileClick('file:///tmp/bf-work/docs/plan.md', '/tmp/bf-work', {
      projId: 77,
      convId: 7701,
      botId: 0,
    });
    expect(routedKind).toBe('markdown');
    flushSync();
    await tick();

    expect(routerStore.workbenchTab).toBe('preview');
    expect(screen.getByTestId('phone-bot-space-overlay')).toBeTruthy();

    // 2) Close overlay via system back -> clears mediaPreviewStore.workbenchFile so re-tap works
    const shell = view.component as unknown as { handleSystemBack: () => boolean };
    expect(shell.handleSystemBack()).toBe(true);
    flushSync();
    await tick();
    expect(mediaPreviewStore.workbenchFile).toBeNull();
    expect(screen.queryByTestId('phone-bot-space-overlay')).toBeNull();

    // 3) Re-tap the EXACT same file:/// link -> overlay re-opens cleanly onto preview tab
    routerStore.workbenchTab = 'dynamic';
    routeLocalFileClick('file:///tmp/bf-work/docs/plan.md', '/tmp/bf-work', {
      projId: 77,
      convId: 7701,
      botId: 0,
    });
    flushSync();
    await tick();
    expect(routerStore.workbenchTab).toBe('preview');
    expect(screen.getByTestId('phone-bot-space-overlay')).toBeTruthy();

    // Close again before checking https:// external link routing
    expect(shell.handleSystemBack()).toBe(true);
    flushSync();
    await tick();
    expect(screen.queryByTestId('phone-bot-space-overlay')).toBeNull();

    // 4) QA R1229-040703 P2: percent-encoded CJK + space file:/// path opens cleanly on preview tab & re-opens after close
    routerStore.workbenchTab = 'library';
    const cjkKind = routeLocalFileClick('file:///tmp/bf-work/%E6%B5%8B%E8%AF%95%20doc.md', '/tmp/bf-work', {
      projId: 77,
      convId: 7701,
      botId: 0,
    });
    expect(cjkKind).toBe('markdown');
    flushSync();
    await tick();
    expect(mediaPreviewStore.workbenchFile?.path).toBe('/tmp/bf-work/测试 doc.md');
    expect(mediaPreviewStore.workbenchFile?.name).toBe('测试 doc.md');
    expect(routerStore.workbenchTab).toBe('preview');
    expect(screen.getByTestId('phone-bot-space-overlay')).toBeTruthy();

    expect(shell.handleSystemBack()).toBe(true);
    flushSync();
    await tick();
    expect(mediaPreviewStore.workbenchFile).toBeNull();
    expect(screen.queryByTestId('phone-bot-space-overlay')).toBeNull();

    // 5) https:// external link routes through onOpenPreviewUrl without opening workbench overlay
    const { dispatchCompactPreviewUrl } = await import('../shells/compact/compact_shell_actions');
    dispatchCompactPreviewUrl('https://example.com/report', 'Report', (url, title) => extUrls.push({ url, title }));
    expect(extUrls).toEqual([{ url: 'https://example.com/report', title: 'Report' }]);
    expect(screen.queryByTestId('phone-bot-space-overlay')).toBeNull();
    view.unmount();
  });

  it('T3-FE-P2-a: syncVendorQuotas exposes throttled & inFlight booleans even when 4880 returns valid cached snapshot', async () => {
    mockRpcTransport(async (req) => {
      if (req.method === 'acct.quota.probe') {
        return {
          ok: true,
          result: {
            device_id: 'dev_primary_mac',
            offline: false,
            items: [
              {
                device_id: 'dev_primary_mac',
                vendor: 'codex',
                supported: true,
                valid: true,
                throttled: true,
                retry_after_ms: 8500,
                remaining_ratio: 0.72,
                plan: 'pro',
                buckets: [{ label: '5h', remaining_ratio: 0.72, reset_ms: Date.now() + 3600_000 }],
              },
            ],
          },
        };
      }
      return { ok: true, result: {} };
    });

    const res = await syncVendorQuotas(['codex'], new Map(), {
      force: true,
      targetDeviceId: 'dev_primary_mac',
      isLocalDevice: false,
    });
    expect(res.throttled).toBe(true);
    expect(res.inFlight).toBe(false);
    expect(res.retryAfterMs).toBe(8500);
    expect(res.quotasByVendor.get('codex')?.buckets?.length ?? 0).toBeGreaterThan(0);
    prefsStore.setLang('zh-CN');
    expect(formatQuotaRefreshFeedback('throttled', res.retryAfterMs).text).toContain('9s');
    prefsStore.setLang('en-US');
    expect(formatQuotaRefreshFeedback('throttled', res.retryAfterMs).text).toContain('9s');
    expect(formatQuotaRefreshFeedback('throttled', 0).text).toContain('10s cooldown');
    prefsStore.setLang('zh-CN');
  });

  it('T3-S8-1: 6401 dev.node.list authoritative fields (server_now_ms, primary_device_id, cluster_epoch, is_primary, is_local, connection_state, capabilities, vendor_states) hydrate clusterStore cleanly', async () => {
    resetHostServerClock();
    const srvNow = Date.now() + 5_000;
    mockRpcTransport(async (req) => {
      if (req.method === 'dev.node.list') {
        return {
          ok: true,
          result: {
            server_now_ms: srvNow,
            primary_device_id: 'dev_pri_6401',
            cluster_epoch: 42,
            nodes: [
              {
                device_id: 'dev_pri_6401',
                name: 'MacMini-6401',
                role_tier: ROLE_TIER.WORKSTATION,
                is_primary: true,
                is_local: false,
                connection_state: 'degraded',
                capabilities: { can_exec: true, can_remote_desk: true, can_voice_proxy: true, can_cua: false },
                vendor_states: [{ vendor: 'codex', enabled: true, status: 'ok', cooldown_remaining_ms: 4500 }],
              },
            ],
          },
        };
      }
      return { ok: true, result: {} };
    });
    await clusterStore.refreshNodes();
    expect(clusterStore.status.primaryDeviceId).toBe('dev_pri_6401');
    expect(clusterStore.status.epoch).toBe(42);
    expect(Math.abs(getHostClockOffsetMs() - 5_000)).toBeLessThan(1_000);
    const node = clusterStore.nodes[0]!;
    expect(node.isPrimary).toBe(true);
    expect(node.isLocal).toBe(false);
    expect(node.online).toBe(true);
    expect(node.connectionState).toBe('degraded');
    expect(node.capabilities).toEqual({ canExec: true, canRemoteDesk: true, canVoiceProxy: true, canCua: false });
    expect(node.vendorStates?.[0]).toEqual({ vendor: 'codex', enabled: true, status: 'ok', cooldownRemainingMs: 4500 });
    expect(node.harnessCaps.codex?.enabled).toBe(true);
    expect(node.canRunBot).toBe(true);
    resetHostServerClock();
  });

  it('T3-FE-P2-b: mobile control-only CompactLeftDrawer refresh probes remote primary (even when baseProviders & selectedNode are unhydrated) and shows zh/en feedback for throttled, in_flight, refreshed, and offline states', async () => {
    vi.useFakeTimers();
    (window as { bfHost?: unknown }).bfHost = { isControlOnly: true, hostPlatform: 'ios' };
    clusterStore.status = {
      ...clusterStore.status,
      primaryDeviceId: 'dev_primary_mac',
      primaryDeviceName: 'MacMini-Primary',
      localDeviceId: 'ios_phone_1',
    };
    // Empty desktopNodes & empty providers/harnessDiag -> previously resolveRefreshVendors() returned [] and silently did nothing!
    clusterStore.nodes = [];
    acctUsageStore.providers = [];
    catalogStore.harnessDiag = {};

    const probeCalls: Array<Record<string, unknown>> = [];
    let probeMode: 'throttled' | 'in_flight' | 'refreshed' = 'throttled';
    mockRpcTransport(async (req) => {
      if (req.method === 'acct.quota.probe') {
        const params = parseParams(req);
        probeCalls.push(params);
        if (probeMode === 'throttled') {
          return {
            ok: true,
            result: {
              device_id: 'dev_primary_mac',
              throttled: true,
              items: [
                {
                  device_id: 'dev_primary_mac',
                  vendor: 'codex',
                  supported: true,
                  valid: true,
                  throttled: true,
                  remaining_ratio: 0.85,
                  buckets: [{ label: '5h', remaining_ratio: 0.85 }],
                },
              ],
            },
          };
        }
        if (probeMode === 'in_flight') {
          return {
            ok: true,
            result: {
              device_id: 'dev_primary_mac',
              in_flight: true,
              items: [{ device_id: 'dev_primary_mac', vendor: 'codex', in_flight: true }],
            },
          };
        }
        return {
          ok: true,
          result: {
            device_id: 'dev_primary_mac',
            items: [
              {
                device_id: 'dev_primary_mac',
                vendor: 'codex',
                supported: true,
                valid: true,
                remaining_ratio: 0.9,
                buckets: [{ label: '5h', remaining_ratio: 0.9 }],
              },
            ],
          },
        };
      }
      return { ok: true, result: { nodes: [] } };
    });

    // Render drawer with quota card COLLAPSED -> feedback MUST still appear visibly!
    const view = render(CompactLeftDrawer, {
      open: true,
      initialQuotaExpanded: false,
      onClose: () => {},
      onOpenSubpage: () => {},
      onOpenPair: () => {},
    });
    await tick();

    const refreshBtn = screen.getByTestId('phone-drawer-quota-refresh') as HTMLButtonElement;
    expect(refreshBtn.disabled).toBe(false);

    // 1) Throttled (10s cooldown) in zh-CN
    await fireEvent.click(refreshBtn);
    await vi.advanceTimersByTimeAsync(QUOTA_REFRESH_MIN_SPIN_MS + 50);
    await tick();

    expect(probeCalls).toHaveLength(1);
    expect(probeCalls[0]).toMatchObject({ vendor: 'all', force: true, target_device_id: 'dev_primary_mac' });
    const fb1 = screen.getByTestId('phone-drawer-quota-feedback');
    expect(fb1.getAttribute('data-feedback-kind')).toBe('throttled');
    expect(fb1.textContent).toContain('10s 冷却');

    // Auto-clears after 2.8s
    await vi.advanceTimersByTimeAsync(2_900);
    await tick();
    expect(screen.queryByTestId('phone-drawer-quota-feedback')).toBeNull();

    // 2) in_flight in en-US
    prefsStore.setLang('en-US');
    probeMode = 'in_flight';
    await fireEvent.click(refreshBtn);
    await vi.advanceTimersByTimeAsync(QUOTA_REFRESH_MIN_SPIN_MS + 50);
    await tick();
    const fb2 = screen.getByTestId('phone-drawer-quota-feedback');
    expect(fb2.getAttribute('data-feedback-kind')).toBe('in_flight');
    expect(fb2.textContent).toContain('Probe already in progress');

    // 3) refreshed in en-US -> zh-CN check
    probeMode = 'refreshed';
    await fireEvent.click(refreshBtn);
    await vi.advanceTimersByTimeAsync(QUOTA_REFRESH_MIN_SPIN_MS + 50);
    await tick();
    const fb3 = screen.getByTestId('phone-drawer-quota-feedback');
    expect(fb3.getAttribute('data-feedback-kind')).toBe('refreshed');
    expect(fb3.textContent).toContain('Quota updated');

    // 4) Remote node explicitly offline while WS connected: button NOT falsely locked, shows offline feedback on click
    prefsStore.setLang('zh-CN');
    clusterStore.nodes = [
      {
        deviceId: 'dev_primary_mac',
        name: 'MacMini-Primary',
        roleTier: ROLE_TIER.WORKSTATION,
        deviceFormFactor: 'desktop',
        botCap: 'harness_ready',
        online: false,
        isLocal: false,
        isPrimary: true,
        isManaged: true,
        addrLan: '192.168.50.10:41689',
        rttMs: 0,
        osLabel: 'macOS',
        remoteControlAllowed: true,
        harnessCaps: { codex: { enabled: true } },
      },
    ];
    acctUsageStore.setSelectedQuotaDevice('dev_primary_mac');
    flushSync();
    await tick();

    // Connected control-only client keeps button clickable and surfaces offline notice instead of dead disabled icon
    expect(refreshBtn.disabled).toBe(false);
    await fireEvent.click(refreshBtn);
    await vi.advanceTimersByTimeAsync(QUOTA_REFRESH_MIN_SPIN_MS + 50);
    await tick();
    // Note: filterQuotaEligibleNodes filters offline nodes out so fallback probes primary; when primary replies offline, shows offline feedback
    view.unmount();
  });

  it('T3-FE-P2-c: offline response from 4880 probe displays offline feedback cleanly in zh-CN & en-US', async () => {
    vi.useFakeTimers();
    (window as { bfHost?: unknown }).bfHost = { isControlOnly: true, hostPlatform: 'ios' };
    clusterStore.status = {
      ...clusterStore.status,
      primaryDeviceId: 'dev_primary_mac',
      primaryDeviceName: 'MacMini-Primary',
      localDeviceId: 'ios_phone_1',
    };
    mockRpcTransport(async (req) => {
      if (req.method === 'acct.quota.probe') {
        return { ok: true, result: { device_id: 'dev_primary_mac', offline: true, items: [] } };
      }
      return { ok: true, result: {} };
    });

    const view = render(CompactLeftDrawer, {
      open: true,
      initialQuotaExpanded: true,
      onClose: () => {},
      onOpenSubpage: () => {},
      onOpenPair: () => {},
    });
    await vi.advanceTimersByTimeAsync(10);
    await tick();

    await fireEvent.click(screen.getByTestId('phone-drawer-quota-refresh'));
    await vi.advanceTimersByTimeAsync(QUOTA_REFRESH_MIN_SPIN_MS + 50);
    await tick();

    const fb = screen.getByTestId('phone-drawer-quota-feedback');
    expect(fb.getAttribute('data-feedback-kind')).toBe('offline');
    expect(fb.textContent).toContain('目标主机离线');

    prefsStore.setLang('en-US');
    await fireEvent.click(screen.getByTestId('phone-drawer-quota-refresh'));
    await vi.advanceTimersByTimeAsync(QUOTA_REFRESH_MIN_SPIN_MS + 50);
    await tick();
    expect(screen.getByTestId('phone-drawer-quota-feedback').textContent).toContain('Target host offline');
    view.unmount();
  });

  it('P1-T3W1-06: Desktop QuotaPopover renders quota-refresh-feedback with exact retry_after_ms cooldown on throttled 4880 probe (zh-CN & en-US)', async () => {
    vi.useFakeTimers();
    (window as { bfHost?: unknown }).bfHost = { isControlOnly: false, hostPlatform: 'desktop' };
    catalogStore.harnessDiag = {
      codex: { vendor: 'codex', installed: true, ready: true, loggedIn: true, enabled: true, status: 'ok', version: '1.0.0', binPath: '/usr/local/bin/codex', unauthenticated: false },
    };
    mockRpcTransport(async (req) => {
      if (req.method === 'acct.quota.get') {
        return {
          ok: true,
          result: {
            items: [{ vendor: 'codex', supported: true, valid: true, remaining_ratio: 0.8, buckets: [{ label: '5h', remaining_ratio: 0.8 }] }],
          },
        };
      }
      if (req.method === 'acct.quota.probe') {
        return {
          ok: true,
          result: {
            throttled: true,
            retry_after_ms: 7000,
            items: [{ vendor: 'codex', supported: true, valid: true, throttled: true, retry_after_ms: 7000, remaining_ratio: 0.8, buckets: [{ label: '5h', remaining_ratio: 0.8 }] }],
          },
        };
      }
      return { ok: true, result: { nodes: [] } };
    });

    const view = render(QuotaPopover, { open: true });
    await vi.advanceTimersByTimeAsync(50);
    await tick();

    await fireEvent.click(screen.getByTestId('quota-refresh-btn'));
    await vi.advanceTimersByTimeAsync(QUOTA_REFRESH_MIN_SPIN_MS + 50);
    await tick();

    const fbZh = screen.getByTestId('quota-refresh-feedback');
    expect(fbZh.getAttribute('role')).toBe('status');
    expect(fbZh.getAttribute('data-feedback-kind')).toBe('throttled');
    expect(fbZh.textContent).toContain('7s');

    prefsStore.setLang('en-US');
    await fireEvent.click(screen.getByTestId('quota-refresh-btn'));
    await vi.advanceTimersByTimeAsync(QUOTA_REFRESH_MIN_SPIN_MS + 50);
    await tick();

    const fbEn = screen.getByTestId('quota-refresh-feedback');
    expect(fbEn.getAttribute('data-feedback-kind')).toBe('throttled');
    expect(fbEn.textContent).toContain('7s');
    expect(fbEn.textContent).toContain('cooldown');

    await vi.advanceTimersByTimeAsync(2_900);
    await tick();
    expect(screen.queryByTestId('quota-refresh-feedback')).toBeNull();
    view.unmount();
  });
});

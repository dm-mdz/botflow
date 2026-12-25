import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, describe, expect, it } from 'vitest';
import { BF_ERRORS, RPC_LINK_IDS } from '../gen/rpc.gen';
import { ROLE_TIER } from '../gen/wire.gen';
import { RpcError, type RpcTransportRequest } from '../rpc/client';
import { clusterStore, mapExecSwitchError, type ClusterNode } from '../stores/cluster.svelte';
import { prefsStore } from '../stores/prefs.svelte';
import { presenceStore } from '../stores/presence.svelte';
import { workspaceStore } from '../stores/workspace.svelte';
import ComposerModelPopover from '../view/chat/ComposerModelPopover.svelte';
import { buildLiveVendorCatalog } from '../view/chat/composer-selection';
import BotDevicesTab from '../view/workbench/BotDevicesTab.svelte';
import { mockRpcTransport } from './test_harness';

function seedNodes(): ClusterNode[] {
  return [
    {
      deviceId: 'dev-mac',
      name: 'MacBook-Pro',
      osLabel: 'macOS',
      deviceFormFactor: 'desktop',
      roleTier: ROLE_TIER.LAPTOP,
      online: true,
      rttMs: 1,
      isLocal: true,
      isPrimary: true,
      remoteControlAllowed: true,
      harnessCaps: { claude: { enabled: true, version: 'v1.2.0', binName: 'claude-agent-acp' } },
    },
    {
      deviceId: 'dev-win-ready',
      name: 'Win11-Workstation',
      osLabel: 'Windows',
      deviceFormFactor: 'desktop',
      roleTier: ROLE_TIER.WORKSTATION,
      online: true,
      rttMs: 3,
      isLocal: false,
      isPrimary: false,
      remoteControlAllowed: true,
      harnessCaps: { claude: { enabled: true, version: 'v1.2.0', binName: 'claude-agent-acp' } },
    },
    {
      deviceId: 'dev-win-no-harness',
      name: 'Office-Win-Mini',
      osLabel: 'Windows',
      deviceFormFactor: 'desktop',
      roleTier: ROLE_TIER.WORKSTATION,
      online: true,
      rttMs: 5,
      isLocal: false,
      isPrimary: false,
      remoteControlAllowed: false,
      harnessCaps: { claude: { enabled: false } },
    },
    {
      deviceId: 'dev-iphone',
      name: 'iPhone-16-Pro',
      osLabel: 'iOS',
      deviceFormFactor: 'phone',
      roleTier: ROLE_TIER.PORTABLE_CTRL,
      online: true,
      rttMs: 12,
      isLocal: false,
      isPrimary: false,
      remoteControlAllowed: false,
      harnessCaps: {},
    },
    {
      deviceId: 'dev-ipad',
      name: 'iPad-Pro',
      osLabel: 'iPadOS',
      deviceFormFactor: 'tablet',
      roleTier: ROLE_TIER.PORTABLE_CTRL,
      online: true,
      rttMs: 10,
      isLocal: false,
      isPrimary: false,
      remoteControlAllowed: false,
      harnessCaps: {},
    },
  ];
}

function seedBot(execDeviceId = 'dev-mac') {
  workspaceStore.bots = [
    {
      id: 101,
      projId: 1,
      groupId: null,
      name: '架构师 Bot',
      role: '架构师',
      vendor: 'claude',
      model: 'claude-sonnet-4-5',
      reasoningTier: 'medium',
      permMode: 'default',
      isManager: false,
      sortOrder: 0,
      hidden: false,
      pinned: false,
      handoffSummary: '',
      execDeviceId,
      bindEpoch: 3,
      extraDirs: [],
    },
  ];
}

describe('BotDevicesTab 2x2 square grid & ComposerModelPopover exec switch (BF-481 / BF-482 / BF-597)', () => {
  afterEach(() => {
    prefsStore.setLang('zh-CN');
    mockRpcTransport(null);
  });
  // BF-482 (03_LLD §2.3 #6):
  // Old expectation: BotDevicesTab rendered two separate upper/lower sections so each desktop node appeared >= 2 times.
  // New expectation: BotDevicesTab merges into a single device-square-grid where each desktop compute node renders once as a square card and phone/tablet control clients are completely hidden.
  it('hides phone/tablet control clients in device-square-grid', () => {
    clusterStore.nodes = seedNodes();
    seedBot('dev-mac');

    render(BotDevicesTab, { botId: 101 });

    expect(screen.getByTestId('device-square-grid')).toBeTruthy();
    expect(screen.queryByText(/iPhone-16-Pro/)).toBeNull();
    expect(screen.queryByText(/iPad-Pro/)).toBeNull();
    expect(screen.getByTestId('device-square-card-dev-mac').textContent).toContain('MacBook-Pro');
    expect(screen.getByTestId('device-square-card-dev-win-no-harness').textContent).toContain('Office-Win-Mini');
  });

  // BF-597 (04_w91_bf597_598_lld.md §1.2):
  // Old expectation: current exec device rendered a disabled checked checkbox device-managed-chk-{id}.
  // New expectation: current running host omits the checkbox completely and displays the '运行主机' badge, while non-current devices retain toggleable checkboxes sending bot.managed_devices.set.
  it('TC-W91-597-01: shows running-host badge without checkbox on current exec device while allowing authorization toggle for other compute nodes', async () => {
    const calls: RpcTransportRequest[] = [];
    mockRpcTransport(async (req) => {
      calls.push(req);
      return { ok: true, result: {} };
    });
    clusterStore.nodes = seedNodes();
    seedBot('dev-mac');

    const view = render(BotDevicesTab, { botId: 101 });

    expect(screen.queryByTestId('device-managed-chk-dev-mac')).toBeNull();
    const currentCard = screen.getByTestId('device-square-card-dev-mac');
    expect(currentCard.getAttribute('data-is-current')).toBe('true');
    expect(currentCard.querySelector('input[type="checkbox"]')).toBeNull();
    expect(screen.getByTestId('device-running-host-badge-dev-mac').textContent?.trim()).toBe('运行主机');
    expect(screen.queryByTestId('device-connect-btn-dev-mac')).toBeNull();

    const otherChk = screen.getByTestId('device-managed-chk-dev-win-no-harness') as HTMLInputElement;
    expect(otherChk.disabled).toBe(false);
    expect(otherChk.checked).toBe(false);

    await fireEvent.click(otherChk);

    await waitFor(() => {
      const managedCall = calls.find((c) => c.linkId === RPC_LINK_IDS['bot.managed_devices.set']);
      expect(managedCall).toBeTruthy();
      expect(clusterStore.isDeviceManagedByBot(101, 'dev-win-no-harness')).toBe(true);
    });
    view.unmount();
  });

  it('TC-W91-597-02/03/04: handles empty execDeviceId standalone host, remote running host with connect button, and en-US badge hygiene', () => {
    // 1) Standalone empty execDeviceId -> local node is current running host (badge, no checkbox, no connect btn, count >= 1)
    clusterStore.nodes = seedNodes();
    clusterStore.managedByBot = {};
    seedBot('');

    const standalone = render(BotDevicesTab, { botId: 101 });
    expect(screen.queryByTestId('device-managed-chk-dev-mac')).toBeNull();
    expect(screen.getByTestId('device-running-host-badge-dev-mac').textContent?.trim()).toBe('运行主机');
    expect(screen.queryByTestId('device-connect-btn-dev-mac')).toBeNull();
    expect(standalone.container.textContent).toContain('已授权 1 台');
    standalone.unmount();

    // 2) Remote running host -> badge without checkbox + keeps remote connect button; local non-running host keeps checkbox + no connect button
    clusterStore.nodes = seedNodes();
    clusterStore.managedByBot = {};
    seedBot('dev-win-ready');

    const remoteHost = render(BotDevicesTab, { botId: 101 });
    expect(screen.queryByTestId('device-managed-chk-dev-win-ready')).toBeNull();
    expect(screen.getByTestId('device-running-host-badge-dev-win-ready').textContent?.trim()).toBe('运行主机');
    const remoteConnectBtn = screen.getByTestId('device-connect-btn-dev-win-ready') as HTMLButtonElement;
    expect(remoteConnectBtn.disabled).toBe(false);
    const localNonCurrentChk = screen.getByTestId('device-managed-chk-dev-mac') as HTMLInputElement;
    expect(localNonCurrentChk.disabled).toBe(false);
    expect(screen.queryByTestId('device-connect-btn-dev-mac')).toBeNull();
    remoteHost.unmount();

    // 3) English locale renders 'Running Host' with zero CJK and zero emoji
    prefsStore.setLang('en-US');
    const enView = render(BotDevicesTab, { botId: 101 });
    const badgeText = screen.getByTestId('device-running-host-badge-dev-win-ready').textContent?.trim() ?? '';
    expect(badgeText).toBe('Running Host');
    expect(badgeText).not.toMatch(/[\u4e00-\u9fff]/);
    expect(badgeText).not.toMatch(/\p{Extended_Pictographic}/u);
    enView.unmount();
  });

  // BF-481 + BF-482 (03_LLD §2.3 #8):
  // Old expectation: BotDevicesTab had an inline '切到此机' button and busy modal.
  // New expectation: Exec device switching moved to ComposerModelPopover bottom accordion (composer-exec-device-toggle), sending 6427 bot.exec_device.switch with mode='wait_idle' when busy.
  it('switches exec device via 6427 from ComposerModelPopover with wait_idle when busy', async () => {
    let sentPayload: Record<string, unknown> | null = null;
    mockRpcTransport(async (req) => {
      if (req.linkId === RPC_LINK_IDS['bot.exec_device.switch']) {
        sentPayload = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as Record<string, unknown>;
        return { ok: true, result: { bind_epoch: 4, exec_device_id: 'dev-win-ready' } };
      }
      return { ok: true, result: {} };
    });

    clusterStore.nodes = seedNodes();
    seedBot('dev-mac');
    presenceStore.ingestTopicBot({
      bot_id: 101,
      presence_seq: 5,
      state: 'STREAMING',
      can_stop: true,
    });

    const catalog = buildLiveVendorCatalog();
    const curVendor = catalog.find((v) => v.id === 'claude') ?? null;
    render(ComposerModelPopover, {
      open: true,
      botId: 101,
      catalog,
      currentVendor: curVendor,
      selectedVendor: 'claude',
      selectedModel: 'claude-sonnet-4-5',
      selectedTier: 'medium',
      onPickModel: () => {},
    });

    await fireEvent.click(screen.getByTestId('composer-exec-device-toggle'));
    await fireEvent.click(screen.getByTestId('composer-exec-device-item-dev-win-ready'));

    await waitFor(() => {
      expect(sentPayload).not.toBeNull();
      const params = (sentPayload as { params: Record<string, unknown> }).params;
      expect(params.target_device_id).toBe('dev-win-ready');
      expect(params.mode).toBe('wait_idle');
      expect(workspaceStore.getBot(101)?.execDeviceId).toBe('dev-win-ready');
      expect(workspaceStore.getBot(101)?.bindEpoch).toBe(4);
    });
  });

  // BF-482 (03_LLD §2.3 #9):
  // Old expectation: BotDevicesTab rendered a standalone exec-offline-banner.
  // New expectation: Offline bound exec device renders inline .is-offline state on its square card with '离线' text and disabled connect button, without auto-failover.
  it('shows offline state on square card without auto-failover when bound exec device is offline', () => {
    const nodes = seedNodes();
    nodes[1] = { ...nodes[1], online: false };
    clusterStore.nodes = nodes;
    seedBot('dev-win-ready');

    render(BotDevicesTab, { botId: 101 });

    // BF-557: Local device omits remote connect button; offline bound remote device stays in grid with disabled connect button.
    expect(screen.queryByTestId('device-connect-btn-dev-mac')).toBeNull();
    const remoteCard = screen.getByTestId('device-square-card-dev-win-ready');
    expect(remoteCard.classList.contains('is-offline')).toBe(true);
    expect(remoteCard.textContent).toContain('离线');
    expect(
      (screen.getByTestId('device-connect-btn-dev-win-ready') as HTMLButtonElement).disabled,
    ).toBe(true);
    expect(workspaceStore.getBot(101)?.execDeviceId).toBe('dev-win-ready');
  });

  it('maps cluster exec switch error codes accurately', () => {
    expect(
      mapExecSwitchError(
        new RpcError('bot.exec_device.switch', {
          code: BF_ERRORS.BF_CLUSTER_E_HARNESS_NOT_ENABLED,
          name: 'BF_CLUSTER_E_HARNESS_NOT_ENABLED',
          message: 'no harness',
        }),
        'claude'
      )
    ).toContain('未安装或未启用 claude AI 引擎');

    expect(
      mapExecSwitchError(
        new RpcError('bot.exec_device.switch', {
          code: BF_ERRORS.BF_CLUSTER_E_DEVICE_OFFLINE,
          name: 'BF_CLUSTER_E_DEVICE_OFFLINE',
          message: 'offline',
        }),
        'claude'
      )
    ).toContain('目标电脑当前离线');

    expect(
      mapExecSwitchError(
        new RpcError('bot.exec_device.switch', {
          code: BF_ERRORS.BF_CLUSTER_E_STALE_EPOCH,
          name: 'BF_CLUSTER_E_STALE_EPOCH',
          message: 'stale',
        }),
        'claude'
      )
    ).toContain('已为你刷新最新状态');

    expect(
      mapExecSwitchError(
        new RpcError('bot.exec_device.switch', {
          code: BF_ERRORS.BF_CLUSTER_E_BOT_BUSY,
          name: 'BF_CLUSTER_E_BOT_BUSY',
          message: 'busy',
        }),
        'claude'
      )
    ).toContain('正在执行轮次');

    expect(
      mapExecSwitchError(
        new RpcError('bot.exec_device.switch', {
          code: BF_ERRORS.BF_CLUSTER_E_NOT_MANAGED,
          name: 'BF_CLUSTER_E_NOT_MANAGED',
          message: 'not managed',
        }),
        'claude'
      )
    ).toContain('纳管可用设备清单');

    expect(
      mapExecSwitchError(
        new RpcError('bot.exec_device.switch', {
          code: -2,
          name: 'DM_INVALID',
          message: 'portable forbidden',
        }),
        'claude'
      )
    ).toContain('手机与平板仅作控制端');
  });

  it('P1-1: automatically fetches cluster nodes & managed devices on mount and renders local compute node with friendly label', async () => {
    const calledMethods: string[] = [];
    mockRpcTransport(async (req) => {
      calledMethods.push(req.method);
      if (req.linkId === RPC_LINK_IDS['dev.cluster.status']) {
        return {
          ok: true,
          result: {
            role: 'PRIMARY',
            cluster_epoch: 1,
            primary_device_id: 'dev_local',
            local_device_id: 'dev_local',
          },
        };
      }
      if (req.linkId === RPC_LINK_IDS['dev.node.list']) {
        return {
          ok: true,
          result: {
            nodes: [
              {
                device_id: 'dev_local',
                name: 'dev_local',
                os: 'desktop',
                device_form_factor: 'desktop',
                role_tier: ROLE_TIER.WORKSTATION,
                online: true,
                rtt_ms: 0,
                bot_cap: 'harness_ready',
                is_exec_device: true,
                is_managed: true,
              },
            ],
          },
        };
      }
      if (req.linkId === RPC_LINK_IDS['bot.managed_devices.list']) {
        return {
          ok: true,
          result: {
            devices: [{ device_id: 'dev_local', scope_mask: 7, enabled: true }],
          },
        };
      }
      return { ok: true, result: {} };
    });

    clusterStore.nodes = [];
    seedBot('dev_local');

    render(BotDevicesTab, { botId: 101 });

    // BF-482 (03_LLD §2.3 #10):
    // Old expectation: checked upper-exec-list & lower-managed-list containers.
    // New expectation: unified device-square-grid + device-square-card-dev_local renders friendly '本机电脑' label and hides raw 'dev_local'.
    await waitFor(() => {
      expect(calledMethods).toContain('dev.node.list');
      expect(calledMethods).toContain('bot.managed_devices.list');
      const grid = screen.getByTestId('device-square-grid');
      const card = screen.getByTestId('device-square-card-dev_local');
      expect(grid.textContent).toContain('本机电脑');
      expect(card.textContent).toContain('本机电脑');
      expect(grid.textContent).not.toContain('dev_local');
    });
  });
});

import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { ROLE_TIER } from '@botflow/core/protocol';
import type { RpcTransportRequest } from '../rpc/client';
import { chatStore } from '../bindings/chat.svelte';
import { clusterStore, normalizeClusterNode, type ClusterNode } from '../bindings/cluster.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { ComposerExecDeviceSection } from '../components/chat';
import CompactChatView from '../shells/compact/CompactChatView.svelte';
import { mockRpcTransport, resetTestHarness } from './test_harness';

function parseWireParams(req: RpcTransportRequest): Record<string, unknown> {
  const raw =
    req.bodyJson ??
    (req.bodyBytes.byteLength > 0 ? new TextDecoder().decode(req.bodyBytes) : '');
  const parsed = raw ? (JSON.parse(raw) as Record<string, unknown>) : {};
  return ((parsed.params ?? parsed) as Record<string, unknown>) ?? {};
}

function makeOnlineNodes(): ClusterNode[] {
  return [
    normalizeClusterNode(
      {
        device_id: 'dev-mac',
        name: 'MacMini',
        os_label: 'macOS',
        online: true,
        is_local: true,
        is_primary: true,
        role_tier: ROLE_TIER.WORKSTATION,
        bot_cap: 'harness_ready',
        vendor_ready: true,
      },
      'dev-mac',
      'dev-mac',
    ),
    normalizeClusterNode(
      {
        device_id: 'dev-win',
        name: 'WinBox',
        os_label: 'Windows',
        online: true,
        is_local: false,
        is_primary: false,
        role_tier: ROLE_TIER.WORKSTATION,
        bot_cap: 'harness_ready',
        vendor_ready: true,
      },
      'dev-mac',
      'dev-mac',
    ),
  ];
}

function seedWorkspace(execDeviceId = 'dev-mac', bindEpoch = 3): void {
  resetTestHarness();
  clusterStore.status = {
    ...clusterStore.status,
    localDeviceId: 'dev-mac',
    primaryDeviceId: 'dev-mac',
    primaryDeviceName: 'MacMini',
  };
  clusterStore.nodes = makeOnlineNodes();
  workspaceStore.projects = [
    {
      id: 1,
      projUid: 'proj-1',
      name: 'Alpha',
      description: '',
      workspacePath: '/tmp/alpha',
      archived: false,
      managerBotId: 101,
      stages: [],
      homeModulesOrder: [],
    },
  ];
  workspaceStore.bots = [
    {
      id: 101,
      botUid: 'bot-uid-101',
      projId: 1,
      groupId: null,
      name: 'ExecBot',
      role: 'dev',
      vendor: 'codex',
      model: 'gpt-5',
      reasoningTier: 'medium',
      permMode: 'default',
      isManager: false,
      orgRole: 'worker',
      dmConvId: 501,
      execDeviceId,
      bindEpoch,
      sortOrder: 0,
      hidden: false,
      pinned: false,
      handoffSummary: '',
      extraDirs: [],
    },
  ];
  chatStore.conversations = [
    {
      id: 501,
      projId: 1,
      title: 'ExecBot',
      kind: 'dm_human',
      isGroup: false,
      memberBotIds: [101],
      unreadCount: 0,
      lastSeq: 0,
      dissolved: false,
    },
  ];
  chatStore.messagesByConv = { 501: [] };
  draftsStore.clear(501);
  presenceStore.byBot = {};
  streamStore.activeBotPhase = {};
}

function setBotBusy(busy: boolean): void {
  presenceStore.ingestTopicBot({
    bot_id: 101,
    presence_seq: busy ? 10 : 11,
    state: busy ? 'STREAMING' : 'IDLE',
    active_conv_id: busy ? 501 : 0,
    can_stop: busy,
  });
}

describe('B1 P0: Wide ComposerExecDeviceSection & CompactChatView 4-option 6427 exec switch wiring', () => {
  beforeEach(() => {
    seedWorkspace('dev-mac', 3);
  });

  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    vi.restoreAllMocks();
  });

  it('Wide ComposerExecDeviceSection: busy shows 4 options, Cancel sends 0 RPC & preserves state, reject/wait_idle/stop_now dispatch exact modes, idle dispatches immediately', async () => {
    const switchCalls: Array<Record<string, unknown>> = [];
    mockRpcTransport(async (req: RpcTransportRequest) => {
      if (req.method === 'bot.exec_device.switch') {
        const params = parseWireParams(req);
        switchCalls.push(params);
        if (params.mode === 'reject' && presenceStore.isBusy(101)) {
          return { ok: false, code: -209001, errorName: 'BOT_BUSY', message: 'Bot busy' };
        }
        if (params.mode === 'wait_idle') {
          const curBot = workspaceStore.getBot(101);
          return {
            ok: true,
            result: {
              ok: true,
              bot_id: 101,
              exec_device_id: curBot?.execDeviceId ?? 'dev-mac',
              bind_epoch: curBot?.bindEpoch ?? 3,
              state: 'pending',
            },
          };
        }
        return {
          ok: true,
          result: {
            ok: true,
            bot_id: 101,
            exec_device_id: String(params.target_device_id),
            bind_epoch: Number(params.expected_bind_epoch ?? 0) + 1,
            state: 'committed',
          },
        };
      }
      return { ok: true, result: { items: [], nodes: [] } };
    });

    setBotBusy(true);
    const nodes = clusterStore.getComputeNodes();
    const view = render(ComposerExecDeviceSection, {
      open: true,
      bot: workspaceStore.getBot(101) ?? null,
      selectedVendor: 'codex',
      controlOnly: false,
      computeNodes: nodes,
      displayDeviceNodes: nodes,
      currentExecDeviceId: 'dev-mac',
      currentExecLabel: 'MacMini',
      canSwitchExecDevice: true,
      loadingDevices: false,
      onRefreshDevices: () => {},
    });

    await fireEvent.click(screen.getByTestId('composer-exec-device-toggle'));
    await fireEvent.click(screen.getByTestId('composer-exec-device-item-dev-win'));

    // Busy confirm bar appears with all 4 options and 0 outbound RPCs
    expect(screen.getByTestId('exec-switch-busy-confirm')).toBeTruthy();
    expect(screen.getByTestId('exec-switch-choice-cancel')).toBeTruthy();
    expect(screen.getByTestId('exec-switch-choice-reject')).toBeTruthy();
    expect(screen.getByTestId('exec-switch-choice-wait-idle')).toBeTruthy();
    expect(screen.getByTestId('exec-switch-choice-stop-now')).toBeTruthy();
    expect(switchCalls.length).toBe(0);

    // 1) Cancel -> 0 outbound RPC, bar closes, binding preserved
    await fireEvent.click(screen.getByTestId('exec-switch-choice-cancel'));
    await waitFor(() => {
      expect(screen.queryByTestId('exec-switch-busy-confirm')).toBeNull();
    });
    expect(switchCalls.length).toBe(0);
    expect(workspaceStore.getBot(101)?.execDeviceId).toBe('dev-mac');
    expect(workspaceStore.getBot(101)?.bindEpoch).toBe(3);

    // 2) reject -> dispatches exact mode='reject'
    await fireEvent.click(screen.getByTestId('composer-exec-device-item-dev-win'));
    await fireEvent.click(screen.getByTestId('exec-switch-choice-reject'));
    await waitFor(() => {
      expect(switchCalls.length).toBe(1);
      expect(screen.getByTestId('composer-exec-device-error')).toBeTruthy();
    });
    expect(switchCalls[0]).toMatchObject({
      bot_id: 101,
      target_device_id: 'dev-win',
      mode: 'reject',
      expected_bind_epoch: 3,
    });
    expect(workspaceStore.getBot(101)?.execDeviceId).toBe('dev-mac');

    // 3) wait_idle -> dispatches exact mode='wait_idle' and shows pending notice
    await fireEvent.click(screen.getByTestId('composer-exec-device-item-dev-win'));
    await fireEvent.click(screen.getByTestId('exec-switch-choice-wait-idle'));
    await waitFor(() => {
      expect(switchCalls.length).toBe(2);
      expect(screen.getByTestId('composer-exec-device-notice')).toBeTruthy();
    });
    expect(switchCalls[1]).toMatchObject({
      bot_id: 101,
      target_device_id: 'dev-win',
      mode: 'wait_idle',
      expected_bind_epoch: 3,
    });

    // 4) stop_now -> dispatches exact mode='stop_now' and updates binding
    await fireEvent.click(screen.getByTestId('composer-exec-device-item-dev-win'));
    await fireEvent.click(screen.getByTestId('exec-switch-choice-stop-now'));
    await waitFor(() => {
      expect(switchCalls.length).toBe(3);
      expect(workspaceStore.getBot(101)?.execDeviceId).toBe('dev-win');
      expect(workspaceStore.getBot(101)?.bindEpoch).toBe(4);
    });
    expect(switchCalls[2]).toMatchObject({
      bot_id: 101,
      target_device_id: 'dev-win',
      mode: 'stop_now',
      expected_bind_epoch: 3,
    });

    // 5) Idle -> immediate dispatch (no busy confirm bar)
    setBotBusy(false);
    await view.rerender({
      open: true,
      bot: workspaceStore.getBot(101) ?? null,
      selectedVendor: 'codex',
      controlOnly: false,
      computeNodes: nodes,
      displayDeviceNodes: nodes,
      currentExecDeviceId: 'dev-win',
      currentExecLabel: 'WinBox',
      canSwitchExecDevice: true,
      loadingDevices: false,
      onRefreshDevices: () => {},
    });
    await fireEvent.click(screen.getByTestId('composer-exec-device-item-dev-mac'));
    await waitFor(() => {
      expect(switchCalls.length).toBe(4);
      expect(workspaceStore.getBot(101)?.execDeviceId).toBe('dev-mac');
      expect(workspaceStore.getBot(101)?.bindEpoch).toBe(5);
    });
    expect(screen.queryByTestId('exec-switch-busy-confirm')).toBeNull();
    expect(switchCalls[3]).toMatchObject({
      bot_id: 101,
      target_device_id: 'dev-mac',
      mode: 'reject',
      expected_bind_epoch: 4,
    });
  });

  it('Mounted CompactChatView: clicking host pill toggles shared ComposerExecDeviceSection with full 4-option busy & immediate idle 6427 flow', async () => {
    const switchCalls: Array<Record<string, unknown>> = [];
    mockRpcTransport(async (req: RpcTransportRequest) => {
      if (req.method === 'chat.msg.history') {
        return { ok: true, result: { items: [], has_more: false } };
      }
      if (req.method === 'bot.exec_device.switch') {
        const params = parseWireParams(req);
        switchCalls.push(params);
        if (params.mode === 'wait_idle') {
          const curBot = workspaceStore.getBot(101);
          return {
            ok: true,
            result: {
              ok: true,
              bot_id: 101,
              exec_device_id: curBot?.execDeviceId ?? 'dev-mac',
              bind_epoch: curBot?.bindEpoch ?? 3,
              state: 'pending',
            },
          };
        }
        return {
          ok: true,
          result: {
            ok: true,
            bot_id: 101,
            exec_device_id: String(params.target_device_id),
            bind_epoch: Number(params.expected_bind_epoch ?? 0) + 1,
            state: 'committed',
          },
        };
      }
      return { ok: true, result: { items: [], nodes: [] } };
    });

    setBotBusy(true);
    render(CompactChatView, {
      convId: 501,
      projId: 1,
      botId: 101,
      onBack: () => {},
      onOpenBotSpace: () => {},
      onOpenPreviewUrl: () => {},
      onOpenVoiceSheet: () => {},
    });

    // BF-1086: Duplicate header host pill removed; open shared ComposerExecDeviceSection inside bottom model popover
    expect(screen.queryByTestId('phone-chat-host-pill')).toBeNull();
    await fireEvent.click(screen.getByTestId('phone-composer-model-pill'));
    expect(screen.getByTestId('phone-composer-model-popover')).toBeTruthy();
    expect(screen.getByTestId('composer-exec-device-section')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('composer-exec-device-toggle'));
    expect(screen.getByTestId('composer-exec-device-list')).toBeTruthy();

    // Busy: clicking target opens 4-option confirm bar with 0 outbound RPC
    await fireEvent.click(screen.getByTestId('composer-exec-device-item-dev-win'));
    expect(screen.getByTestId('exec-switch-busy-confirm')).toBeTruthy();
    expect(switchCalls.length).toBe(0);

    // Cancel -> 0 RPC, state preserved
    await fireEvent.click(screen.getByTestId('exec-switch-choice-cancel'));
    await waitFor(() => {
      expect(screen.queryByTestId('exec-switch-busy-confirm')).toBeNull();
    });
    expect(switchCalls.length).toBe(0);
    expect(workspaceStore.getBot(101)?.execDeviceId).toBe('dev-mac');

    // reject -> dispatches exact mode='reject'
    await fireEvent.click(screen.getByTestId('composer-exec-device-item-dev-win'));
    await fireEvent.click(screen.getByTestId('exec-switch-choice-reject'));
    await waitFor(() => {
      expect(switchCalls.length).toBe(1);
      expect(workspaceStore.getBot(101)?.execDeviceId).toBe('dev-win');
      expect(workspaceStore.getBot(101)?.bindEpoch).toBe(4);
    });
    expect(switchCalls[0]).toMatchObject({
      bot_id: 101,
      target_device_id: 'dev-win',
      mode: 'reject',
      expected_bind_epoch: 3,
    });

    // Reopen model popover exec-device list and test wait_idle
    if (!screen.queryByTestId('composer-exec-device-item-dev-mac')) {
      if (!screen.queryByTestId('phone-composer-model-popover')) {
        await fireEvent.click(screen.getByTestId('phone-composer-model-pill'));
      }
      if (!screen.queryByTestId('composer-exec-device-list')) {
        await fireEvent.click(screen.getByTestId('composer-exec-device-toggle'));
      }
    }
    await fireEvent.click(screen.getByTestId('composer-exec-device-item-dev-mac'));
    await fireEvent.click(screen.getByTestId('exec-switch-choice-wait-idle'));
    await waitFor(() => {
      expect(switchCalls.length).toBe(2);
      expect(screen.getByTestId('composer-exec-device-notice')).toBeTruthy();
    });
    expect(switchCalls[1]).toMatchObject({
      bot_id: 101,
      target_device_id: 'dev-mac',
      mode: 'wait_idle',
      expected_bind_epoch: 4,
    });

    // stop_now -> dispatches exact mode='stop_now'
    await fireEvent.click(screen.getByTestId('composer-exec-device-item-dev-mac'));
    await fireEvent.click(screen.getByTestId('exec-switch-choice-stop-now'));
    await waitFor(() => {
      expect(switchCalls.length).toBe(3);
      expect(workspaceStore.getBot(101)?.execDeviceId).toBe('dev-mac');
      expect(workspaceStore.getBot(101)?.bindEpoch).toBe(5);
    });
    expect(switchCalls[2]).toMatchObject({
      bot_id: 101,
      target_device_id: 'dev-mac',
      mode: 'stop_now',
      expected_bind_epoch: 4,
    });

    // Idle -> immediate dispatch without busy confirmation
    setBotBusy(false);
    if (!screen.queryByTestId('composer-exec-device-item-dev-win')) {
      if (!screen.queryByTestId('phone-composer-model-popover')) {
        await fireEvent.click(screen.getByTestId('phone-composer-model-pill'));
      }
      if (!screen.queryByTestId('composer-exec-device-list')) {
        await fireEvent.click(screen.getByTestId('composer-exec-device-toggle'));
      }
    }
    await fireEvent.click(screen.getByTestId('composer-exec-device-item-dev-win'));
    await waitFor(() => {
      expect(switchCalls.length).toBe(4);
      expect(workspaceStore.getBot(101)?.execDeviceId).toBe('dev-win');
      expect(workspaceStore.getBot(101)?.bindEpoch).toBe(6);
    });
    expect(screen.queryByTestId('exec-switch-busy-confirm')).toBeNull();
    expect(switchCalls[3]).toMatchObject({
      bot_id: 101,
      target_device_id: 'dev-win',
      mode: 'reject',
      expected_bind_epoch: 5,
    });
  });
});

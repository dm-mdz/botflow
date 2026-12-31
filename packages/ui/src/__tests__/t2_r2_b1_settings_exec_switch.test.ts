import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { flushSync } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { ROLE_TIER } from '@botflow/core/protocol';
import { clusterStore, type ClusterNode } from '../bindings/cluster.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { workspaceStore, type BotItem } from '../bindings/workspace.svelte';
import BotModelSubTab from '../components/settings/settings/BotModelSubTab.svelte';
import {
  applyBotExecDeviceSwitch,
  resetExecSwitchGuardThrottle,
} from '../components/settings/settings/bot_exec_helpers';
import { rpcClient } from '../rpc/client';

function makeBot(overrides: Partial<BotItem> = {}): BotItem {
  return {
    id: 701,
    botUid: 'bot-uid-701',
    projId: 10,
    groupId: null,
    name: '核心研发',
    role: 'dev',
    vendor: 'codex',
    model: 'gpt-5',
    reasoningTier: 'medium',
    permMode: 'default',
    isManager: false,
    sortOrder: 0,
    hidden: false,
    pinned: false,
    handoffSummary: '',
    execDeviceId: 'dev-mac-a',
    bindEpoch: 4,
    extraDirs: [],
    dmConvId: 901,
    ...overrides,
  };
}

function seedTwoHarnessNodes(): void {
  clusterStore.status = {
    ...clusterStore.status,
    localDeviceId: 'dev-mac-a',
    primaryDeviceId: 'dev-mac-a',
    role: 'PRIMARY',
  };
  const baseNode: Omit<ClusterNode, 'deviceId' | 'name'> = {
    osLabel: 'macOS',
    platform: 'darwin',
    deviceFormFactor: 'desktop',
    roleTier: ROLE_TIER.WORKSTATION,
    online: true,
    rttMs: 2,
    isLocal: false,
    isPrimary: false,
    remoteControlAllowed: true,
    botCap: 'harness_ready',
    harnessCaps: { agy: { enabled: true }, codex: { enabled: true }, claude: { enabled: true } },
  };
  clusterStore.nodes = [
    {
      ...baseNode,
      deviceId: 'dev-mac-a',
      name: 'Mac Mini A',
      isLocal: true,
      isPrimary: true,
    },
    {
      ...baseNode,
      deviceId: 'dev-win-b',
      name: 'Workstation B',
      platform: 'win32',
      osLabel: 'Windows',
    },
  ];
}

describe('B1 (P0): Settings 6427 4-option busy confirmation via @botflow/core plan/executeExecDeviceSwitch', () => {
  beforeEach(() => {
    resetExecSwitchGuardThrottle();
    seedTwoHarnessNodes();
    workspaceStore.projects = [
      {
        id: 10,
        projUid: 'proj-10',
        name: 'BotFlow',
        description: '',
        workspacePath: '/repo',
        archived: false,
        managerBotId: 701,
        stages: [],
        homeModulesOrder: [],
      },
    ];
    workspaceStore.bots = [makeBot()];
    presenceStore.byBot = {};
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
  });

  it('idle bot dispatches 6427 immediately with mode=reject and expected_bind_epoch, without busy confirmation UI', async () => {
    const rpcSpy = vi.spyOn(rpcClient, 'call').mockResolvedValue({
      ok: true,
      bot_id: 701,
      exec_device_id: 'dev-win-b',
      bind_epoch: 5,
      state: 'committed',
    });

    const view = render(BotModelSubTab);
    flushSync();

    const select = screen.getByTestId('bot-model-device-701') as HTMLSelectElement;
    await fireEvent.change(select, { target: { value: 'dev-win-b' } });
    flushSync();

    expect(screen.queryByTestId('settings-exec-switch-busy-confirm')).toBeNull();
    const switchCalls = rpcSpy.mock.calls.filter((c) => c[0] === 'bot.exec_device.switch');
    expect(switchCalls).toHaveLength(1);
    expect(switchCalls[0]?.[1]).toMatchObject({
      bot_id: 701,
      target_device_id: 'dev-win-b',
      mode: 'reject',
      expected_bind_epoch: 4,
    });
    expect(workspaceStore.getBot(701)?.execDeviceId).toBe('dev-win-b');
    expect(workspaceStore.getBot(701)?.bindEpoch).toBe(5);
    view.unmount();
  });

  it('busy bot stops before RPC, renders 4-option confirm bar, and Cancel dispatches 0 RPC with unchanged binding/epoch', async () => {
    presenceStore.ingestTopicBot({
      bot_id: 701,
      presence_seq: 1,
      state: 'THINKING',
      active_conv_id: 901,
    });
    const rpcSpy = vi.spyOn(rpcClient, 'call').mockResolvedValue({ ok: true });

    const view = render(BotModelSubTab);
    flushSync();

    const select = screen.getByTestId('bot-model-device-701') as HTMLSelectElement;
    await fireEvent.change(select, { target: { value: 'dev-win-b' } });
    flushSync();

    // 0 outbound 6427 RPC before user explicitly chooses
    expect(rpcSpy.mock.calls.filter((c) => c[0] === 'bot.exec_device.switch')).toHaveLength(0);
    const confirmBar = screen.getByTestId('settings-exec-switch-busy-confirm');
    expect(confirmBar).toBeTruthy();
    expect(screen.getByTestId('settings-exec-switch-choice-cancel')).toBeTruthy();
    expect(screen.getByTestId('settings-exec-switch-choice-reject')).toBeTruthy();
    expect(screen.getByTestId('settings-exec-switch-choice-wait_idle')).toBeTruthy();
    expect(screen.getByTestId('settings-exec-switch-choice-stop_now')).toBeTruthy();

    // Click Cancel -> 0 outbound 6427 RPC, bar closes, bot binding & epoch unchanged
    await fireEvent.click(screen.getByTestId('settings-exec-switch-choice-cancel'));
    flushSync();

    expect(rpcSpy.mock.calls.filter((c) => c[0] === 'bot.exec_device.switch')).toHaveLength(0);
    expect(screen.queryByTestId('settings-exec-switch-busy-confirm')).toBeNull();
    expect(workspaceStore.getBot(701)?.execDeviceId).toBe('dev-mac-a');
    expect(workspaceStore.getBot(701)?.bindEpoch).toBe(4);
    view.unmount();
  });

  it('busy bot routes reject, wait_idle, and stop_now choices to exact 6427 mode payloads', async () => {
    presenceStore.ingestTopicBot({
      bot_id: 701,
      presence_seq: 2,
      state: 'THINKING',
      active_conv_id: 901,
    });

    const modes: Array<{
      choice: 'reject' | 'wait_idle' | 'stop_now';
      serverState: 'committed' | 'pending';
      expectedDev: string;
      expectedEpoch: number;
    }> = [
      { choice: 'reject', serverState: 'committed', expectedDev: 'dev-win-b', expectedEpoch: 5 },
      { choice: 'wait_idle', serverState: 'pending', expectedDev: 'dev-mac-a', expectedEpoch: 4 },
      { choice: 'stop_now', serverState: 'committed', expectedDev: 'dev-win-b', expectedEpoch: 5 },
    ];

    for (const tc of modes) {
      workspaceStore.bots = [makeBot()];
      const rpcSpy = vi.spyOn(rpcClient, 'call').mockResolvedValue({
        ok: true,
        bot_id: 701,
        exec_device_id: tc.expectedDev,
        bind_epoch: tc.expectedEpoch,
        state: tc.serverState,
      });

      const view = render(BotModelSubTab);
      flushSync();

      const select = screen.getByTestId('bot-model-device-701') as HTMLSelectElement;
      await fireEvent.change(select, { target: { value: 'dev-win-b' } });
      flushSync();
      expect(rpcSpy.mock.calls.filter((c) => c[0] === 'bot.exec_device.switch')).toHaveLength(0);

      await fireEvent.click(screen.getByTestId(`settings-exec-switch-choice-${tc.choice}`));
      flushSync();

      const switchCalls = rpcSpy.mock.calls.filter((c) => c[0] === 'bot.exec_device.switch');
      expect(switchCalls).toHaveLength(1);
      expect(switchCalls[0]?.[1]).toMatchObject({
        bot_id: 701,
        target_device_id: 'dev-win-b',
        mode: tc.choice,
        expected_bind_epoch: 4,
      });
      expect(workspaceStore.getBot(701)?.execDeviceId).toBe(tc.expectedDev);
      expect(workspaceStore.getBot(701)?.bindEpoch).toBe(tc.expectedEpoch);
      view.unmount();
      vi.restoreAllMocks();
    }
  });

  it('applyBotExecDeviceSwitch helper returns confirm_busy with 0 RPC when busy and no busyChoice is provided', async () => {
    presenceStore.ingestTopicBot({
      bot_id: 701,
      presence_seq: 3,
      state: 'THINKING',
      active_conv_id: 901,
    });
    const rpcSpy = vi.spyOn(rpcClient, 'call').mockResolvedValue({ ok: true });
    const bot = makeBot();

    const planRes = await applyBotExecDeviceSwitch(bot, 'codex', 'dev-win-b');
    expect(planRes.ok).toBe(false);
    expect(planRes.state).toBe('confirm_busy');
    expect(planRes.busyPlan?.choices).toEqual(['reject', 'wait_idle', 'stop_now', 'cancel']);
    expect(rpcSpy).not.toHaveBeenCalled();

    const cancelRes = await applyBotExecDeviceSwitch(bot, 'codex', 'dev-win-b', 'cancel');
    expect(cancelRes.ok).toBe(false);
    expect(cancelRes.state).toBe('cancelled');
    expect(rpcSpy).not.toHaveBeenCalled();
  });
});

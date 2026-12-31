import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { BF_ERRORS } from '@botflow/core/protocol';
import { ROLE_TIER } from '@botflow/core/protocol';
import { ALLOWED_DIAG_KEYS, clientDiagRing } from '../lib/client_diag_ring';
import { RpcError, rpcClient } from '../rpc/client';
import { pushRouter, TOPICS } from '../rpc/push_router';
import {
  canSetNodeAsPrimary,
  classifyTopicDevClusterPush,
  clusterStore,
  mapPrimarySwitchError,
  type ClusterNode,
} from '../bindings/cluster.svelte';
import { normalizeSettingsTab, routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import ClusterPrimaryDevicesCard from '../components/settings/settings/ClusterPrimaryDevicesCard.svelte';
import StorageImportPane from '../components/settings/settings/StorageImportPane.svelte';
import BotDevicesTab from '../components/workbench/workbench/BotDevicesTab.svelte';
import { mockRpcTransport } from './test_harness';

const textDecoder = new TextDecoder();
function parseReqParams(bodyBytes: Uint8Array): Record<string, unknown> {
  const parsed = JSON.parse(textDecoder.decode(bodyBytes)) as { params?: Record<string, unknown> };
  return parsed.params ?? {};
}

function makeNode(overrides: Partial<ClusterNode> & { deviceId: string; name: string }): ClusterNode {
  return {
    osLabel: 'macOS',
    platform: 'macos',
    deviceFormFactor: 'desktop',
    roleTier: ROLE_TIER.WORKSTATION,
    online: true,
    rttMs: 4,
    isLocal: false,
    isPrimary: false,
    remoteControlAllowed: true,
    botCap: 'harness_ready',
    harnessCaps: {},
    ...overrides,
  };
}

describe('BF-661: Manual Set Primary Device (Desktop + iPad)', () => {
  beforeEach(() => {
    vi.restoreAllMocks();
    clientDiagRing.reset();
    clusterStore.clearSwitchFeedback();
    clusterStore.switchingDeviceId = null;
    clusterStore.pendingHandoverTargetId = null;
    clusterStore.status = {
      ...clusterStore.status,
      role: 'PRIMARY',
      epoch: 4,
      primaryDeviceId: 'dev_mac',
      localDeviceId: 'dev_mac',
      primaryDeviceName: 'primary-mac-01',
    };
    clusterStore.nodes = [
      makeNode({ deviceId: 'dev_mac', name: 'primary-mac-01', isPrimary: true, isLocal: true }),
      makeNode({ deviceId: 'dev_win', name: 'desktop-win-01', osLabel: 'Windows', platform: 'windows', addrLan: '192.168.1.10:41689' }),
      makeNode({ deviceId: 'dev_off', name: 'OLD-PC', osLabel: 'Windows', platform: 'windows', online: false }),
      makeNode({ deviceId: 'dev_ipad', name: 'iPad Air', osLabel: 'iPadOS', platform: 'ipados', deviceFormFactor: 'tablet', roleTier: ROLE_TIER.PORTABLE_CTRL, botCap: 'control_only' }),
      makeNode({ deviceId: 'dev_ios_spoof', name: 'iPhone Fake', osLabel: 'iOS', platform: 'ios', deviceFormFactor: 'desktop', roleTier: ROLE_TIER.LAPTOP }),
      makeNode({ deviceId: 'dev_and_spoof', name: 'Android Pad', osLabel: 'Android', platform: 'android', deviceFormFactor: 'desktop', roleTier: ROLE_TIER.LAPTOP }),
    ];
    clusterStore.init();
  });

  afterEach(() => {
    delete (window as unknown as { bfHost?: unknown }).bfHost;
  });

  it('T1: canSetNodeAsPrimary enforces compute/online/non-primary and rejects control_only & ios/ipados/android (S3 P2-2)', () => {
    const status = { primaryDeviceId: 'dev_mac' };
    expect(canSetNodeAsPrimary(clusterStore.nodes[0]!, status)).toBe(false); // current primary
    expect(canSetNodeAsPrimary(clusterStore.nodes[1]!, status)).toBe(true); // online non-primary desktop
    expect(canSetNodeAsPrimary(clusterStore.nodes[2]!, status)).toBe(false); // offline
    expect(canSetNodeAsPrimary(clusterStore.nodes[3]!, status)).toBe(false); // iPad control_only
    expect(canSetNodeAsPrimary(clusterStore.nodes[4]!, status)).toBe(false); // iOS platform/osLabel
    expect(canSetNodeAsPrimary(clusterStore.nodes[5]!, status)).toBe(false); // Android platform/osLabel
    expect(normalizeSettingsTab('devices')).toBe('storage');
  });

  it('T2: Settings StorageImportPane & Workbench BotDevicesTab show primary badge and Set-Primary only on eligible compute nodes', async () => {
    mockRpcTransport(async (req) => {
      if (req.method === 'dev.cluster.status') {
        return {
          ok: true,
          result: { role: 'PRIMARY', cluster_epoch: 4, primary_device_id: 'dev_mac', local_device_id: 'dev_mac' },
        };
      }
      if (req.method === 'dev.node.list') {
        return {
          ok: true,
          result: {
            nodes: [
              { device_id: 'dev_mac', name: 'primary-mac-01', os: 'macos', role_tier: 20, device_form_factor: 'desktop', online: true, is_primary: true },
              { device_id: 'dev_win', name: 'desktop-win-01', os: 'windows', role_tier: 20, device_form_factor: 'desktop', online: true },
              { device_id: 'dev_off', name: 'OLD-PC', os: 'windows', role_tier: 20, device_form_factor: 'desktop', online: false },
              { device_id: 'dev_ipad', name: 'iPad Air', os: 'ipados', role_tier: 0, device_form_factor: 'tablet', bot_cap: 'control_only', online: true },
            ],
          },
        };
      }
      if (req.method === 'bot.managed_devices.list') {
        return { ok: true, result: { devices: [] } };
      }
      return { ok: true, result: {} };
    });

    const { unmount } = render(StorageImportPane);
    await waitFor(() => {
      expect(screen.getByTestId('cluster-primary-devices-card')).toBeTruthy();
      expect(screen.getByTestId('settings-primary-badge-dev_mac')).toBeTruthy();
      expect(screen.getByTestId('settings-set-primary-btn-dev_win')).toBeTruthy();
    });
    expect(screen.queryByTestId('settings-set-primary-btn-dev_mac')).toBeNull();
    expect(screen.queryByTestId('settings-set-primary-btn-dev_off')).toBeNull();
    expect(screen.queryByTestId('settings-set-primary-btn-dev_ipad')).toBeNull();
    unmount();

    workspaceStore.bots = [
      {
        id: 101,
        projId: 1,
        name: 'DaoBot',
        vendor: 'agy',
        model: 'gemini-2.5-pro',
        reasoningTier: 'high',
        permMode: 'default',
        execDeviceId: 'dev_mac',
      } as never,
    ];
    render(BotDevicesTab, { botId: 101 });
    await waitFor(() => {
      expect(screen.getByTestId('device-primary-badge-dev_mac')).toBeTruthy();
      expect(screen.getByTestId('device-set-primary-btn-dev_win')).toBeTruthy();
    });
    expect(screen.queryByTestId('device-set-primary-btn-dev_mac')).toBeNull();
    expect(screen.queryByTestId('device-set-primary-btn-dev_off')).toBeNull();
  });

  it('T3: 6407 freezing handover is non-optimistic, commits on eventless Topic 13 structural push, and handles eventless rollback push', async () => {
    let primaryOnServer = 'dev_mac';
    let epochOnServer = 4;
    const handoverCalls: Array<Record<string, unknown>> = [];

    mockRpcTransport(async (req) => {
      if (req.method === 'dev.primary.handover') {
        handoverCalls.push(parseReqParams(req.bodyBytes));
        return { ok: true, result: { ok: true, state: 'freezing', cluster_epoch: 4 } };
      }
      if (req.method === 'dev.cluster.status') {
        return {
          ok: true,
          result: {
            role: primaryOnServer === 'dev_mac' ? 'PRIMARY' : 'FOLLOWER_SYNCED',
            cluster_epoch: epochOnServer,
            primary_device_id: primaryOnServer,
            local_device_id: 'dev_mac',
          },
        };
      }
      if (req.method === 'dev.node.list') {
        return {
          ok: true,
          result: {
            nodes: [
              { device_id: 'dev_mac', name: 'primary-mac-01', os: 'macos', role_tier: 20, device_form_factor: 'desktop', online: true },
              { device_id: 'dev_win', name: 'desktop-win-01', os: 'windows', role_tier: 20, device_form_factor: 'desktop', online: true },
            ],
          },
        };
      }
      return { ok: true, result: {} };
    });

    const res = await clusterStore.switchPrimaryDevice('dev_win');
    expect(res.ok).toBe(true);
    expect(res.pending).toBe(true);
    expect(handoverCalls).toEqual([{ target_device_id: 'dev_win', wait_idle: true }]);
    // Must NOT optimistically flip primary!
    expect(clusterStore.status.primaryDeviceId).toBe('dev_mac');
    expect(clusterStore.pendingHandoverTargetId).toBe('dev_win');
    expect(clusterStore.lastSwitchNotice).toContain('已发起平滑切主');

    // Verify BF-658 ring anchor recorded with allowlisted `seq` (ALLOWED_DIAG_KEYS remains 38)
    expect(ALLOWED_DIAG_KEYS.size).toBe(38);
    const switchEntry = clientDiagRing.snapshot().find((e) => e.ev === 'PRIMARY_SWITCH');
    expect(switchEntry?.mod).toBe('CLI_WS');
    expect(switchEntry?.fields.to_dev).toBe('dev_win');
    expect(switchEntry?.fields.mode).toBe('handover_6407');
    expect(switchEntry?.fields.seq).toBe(4);

    // Emit eventless C11 Topic 13 structural cluster_role_changed push
    primaryOnServer = 'dev_win';
    epochOnServer = 5;
    expect(classifyTopicDevClusterPush({ role: 'FOLLOWER_SYNCED', cluster_epoch: 5, primary: 'dev_win' }).isClusterRoleChanged).toBe(true);
    pushRouter.start();
    rpcClient.dispatchPush({
      topic: TOPICS.TOPIC_DEV,
      payload: { role: 'FOLLOWER_SYNCED', cluster_epoch: 5, primary: 'dev_win' },
    });

    await waitFor(() => {
      expect(clusterStore.status.primaryDeviceId).toBe('dev_win');
      expect(clusterStore.pendingHandoverTargetId).toBeNull();
    });

    // Now simulate eventless C11 Topic 13 handover_rollback push
    clusterStore.pendingHandoverTargetId = 'dev_mac';
    rpcClient.dispatchPush({
      topic: TOPICS.TOPIC_DEV,
      payload: { target_device_id: 'dev_mac', reason: 'flush_timeout' },
    });
    await waitFor(() => {
      expect(clusterStore.pendingHandoverTargetId).toBeNull();
      expect(clusterStore.lastSwitchError).toContain('平滑切主超时已自动回滚');
    });
    const failEntry = clientDiagRing.snapshot().find((e) => e.ev === 'PRIMARY_SWITCH_FAIL');
    expect(failEntry?.fields.err_name).toBe('HANDOVER_ROLLBACK');
    expect(failEntry?.fields.reason).toBe('flush_timeout');
  });

  it('T4: error codes map to pure Chinese (0 raw codes) and -209007 disambiguates primary-offline upgrade vs target-offline block', async () => {
    const cases = [
      new RpcError('dev.primary.handover', { code: BF_ERRORS.BF_CLUSTER_E_CAP_UNSUPPORTED, name: 'BF_CLUSTER_E_CAP_UNSUPPORTED', message: 'cap unsupported' }),
      new RpcError('dev.primary.handover', { code: BF_ERRORS.BF_CLUSTER_E_BOT_BUSY, name: 'BF_CLUSTER_E_BOT_BUSY', message: 'bot busy' }),
      new RpcError('dev.primary.handover', { code: BF_ERRORS.BF_CLUSTER_E_STALE_EPOCH, name: 'BF_CLUSTER_E_STALE_EPOCH', message: 'stale epoch' }),
      new RpcError('dev.primary.handover', { code: -100003, name: 'DM_NOT_FOUND', message: 'not found' }),
      new RpcError('dev.primary.handover', { code: -100001, name: 'DM_INVALID', message: 'invalid' }),
      new RpcError('dev.primary.handover', { code: -100008, name: 'DM_PERM', message: 'perm denied' }),
    ];
    for (const err of cases) {
      const mapped = mapPrimarySwitchError(err);
      expect(mapped.message).toMatch(/[\u4e00-\u9fff]/);
      expect(mapped.message).not.toMatch(/-209\d+|-100\d+|\bDM_|\bBF_/);
    }

    // Scenario A: -209007 where primary went offline while target dev_win stays online -> allow 6406 force=true upgrade
    let primaryOnline = true;
    const promoteCalls: Array<Record<string, unknown>> = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'dev.primary.handover') {
        primaryOnline = false;
        return {
          ok: false,
          error: { code: BF_ERRORS.BF_CLUSTER_E_DEVICE_OFFLINE, name: 'BF_CLUSTER_E_DEVICE_OFFLINE', message: 'primary offline' },
        };
      }
      if (req.method === 'dev.primary.promote') {
        promoteCalls.push(parseReqParams(req.bodyBytes));
        return { ok: true, result: { ok: true, cluster_epoch: 6 } };
      }
      if (req.method === 'dev.cluster.status') {
        return {
          ok: true,
          result: {
            role: promoteCalls.length > 0 ? 'PRIMARY' : 'FOLLOWER_SYNCED',
            cluster_epoch: promoteCalls.length > 0 ? 6 : 4,
            primary_device_id: promoteCalls.length > 0 ? 'dev_win' : 'dev_mac',
            local_device_id: 'dev_win',
          },
        };
      }
      if (req.method === 'dev.node.list') {
        return {
          ok: true,
          result: {
            nodes: [
              { device_id: 'dev_mac', name: 'primary-mac-01', os: 'macos', role_tier: 20, device_form_factor: 'desktop', online: primaryOnline },
              { device_id: 'dev_win', name: 'desktop-win-01', os: 'windows', role_tier: 20, device_form_factor: 'desktop', online: true },
            ],
          },
        };
      }
      return { ok: true, result: {} };
    });

    const { unmount } = render(ClusterPrimaryDevicesCard);
    await waitFor(() => expect(screen.getByTestId('settings-set-primary-btn-dev_win')).toBeTruthy());
    await fireEvent.click(screen.getByTestId('settings-set-primary-btn-dev_win'));
    await waitFor(() => expect(screen.getByTestId('cluster-primary-confirm-btn')).toBeTruthy());
    await fireEvent.click(screen.getByTestId('cluster-primary-confirm-btn'));

    // Modal offers one-click force upgrade because target is online and old primary is offline
    await waitFor(() => expect(screen.getByTestId('cluster-primary-upgrade-force-btn')).toBeTruthy());
    await fireEvent.click(screen.getByTestId('cluster-primary-upgrade-force-btn'));

    await waitFor(() => {
      expect(promoteCalls).toEqual([{ target_device_id: 'dev_win', force: true }]);
      const forceEntry = clientDiagRing.snapshot().find((e) => e.ev === 'PRIMARY_SWITCH' && e.fields.mode === 'force_6406');
      expect(forceEntry).toBeTruthy();
    });
    unmount();

    // Scenario B: -209007 where target itself went offline (target_peer_offline) -> MUST NOT allow force upgrade!
    clusterStore.status = { ...clusterStore.status, role: 'PRIMARY', primaryDeviceId: 'dev_mac', localDeviceId: 'dev_mac' };
    clusterStore.nodes = [
      makeNode({ deviceId: 'dev_mac', name: 'primary-mac-01', isPrimary: true, isLocal: true, online: true }),
      makeNode({ deviceId: 'dev_win', name: 'desktop-win-01', osLabel: 'Windows', platform: 'windows', online: true }),
    ];
    mockRpcTransport(async (req) => {
      if (req.method === 'dev.primary.handover') {
        return {
          ok: false,
          error: { code: BF_ERRORS.BF_CLUSTER_E_DEVICE_OFFLINE, name: 'BF_CLUSTER_E_DEVICE_OFFLINE', message: 'target_peer_offline' },
        };
      }
      if (req.method === 'dev.cluster.status') {
        return { ok: true, result: { role: 'PRIMARY', cluster_epoch: 6, primary_device_id: 'dev_mac', local_device_id: 'dev_mac' } };
      }
      if (req.method === 'dev.node.list') {
        return {
          ok: true,
          result: {
            nodes: [
              { device_id: 'dev_mac', name: 'primary-mac-01', os: 'macos', role_tier: 20, device_form_factor: 'desktop', online: true },
              { device_id: 'dev_win', name: 'desktop-win-01', os: 'windows', role_tier: 20, device_form_factor: 'desktop', online: false },
            ],
          },
        };
      }
      return { ok: true, result: {} };
    });

    const targetOffRes = await clusterStore.switchPrimaryDevice('dev_win');
    expect(targetOffRes.ok).toBe(false);
    expect(targetOffRes.canUpgradeForce).toBe(false);
    expect(targetOffRes.error).toContain('目标电脑已离线');
  });
});

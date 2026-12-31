/**
 * Cluster policy, managed-device, and CUA lease RPC helpers extracted from cluster.svelte.ts.
 */
import type { RoleTier } from '@botflow/core/protocol';
import {
  executeExecDeviceSwitch,
  type ExecDeviceBusyChoice,
  type ExecDeviceSwitchMode,
  type ExecDeviceSwitchResult,
} from '@botflow/core/state/cluster';
import { rpcClient } from '../rpc/client';
import type {
  BotManagedDeviceItem,
  ClusterStatusInfo,
  CuaAuditEntry,
  CuaLeaseStatus,
} from './cluster_helpers';

export async function fetchBotManagedDevicesRpc(botId: number): Promise<BotManagedDeviceItem[] | null> {
  const res = await rpcClient.call<Record<string, unknown>>('bot.managed_devices.list', { bot_id: botId });
  const rawList = Array.isArray(res.devices)
    ? (res.devices as Record<string, unknown>[])
    : Array.isArray(res.items)
      ? (res.items as Record<string, unknown>[])
      : null;
  if (!rawList) {
    return null;
  }
  return rawList.map((d) => ({
    targetDeviceId: String(d.device_id ?? d.targetDeviceId ?? d.target_device_id ?? ''),
    scopeMask: Number(d.scope_mask ?? d.scopeMask ?? 0x07),
    enabled: Boolean(d.enabled),
  }));
}

export async function saveBotManagedDevicesRpc(
  botId: number,
  items: readonly BotManagedDeviceItem[],
): Promise<void> {
  await rpcClient.call('bot.managed_devices.set', {
    bot_id: botId,
    items: items.map((i) => ({
      target_device_id: i.targetDeviceId,
      scope_mask: i.scopeMask,
      enabled: i.enabled,
    })),
  });
}

export async function saveClusterPolicyRpc(
  merged: ClusterStatusInfo,
  patch: { localRoleTier?: RoleTier; meteredNetworkLimit?: boolean },
): Promise<void> {
  await rpcClient.call('dev.cluster.policy_set', {
    policy_mode: merged.electionPolicy,
    preferred_primary_id: merged.preferredPrimaryId,
    outage_timeout_sec: merged.failoverTimeoutSec,
    relay_bw_limit_kbps: merged.relayBwLimitKbps,
  });
  if ((patch.localRoleTier !== undefined || patch.meteredNetworkLimit !== undefined) && merged.localDeviceId) {
    await rpcClient.call('dev.node.update', {
      device_id: merged.localDeviceId,
      role_tier: merged.localRoleTier,
      is_metered: merged.meteredNetworkLimit,
    });
  }
}

export async function saveRemoteControlPolicyRpc(
  enabled: boolean,
  disconnectAll: boolean,
  targetDeviceId?: string,
): Promise<{ allow_desktop_takeover?: boolean; active_sessions?: number; disconnected?: number }> {
  const devId = (targetDeviceId ?? '').trim();
  return rpcClient.call<{
    allow_desktop_takeover?: boolean;
    active_sessions?: number;
    disconnected?: number;
  }>('dev.remote_control.policy', {
    action: disconnectAll ? 'disconnect_all' : 'set',
    allow_desktop_takeover: enabled,
    ...(devId ? { target_device_id: devId } : {}),
  });
}

export async function fetchCuaStatusRpc(
  botId?: number,
): Promise<{ lease: CuaLeaseStatus; audit: CuaAuditEntry[] }> {
  const [leaseRaw, auditRes] = await Promise.all([
    rpcClient.call<Record<string, unknown>>('tool.cu.lease.status', {}),
    rpcClient.call<{ items?: CuaAuditEntry[] }>('tool.cu.audit.list', { bot_id: botId, limit: 20 }),
  ]);
  const holder = (leaseRaw.holder_dev ?? leaseRaw.holderDeviceId ?? null) as string | null;
  return {
    lease: {
      active: Boolean(leaseRaw.held ?? leaseRaw.active),
      holderDeviceId: holder || null,
      holderName: (leaseRaw.holderName ?? holder ?? null) as string | null,
      expiresAtMs: Number(leaseRaw.expire_ms ?? leaseRaw.expiresAtMs ?? 0),
    },
    audit: auditRes.items ?? [],
  };
}

export interface PrimarySwitchFlowHost {
  getSwitchingDeviceId(): string | null;
  setSwitchingDeviceId(v: string | null): void;
  getPendingHandoverTargetId(): string | null;
  setPendingHandoverTargetId(v: string | null): void;
  setLastSwitchError(v: string | null): void;
  setLastSwitchNotice(v: string | null): void;
  getNodes(): readonly { deviceId: string; name: string; online: boolean; isPrimary: boolean }[];
  getStatus(): ClusterStatusInfo;
  handoverPrimary(targetDeviceId: string): Promise<Record<string, unknown>>;
  promotePrimary(targetDeviceId?: string, force?: boolean): Promise<Record<string, unknown>>;
  refreshCluster(): Promise<unknown>;
  scheduleHandoverFallback(): void;
}

export async function runPrimarySwitchFlow(
  targetDeviceId: string,
  opts: { force?: boolean; primaryUnreachableBannerVisible?: boolean } | undefined,
  host: PrimarySwitchFlowHost,
  deps: {
    isCurrentPrimaryNodeOnline(nodes: readonly { deviceId: string; online: boolean; isPrimary: boolean }[], status: ClusterStatusInfo): boolean;
    recordPrimarySwitchDiag(target: string, mode: 'handover_6407' | 'force_6406', state: string, epoch: number, curEpoch: number): void;
    recordPrimarySwitchFailDiag(target: string, mode: 'handover_6407' | 'force_6406', code: number, errName: string, cause: string): void;
    mapPrimarySwitchError(err: unknown): { message: string; code: number; errorName: string; isOfflineCode: boolean; isTargetPeerOffline: boolean; isStaleEpoch: boolean };
    resolveOfflinePrimarySwitchOutcome(nodes: readonly { deviceId: string; name: string; online: boolean; isPrimary: boolean }[], status: ClusterStatusInfo, target: string, mapped: { message: string }): { error: string; canUpgradeForce: boolean };
  },
): Promise<{ ok: boolean; mode: 'handover_6407' | 'force_6406'; state?: string; pending?: boolean; notice?: string; canUpgradeForce?: boolean; error?: string }> {
  if (host.getSwitchingDeviceId()) {
    return { ok: false, mode: opts?.force ? 'force_6406' : 'handover_6407', error: '正在切换主设备，请稍候' };
  }
  const primaryOnline =
    !opts?.primaryUnreachableBannerVisible && deps.isCurrentPrimaryNodeOnline(host.getNodes(), host.getStatus());
  const useForce = opts?.force === true || !primaryOnline;
  const mode: 'handover_6407' | 'force_6406' = useForce ? 'force_6406' : 'handover_6407';
  host.setSwitchingDeviceId(targetDeviceId);
  host.setLastSwitchError(null);
  host.setLastSwitchNotice(null);
  try {
    if (!useForce) {
      const res = await host.handoverPrimary(targetDeviceId);
      const state = String(res.state ?? '').trim().toLowerCase();
      deps.recordPrimarySwitchDiag(targetDeviceId, mode, state, Number(res.cluster_epoch ?? host.getStatus().epoch), host.getStatus().epoch);
      if (state === 'freezing' || state === 'pending') {
        host.setPendingHandoverTargetId(targetDeviceId);
        const notice = '已发起平滑切主，等待数据冲刷完成…';
        host.setLastSwitchNotice(notice);
        host.scheduleHandoverFallback();
        return { ok: true, mode, state, pending: true, notice };
      }
      host.setPendingHandoverTargetId(null);
      await host.refreshCluster();
      const targetName = host.getNodes().find((n) => n.deviceId === targetDeviceId)?.name ?? targetDeviceId;
      const notice = `已将「${targetName}」设为集群主设备`;
      host.setLastSwitchNotice(notice);
      return { ok: true, mode, state: state || 'committed', pending: false, notice };
    }
    const res = await host.promotePrimary(targetDeviceId, true);
    deps.recordPrimarySwitchDiag(targetDeviceId, mode, 'committed', Number(res.cluster_epoch ?? host.getStatus().epoch), host.getStatus().epoch);
    host.setPendingHandoverTargetId(null);
    const targetName = host.getNodes().find((n) => n.deviceId === targetDeviceId)?.name ?? targetDeviceId;
    const notice = `已强制将「${targetName}」设为集群主设备`;
    host.setLastSwitchNotice(notice);
    return { ok: true, mode, state: 'committed', pending: false, notice };
  } catch (err) {
    const mapped = deps.mapPrimarySwitchError(err);
    deps.recordPrimarySwitchFailDiag(
      targetDeviceId, mode, mapped.code, mapped.errorName,
      mapped.isTargetPeerOffline ? 'target_peer_offline' : 'rpc_error',
    );
    if (mapped.isStaleEpoch) {
      await host.refreshCluster().catch(() => undefined);
      host.setLastSwitchError(mapped.message);
      return { ok: false, mode, canUpgradeForce: false, error: mapped.message };
    }
    if (mapped.isOfflineCode && !useForce) {
      await host.refreshCluster().catch(() => undefined);
      const outcome = deps.resolveOfflinePrimarySwitchOutcome(host.getNodes(), host.getStatus(), targetDeviceId, mapped);
      host.setLastSwitchError(outcome.error);
      return { ok: false, mode, canUpgradeForce: outcome.canUpgradeForce, error: outcome.error };
    }
    host.setLastSwitchError(mapped.message);
    return { ok: false, mode, canUpgradeForce: false, error: mapped.message };
  } finally {
    if (!host.getPendingHandoverTargetId()) {
      host.setSwitchingDeviceId(null);
    }
  }
}

export interface SwitchBotExecDeviceResult {
  ok: boolean;
  cancelled: boolean;
  conflict: boolean;
  rpcDispatched: boolean;
  shouldRefreshBinding: boolean;
  botId: number;
  execDeviceId: string;
  bindEpoch: number;
  state: 'committed' | 'pending';
  dispatchedQueued: number;
  errorCode?: number;
  errorMessage?: string;
}

export async function execSwitchBotExecDeviceRpc(
  input: {
    botId: number;
    botUid?: string;
    targetDeviceId: string;
    expectedBindEpoch?: number;
    mode?: string;
    choice?: ExecDeviceBusyChoice;
  },
  getCurrentExecDeviceId: (botId: number) => string,
  applyLocalBinding: (botId: number, execDeviceId: string, bindEpoch: number) => void,
): Promise<SwitchBotExecDeviceResult> {
  const uid = input.botUid?.trim();
  const choice: ExecDeviceBusyChoice =
    input.choice ?? (input.mode as ExecDeviceSwitchMode | undefined) ?? 'reject';
  const result = await executeExecDeviceSwitch(
    (method, params) =>
      rpcClient.call<Record<string, unknown>>(method, { ...params, ...(uid ? { bot_uid: uid } : {}) }),
    input.botId,
    input.targetDeviceId,
    choice,
    input.expectedBindEpoch,
  );
  if (!result.ok) {
    if (result.cancelled) {
      return { ...result, state: 'pending' };
    }
    throw new Error(result.errorMessage || 'switch_failed');
  }
  const state: 'committed' | 'pending' =
    String(result.state).trim().toLowerCase() === 'pending' ? 'pending' : 'committed';
  const nextDev = result.execDeviceId
    || (state === 'pending' ? getCurrentExecDeviceId(input.botId) : input.targetDeviceId);
  if (nextDev) {
    applyLocalBinding(input.botId, nextDev, result.bindEpoch);
  }
  return { ...result, execDeviceId: nextDev, state };
}

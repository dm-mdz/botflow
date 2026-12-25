import type { VendorId } from '../gen/vendors.gen';
import { ROLE_TIER, type ClusterRole } from '../gen/wire.gen';
import { clientDiagRing } from '../lib/client-diag-ring';
import {
  isCurrentPrimaryNodeOnline,
  normalizeClusterNode,
  type BotManagedDeviceItem,
  type ClusterNode,
  type ClusterStatusInfo,
  type PrimarySwitchErrorInfo,
} from './cluster_helpers';

export function createDefaultClusterStatus(): ClusterStatusInfo {
  return {
    role: 'STANDALONE',
    epoch: 1,
    primaryDeviceId: '',
    localDeviceId: '',
    primaryDeviceName: '本机',
    electionPolicy: 'auto_priority',
    preferredPrimaryId: '',
    failoverTimeoutSec: 180,
    handoverState: 'idle',
    localRoleTier: ROLE_TIER.WORKSTATION,
    meteredNetworkLimit: false,
    relayBwLimitKbps: 0,
    remoteControlEnabled: true,
    activeRemoteSessions: 0,
    allowlist: [],
  };
}

export function mergeClusterStatusFromRaw(
  prev: ClusterStatusInfo,
  stRaw: Record<string, unknown>,
): { next: ClusterStatusInfo; primaryId: string; localId: string } {
  const primaryId = String(stRaw.primary_device_id ?? stRaw.primaryDeviceId ?? prev.primaryDeviceId);
  const localId = String(stRaw.local_device_id ?? stRaw.localDeviceId ?? prev.localDeviceId);
  const next: ClusterStatusInfo = {
    ...prev,
    role: (stRaw.role ?? prev.role) as ClusterRole,
    epoch: Number(stRaw.cluster_epoch ?? stRaw.epoch ?? prev.epoch),
    primaryDeviceId: primaryId,
    localDeviceId: localId,
    electionPolicy: (stRaw.policy_mode ?? stRaw.electionPolicy ?? prev.electionPolicy) as ClusterStatusInfo['electionPolicy'],
    preferredPrimaryId: String(stRaw.preferred_primary_id ?? stRaw.preferredPrimaryId ?? prev.preferredPrimaryId),
    failoverTimeoutSec: Number(stRaw.outage_timeout_sec ?? stRaw.failoverTimeoutSec ?? prev.failoverTimeoutSec),
    handoverState: String(stRaw.handover_state ?? stRaw.handoverState ?? prev.handoverState),
    remoteControlEnabled: Boolean(
      stRaw.allow_desktop_takeover ?? stRaw.remoteControlEnabled ?? prev.remoteControlEnabled,
    ),
  };
  return { next, primaryId, localId };
}

export function extractRawNodesList(ndRaw: Record<string, unknown>): Record<string, unknown>[] | null {
  if (Array.isArray(ndRaw.nodes)) return ndRaw.nodes as Record<string, unknown>[];
  if (Array.isArray(ndRaw.items)) return ndRaw.items as Record<string, unknown>[];
  return null;
}

export function extractManagedDevicesFromNodes(nodes: readonly ClusterNode[]): BotManagedDeviceItem[] {
  return nodes
    .filter((n) => n.isManaged)
    .map((n) => ({ targetDeviceId: n.deviceId, scopeMask: n.scopeMask ?? 0x07, enabled: true }));
}

export function tryHealObservedOnlineNode(
  nodes: readonly ClusterNode[],
  deviceId: string,
  observedOnlineAtByDev: Map<string, number>,
  authoritativeOfflineAfterObserved: Set<string>,
): ClusterNode[] | null {
  const devId = (deviceId ?? '').trim();
  if (!devId) return null;
  const idx = nodes.findIndex((n) => n.deviceId === devId);
  if (idx < 0) return null;
  const target = nodes[idx]!;
  if (target.isLocal || target.online) return null;
  observedOnlineAtByDev.set(devId, Date.now());
  authoritativeOfflineAfterObserved.delete(devId);
  clientDiagRing.record('CLI_WS', 6, 'NODE_HEAL_ONLINE', { exec_dev: devId }, { coalesceKey: `node_heal:${devId}` });
  return nodes.map((n, i) => (i === idx ? { ...n, online: true } : n));
}

export function reconcileFetchedNodesWithHeal(
  rawNodes: readonly Record<string, unknown>[],
  primaryId: string,
  localId: string,
  reqStartedMs: number,
  observedOnlineAtByDev: Map<string, number>,
  authoritativeOfflineAfterObserved: Set<string>,
): ClusterNode[] {
  return rawNodes.map((raw) => {
    const node = normalizeClusterNode(raw, primaryId, localId);
    const obsAt = observedOnlineAtByDev.get(node.deviceId);
    if (obsAt !== undefined) {
      if (!node.online && obsAt > reqStartedMs) {
        return { ...node, online: true };
      }
      observedOnlineAtByDev.delete(node.deviceId);
      if (!node.online) authoritativeOfflineAfterObserved.add(node.deviceId);
      else authoritativeOfflineAfterObserved.delete(node.deviceId);
    } else if (node.online) {
      authoritativeOfflineAfterObserved.delete(node.deviceId);
    }
    return node;
  });
}

export function filterDesktopComputeNodes(nodes: readonly ClusterNode[]): ClusterNode[] {
  return nodes.filter(
    (n) =>
      n.roleTier >= ROLE_TIER.LAPTOP &&
      n.deviceFormFactor === 'desktop' &&
      n.botCap !== 'control_only',
  );
}

export function resolveNodeHarnessEnabled(
  node: ClusterNode,
  vendor: VendorId,
  localDiag?: { ready?: boolean; status?: string } | null,
): boolean {
  if (node.roleTier < ROLE_TIER.LAPTOP) return false;
  const explicit = node.harnessCaps[vendor];
  if (explicit !== undefined) return explicit.enabled === true;
  if (node.botCap === 'harness_ready') return true;
  if (node.isLocal && localDiag && (localDiag.ready || localDiag.status === 'ok')) return true;
  return false;
}

export function recordPrimarySwitchDiag(
  targetDeviceId: string, mode: 'handover_6407' | 'force_6406', state: string, epochVal: number, fallbackEpoch: number,
): void {
  clientDiagRing.record('CLI_WS', 6, 'PRIMARY_SWITCH', {
    to_dev: targetDeviceId, mode, state: state || 'committed',
    seq: Number.isFinite(epochVal) ? epochVal : fallbackEpoch,
  });
}

export function recordPrimarySwitchFailDiag(
  targetDeviceId: string, mode: 'handover_6407' | 'force_6406', rc: number, errName: string, reason: string,
): void {
  clientDiagRing.record('CLI_WS', 3, 'PRIMARY_SWITCH_FAIL', {
    to_dev: targetDeviceId || 'unknown', mode, rc, err_name: errName, reason,
  });
}

export function resolveOfflinePrimarySwitchOutcome(
  nodes: readonly ClusterNode[],
  status: ClusterStatusInfo,
  targetDeviceId: string,
  mapped: PrimarySwitchErrorInfo,
): { canUpgradeForce: boolean; error: string } {
  const refreshedTarget = nodes.find((n) => n.deviceId === targetDeviceId);
  const refreshedPrimaryOnline = isCurrentPrimaryNodeOnline(nodes, status);
  if (refreshedTarget?.online === true && !refreshedPrimaryOnline && !mapped.isTargetPeerOffline) {
    return { canUpgradeForce: true, error: '当前主设备已离线，可切换为强制接管' };
  }
  return { canUpgradeForce: false, error: '目标电脑已离线，无法设为主设备' };
}

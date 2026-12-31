import { callWorkbenchRpc } from '../../../bindings/actions/workbench_rpc_actions';
import type { NativeLanPeer } from '../../../app/host_platform_adapter';
import type { BotManagedDeviceItem, ClusterNode } from '../../../bindings/cluster.svelte';

export const DEFAULT_MANAGED_SCOPE_MASK = 0x07;

export interface PartitionedComputeNodes {
  primaryNodes: ClusterNode[];
  offlineNodes: ClusterNode[];
}

export interface RemoveOfflineNodeResult {
  ok: boolean;
  removed: boolean;
  deviceId: string;
}

export interface PruneOfflineNodesResult {
  ok: boolean;
  pruned: number;
}

function normalizeNodeDedupKey(node: ClusterNode): string {
  const addrLan = node.addrLan?.trim().toLowerCase() ?? '';
  if (addrLan) return `lan:${addrLan}`;
  const name = node.name.trim().toLowerCase();
  if (name) return `name:${name}`;
  return `id:${node.deviceId}`;
}

function offlineNodeScore(node: ClusterNode): number {
  let score = 0;
  if (node.addrLan) score += 2;
  if (node.name && node.name !== node.deviceId) score += 1;
  return score;
}

function isBetterOfflineCandidate(next: ClusterNode, prev: ClusterNode): boolean {
  const nextSeen = next.lastSeenMs ?? 0;
  const prevSeen = prev.lastSeenMs ?? 0;
  if (nextSeen !== prevSeen) return nextSeen > prevSeen;
  return offlineNodeScore(next) > offlineNodeScore(prev);
}

/**
 * BF-597: Unified single-source predicate for whether a node is the bot's current running host.
 * When `execDeviceId` is empty (standalone mode / newly created bot), falls back to the local node.
 */
export function isCurrentExecNode(
  node: Pick<ClusterNode, 'deviceId' | 'isLocal'>,
  execDeviceId?: string,
): boolean {
  const bound = execDeviceId?.trim() ?? '';
  return bound ? node.deviceId === bound : Boolean(node.isLocal);
}

/**
 * BF-354: Partition desktop compute nodes for BotDevicesTab:
 * - Primary list shows online nodes + local node + the currently bound exec_device_id (even if offline);
 * - Remaining offline nodes are deduplicated by address/hostname/name for the collapsed "Offline Devices" drawer;
 * - Nodes removed in the current session (`hiddenOfflineIds`) are excluded from the offline drawer.
 */
export function partitionComputeNodes(
  nodes: readonly ClusterNode[],
  execDeviceId: string,
  hiddenOfflineIds: ReadonlySet<string>,
): PartitionedComputeNodes {
  const primaryNodes: ClusterNode[] = [];
  const offlineByKey = new Map<string, ClusterNode>();

  for (const node of nodes) {
    const isBound = Boolean(execDeviceId && node.deviceId === execDeviceId);
    if (node.online || node.isLocal || isBound) {
      primaryNodes.push(node);
      continue;
    }
    if (hiddenOfflineIds.has(node.deviceId)) {
      continue;
    }
    const key = normalizeNodeDedupKey(node);
    const prev = offlineByKey.get(key);
    if (!prev || isBetterOfflineCandidate(node, prev)) {
      offlineByKey.set(key, node);
    }
  }

  return {
    primaryNodes,
    offlineNodes: Array.from(offlineByKey.values()),
  };
}

/**
 * BF-354: Remove a single offline device node via core `dev.node.update`.
 */
export async function removeOfflineClusterNode(deviceId: string): Promise<RemoveOfflineNodeResult> {
  const res = await callWorkbenchRpc<{ ok?: boolean; removed?: boolean; device_id?: string }>(
    'dev.node.update',
    { device_id: deviceId, action: 'remove' },
  );
  return {
    ok: res?.ok !== false,
    removed: res?.removed !== false,
    deviceId: typeof res?.device_id === 'string' && res.device_id ? res.device_id : deviceId,
  };
}

/**
 * BF-354: Prune all offline unbound ghost device nodes via core `dev.node.update`.
 */
export async function pruneOfflineClusterNodes(maxAgeMs = 0): Promise<PruneOfflineNodesResult> {
  const res = await callWorkbenchRpc<{ ok?: boolean; pruned?: number }>('dev.node.update', {
    action: 'prune_offline',
    max_age_ms: maxAgeMs,
  });
  const pruned = typeof res?.pruned === 'number' && Number.isFinite(res.pruned) ? res.pruned : 0;
  return {
    ok: res?.ok !== false,
    pruned: Math.max(0, Math.floor(pruned)),
  };
}

/**
 * Build deterministic `6429 bot.managed_devices.set` items for bulk Select-All or Clear.
 * C11 `bf_cluster_bot_managed_devices_set` upserts each submitted entry (omitted items stay unchanged),
 * so Clear MUST explicitly emit `enabled: false` for all selectable / currently managed compute nodes.
 */
export function buildBulkManagedDeviceItems(
  currentItems: readonly BotManagedDeviceItem[],
  selectableNodes: readonly Pick<ClusterNode, 'deviceId'>[],
  knownNodes: readonly Pick<ClusterNode, 'deviceId'>[],
  selectAll: boolean,
  execDeviceId?: string,
): BotManagedDeviceItem[] {
  const existingById = new Map<string, BotManagedDeviceItem>();
  for (const item of currentItems) {
    existingById.set(item.targetDeviceId, item);
  }
  const knownIds = new Set(knownNodes.map((n) => n.deviceId));
  const execId = execDeviceId?.trim() ?? '';
  const orderedIds: string[] = [];
  const seen = new Set<string>();
  const pushId = (id: string) => {
    if (!id || seen.has(id) || (execId && id === execId)) return;
    seen.add(id);
    orderedIds.push(id);
  };

  for (const node of selectableNodes) pushId(node.deviceId);
  for (const item of currentItems) {
    if (knownIds.size === 0 || knownIds.has(item.targetDeviceId)) {
      pushId(item.targetDeviceId);
    }
  }

  return orderedIds.map((deviceId) => {
    const prev = existingById.get(deviceId);
    const scopeMask = prev && prev.scopeMask > 0 ? prev.scopeMask : DEFAULT_MANAGED_SCOPE_MASK;
    if (selectAll) {
      const isSelectable = selectableNodes.some((n) => n.deviceId === deviceId);
      return {
        targetDeviceId: deviceId,
        scopeMask,
        enabled: isSelectable ? true : Boolean(prev?.enabled),
      };
    }
    return {
      targetDeviceId: deviceId,
      scopeMask,
      enabled: false,
    };
  });
}

type SortableLanPeer = NativeLanPeer & {
  readonly online?: boolean;
  readonly platform?: string;
  readonly osLabel?: string;
};

function lanPeerRoleRank(role?: string): number {
  const norm = role?.trim().toLowerCase() ?? '';
  if (norm === 'primary') return 0;
  if (norm === 'standalone') return 1;
  return 2;
}

function isMacLanPeer(peer: SortableLanPeer): boolean {
  const hint = `${peer.osLabel ?? ''} ${peer.platform ?? ''} ${peer.deviceName ?? ''}`.toLowerCase();
  return hint.includes('mac') || hint.includes('darwin');
}

/**
 * Deterministic primary-first LAN peer sort independent of mDNS arrival order:
 * 1) role: primary < standalone < follower/other
 * 2) online: online (default true) < offline (explicit false)
 * 3) macOS primary preference (mac/darwin before other OSes within same role & online state)
 * 4) lexicographical deviceName (case-insensitive), then host, then port.
 */
export function sortLanPeersPrimaryFirst<T extends NativeLanPeer>(peers: readonly T[]): T[] {
  return [...peers].sort((a, b) => {
    const roleDiff = lanPeerRoleRank(a.role) - lanPeerRoleRank(b.role);
    if (roleDiff !== 0) return roleDiff;

    const aOnline = (a as SortableLanPeer).online === false ? 1 : 0;
    const bOnline = (b as SortableLanPeer).online === false ? 1 : 0;
    if (aOnline !== bOnline) return aOnline - bOnline;

    const aMac = isMacLanPeer(a as SortableLanPeer) ? 0 : 1;
    const bMac = isMacLanPeer(b as SortableLanPeer) ? 0 : 1;
    if (aMac !== bMac) return aMac - bMac;

    const nameDiff = (a.deviceName || '').localeCompare(b.deviceName || '', 'en', {
      sensitivity: 'base',
    });
    if (nameDiff !== 0) return nameDiff;

    const hostDiff = (a.host || '').localeCompare(b.host || '', 'en');
    if (hostDiff !== 0) return hostDiff;

    return (a.port || 41689) - (b.port || 41689);
  });
}

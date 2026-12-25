import { rpcClient } from '../../rpc/client';
import type { ClusterNode } from '../../stores/cluster.svelte';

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
  const res = await rpcClient.call<{ ok?: boolean; removed?: boolean; device_id?: string }>(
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
  const res = await rpcClient.call<{ ok?: boolean; pruned?: number }>('dev.node.update', {
    action: 'prune_offline',
    max_age_ms: maxAgeMs,
  });
  const pruned = typeof res?.pruned === 'number' && Number.isFinite(res.pruned) ? res.pruned : 0;
  return {
    ok: res?.ok !== false,
    pruned: Math.max(0, Math.floor(pruned)),
  };
}

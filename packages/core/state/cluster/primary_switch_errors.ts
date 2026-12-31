/**
 * Pure L1 cluster primary-switch error mapping & TOPIC_DEV push classification.
 */
import { BF_ERRORS } from '../../protocol';
import { RpcError } from '../../transport';

const TOPOLOGY_EVENTS: ReadonlySet<string> = new Set([
  'node_online', 'node_offline', 'node_updated', 'peer_online', 'peer_connected', 'node_reconnected',
  'dev.node.updated', 'dev.node.removed', 'topology_changed', 'role_changed', 'primary_changed', 'cua_lease_changed',
]);

export interface TopicDevClusterPushClassification {
  isClusterRoleChanged: boolean; isHandoverRollback: boolean; isTopologyEvent: boolean;
  targetDeviceId: string; reason: string;
}

export function classifyTopicDevClusterPush(
  payload: Record<string, unknown> | null | undefined,
): TopicDevClusterPushClassification {
  if (!payload || typeof payload !== 'object') {
    return { isClusterRoleChanged: false, isHandoverRollback: false, isTopologyEvent: false, targetDeviceId: '', reason: '' };
  }
  const ev = String(payload.event ?? payload.action ?? '').trim().toLowerCase();
  const isClusterRoleChanged = ev === 'cluster_role_changed' || (typeof payload.role === 'string' && typeof payload.primary === 'string' && payload.cluster_epoch !== undefined);
  const isHandoverRollback = ev === 'handover_rollback' || (typeof payload.reason === 'string' && typeof payload.target_device_id === 'string' && payload.role === undefined);
  const isTopologyEvent = !isClusterRoleChanged && !isHandoverRollback && (TOPOLOGY_EVENTS.has(ev) || (typeof payload.device_id === 'string' && payload.online !== undefined));
  return {
    isClusterRoleChanged, isHandoverRollback, isTopologyEvent,
    targetDeviceId: typeof payload.target_device_id === 'string' ? payload.target_device_id : '',
    reason: typeof payload.reason === 'string' ? payload.reason : '',
  };
}

export interface PrimarySwitchErrorInfo {
  message: string; code: number; errorName: string;
  isOfflineCode: boolean; isTargetPeerOffline: boolean; isStaleEpoch: boolean;
}

const DM_MSGS: Readonly<Record<string, string>> = {
  DM_FAILD: '主设备切换未能完成，请检查设备连接后重试',
  DM_INVALID: '目标设备参数无效，无法设为主设备',
  DM_NOT_FOUND: '未找到目标设备，请刷新设备列表后重试',
  DM_TIMEOUT: '切换主设备超时，请检查集群网络后重试',
  DM_PERM: '当前设备无权执行主设备切换操作',
};
const DM_CODES: Readonly<Record<number, string>> = {
  [-100000]: DM_MSGS.DM_FAILD, [-100001]: DM_MSGS.DM_INVALID, [-100003]: DM_MSGS.DM_NOT_FOUND,
  [-100007]: DM_MSGS.DM_TIMEOUT, [-100008]: DM_MSGS.DM_PERM,
};

export function mapPrimarySwitchError(err: unknown): PrimarySwitchErrorInfo {
  const isRpc = err instanceof RpcError;
  const rec = err && typeof err === 'object' ? (err as Record<string, unknown>) : null;
  const code = isRpc ? err.code : typeof rec?.code === 'number' && Number.isFinite(rec.code) ? rec.code : -1;
  const errorName = isRpc ? (err.errorName ?? '').trim() : typeof rec?.errorName === 'string' ? rec.errorName.trim() : '';
  const rawMsg = isRpc ? err.message : typeof rec?.message === 'string' ? rec.message : typeof err === 'string' ? err : '';
  const mk = (message: string, fallbackName: string, extra?: Partial<PrimarySwitchErrorInfo>): PrimarySwitchErrorInfo => ({
    message, code, errorName: errorName || fallbackName,
    isOfflineCode: false, isTargetPeerOffline: false, isStaleEpoch: false, ...extra,
  });
  if (code === BF_ERRORS.BF_CLUSTER_E_CAP_UNSUPPORTED || errorName === 'BF_CLUSTER_E_CAP_UNSUPPORTED') return mk('该设备不支持作为集群主设备', 'BF_CLUSTER_E_CAP_UNSUPPORTED');
  if (code === BF_ERRORS.BF_CLUSTER_E_BOT_BUSY || errorName === 'BF_CLUSTER_E_BOT_BUSY') return mk('当前有正在执行的任务轮次尚未排空，请稍后重试', 'BF_CLUSTER_E_BOT_BUSY');
  if (code === BF_ERRORS.BF_CLUSTER_E_STALE_EPOCH || errorName === 'BF_CLUSTER_E_STALE_EPOCH') return mk('集群状态已变更，已自动刷新最新设备列表', 'BF_CLUSTER_E_STALE_EPOCH', { isStaleEpoch: true });
  if (code === BF_ERRORS.BF_CLUSTER_E_DEVICE_OFFLINE || errorName === 'BF_CLUSTER_E_DEVICE_OFFLINE') {
    return mk('目标电脑已离线，无法设为主设备', 'BF_CLUSTER_E_DEVICE_OFFLINE', { isOfflineCode: true, isTargetPeerOffline: /target_peer_offline/i.test(rawMsg) });
  }
  if (errorName && DM_MSGS[errorName]) return mk(DM_MSGS[errorName], errorName);
  if (DM_CODES[code]) return mk(DM_CODES[code], 'DM_ERR');
  return mk('切换主设备失败，请检查设备连接后重试', 'PRIMARY_SWITCH_FAILED');
}

import { BF_ERRORS } from '../gen/rpc.gen';
import type { VendorId } from '../gen/vendors.gen';
import { ROLE_TIER, type ClusterRole, type DeviceFormFactor, type RoleTier } from '../gen/wire.gen';
import { RpcError } from '../rpc/client';
import { hostBridge, isControlOnlyHost } from '../rpc/host_bridge';

export type NodeBotCap = 'harness_ready' | 'managed_only' | 'control_only';

export interface NodeHarnessCap {
  enabled: boolean;
  version?: string;
  binName?: string;
}

export interface ClusterNode {
  deviceId: string;
  name: string;
  deviceName?: string;
  hostname?: string;
  model?: string;
  platform?: string;
  deviceType?: string;
  arch?: string;
  osLabel: string;
  deviceFormFactor: DeviceFormFactor;
  roleTier: RoleTier;
  online: boolean;
  isMetered?: boolean;
  rttMs: number;
  isLocal: boolean;
  isPrimary: boolean;
  remoteControlAllowed: boolean;
  headless?: boolean;
  botCap?: NodeBotCap;
  canRunBot?: boolean;
  vendorReady?: boolean;
  isExecDevice?: boolean;
  isManaged?: boolean;
  scopeMask?: number;
  addrLan?: string;
  lastSeenMs?: number;
  harnessCaps: Partial<Record<VendorId, NodeHarnessCap>>;
}

export interface BotManagedDeviceItem {
  targetDeviceId: string;
  scopeMask: number;
  enabled: boolean;
}

export interface ClusterStatusInfo {
  role: ClusterRole;
  epoch: number;
  primaryDeviceId: string;
  localDeviceId: string;
  primaryDeviceName: string;
  electionPolicy: 'auto_priority' | 'preferred' | 'manual_only';
  preferredPrimaryId: string;
  failoverTimeoutSec: number;
  handoverState: string;
  localRoleTier: RoleTier;
  meteredNetworkLimit: boolean;
  relayBwLimitKbps: number;
  remoteControlEnabled: boolean;
  activeRemoteSessions: number;
  allowlist: Array<{ deviceId: string; name: string; trusted: boolean }>;
}

export interface CuaLeaseStatus {
  holderDeviceId: string | null;
  holderName: string | null;
  active: boolean;
  expiresAtMs: number;
}

export interface CuaAuditEntry {
  id: number;
  botId: number;
  targetDeviceId: string;
  action: string;
  status: string;
  tsMs: number;
}

export type ExecSwitchMode = 'reject' | 'wait_idle' | 'stop_now';

function formatNodeDisplayName(rawName: unknown, deviceId: string, isLocal: boolean): string {
  const s = typeof rawName === 'string' ? rawName.trim() : '';
  if (!s || s === 'dev_local' || (isLocal && s === deviceId && /^dev_local$/i.test(deviceId))) {
    if (isLocal || deviceId === 'dev_local') {
      return isControlOnlyHost() ? '当前连接电脑' : '本机电脑';
    }
    return deviceId || '未命名设备';
  }
  return s;
}

function formatNodeOsLabel(rawOs: unknown, isLocal: boolean): string {
  const s = typeof rawOs === 'string' ? rawOs.trim() : '';
  if (s && s.toLowerCase() !== 'desktop') return s;
  if (isLocal && !isControlOnlyHost()) {
    const style = hostBridge.windowChromeStyle;
    if (style === 'mac') return 'macOS';
    if (style === 'win') return 'Windows';
    if (typeof navigator !== 'undefined' && /Mac/i.test(navigator.platform || navigator.userAgent)) {
      return 'macOS';
    }
    return '桌面端';
  }
  return '桌面端';
}

export function formatDeviceLabel(deviceId: string | undefined, boundNode?: ClusterNode): string {
  if (boundNode?.name) return boundNode.name;
  const trimmed = (deviceId ?? '').trim();
  if (!trimmed || trimmed === 'dev_local') {
    return isControlOnlyHost() ? '当前连接电脑' : '本机电脑';
  }
  return trimmed;
}

function parseSingleHarnessEntry(entry: unknown): NodeHarnessCap | null {
  if (typeof entry === 'boolean') return { enabled: entry };
  if (typeof entry === 'string') {
    const v = entry.trim();
    return v ? { enabled: true, version: v } : { enabled: true };
  }
  if (!entry || typeof entry !== 'object') return null;
  const r = entry as Record<string, unknown>;
  const statusStr = typeof r.status === 'string' ? r.status.trim().toLowerCase() : '';
  const enabled =
    r.enabled !== undefined
      ? Boolean(r.enabled)
      : statusStr
        ? statusStr === 'ok' || statusStr === 'verified' || statusStr === 'ready'
        : true;
  const verRaw = r.version;
  const version = typeof verRaw === 'string' && verRaw.trim() ? verRaw.trim() : undefined;
  const binRaw = r.binName ?? r.bin_name ?? r.bin ?? r.cli ?? r.exe_name;
  const binName = typeof binRaw === 'string' && binRaw.trim() ? binRaw.trim() : undefined;
  return {
    enabled,
    ...(version ? { version } : {}),
    ...(binName ? { binName } : {}),
  };
}

export function parseHarnessCaps(
  raw: Record<string, unknown>,
): Partial<Record<VendorId, NodeHarnessCap>> {
  const out: Partial<Record<VendorId, NodeHarnessCap>> = {};
  const ingestObjectMap = (obj: Record<string, unknown>): void => {
    for (const [k, v] of Object.entries(obj)) {
      const key = k.trim();
      if (!key) continue;
      const cap = parseSingleHarnessEntry(v);
      if (cap) out[key as VendorId] = cap;
    }
  };
  const ingestArray = (arr: unknown[]): void => {
    for (const item of arr) {
      if (typeof item === 'string') {
        const key = item.trim();
        if (key) out[key as VendorId] = { enabled: true, binName: key };
        continue;
      }
      if (!item || typeof item !== 'object') continue;
      const rec = item as Record<string, unknown>;
      const key = String(rec.vendor ?? rec.id ?? rec.name ?? '').trim();
      if (!key) continue;
      const cap = parseSingleHarnessEntry(rec);
      if (cap) out[key as VendorId] = cap;
    }
  };

  let parsedFromJson: unknown = undefined;
  if (typeof raw.harnesses_json === 'string' && raw.harnesses_json.trim()) {
    try {
      parsedFromJson = JSON.parse(raw.harnesses_json);
    } catch {
      parsedFromJson = undefined;
    }
  }
  for (const candidate of [parsedFromJson, raw.harnesses, raw.harness_caps, raw.harnessCaps]) {
    if (Array.isArray(candidate)) ingestArray(candidate);
    else if (candidate && typeof candidate === 'object') {
      ingestObjectMap(candidate as Record<string, unknown>);
    }
  }
  return out;
}

export function normalizeClusterNode(
  raw: Record<string, unknown>,
  primaryId: string,
  localId: string,
): ClusterNode {
  const deviceId = String(raw.deviceId ?? raw.device_id ?? '');
  const roleTier = Number(raw.roleTier ?? raw.role_tier ?? ROLE_TIER.LAPTOP) as RoleTier;
  const formFactor = String(
    raw.deviceFormFactor ??
      raw.device_form_factor ??
      (roleTier <= ROLE_TIER.PORTABLE_CTRL ? 'phone' : 'desktop'),
  ) as DeviceFormFactor;
  const harnessCaps = parseHarnessCaps(raw);
  const hasEnabledHarness = Object.values(harnessCaps).some((c) => c?.enabled === true);
  const botCapRaw = raw.botCap ?? raw.bot_cap;
  const botCap: NodeBotCap | undefined =
    botCapRaw === 'harness_ready' || botCapRaw === 'managed_only' || botCapRaw === 'control_only'
      ? botCapRaw
      : hasEnabledHarness && roleTier >= ROLE_TIER.LAPTOP
        ? 'harness_ready'
        : undefined;
  const isLocal = Boolean(
    raw.isLocal ?? ((localId !== '' && deviceId === localId) || deviceId === 'dev_local'),
  );
  const addrLanRaw = raw.addr_lan ?? raw.addrLan;
  const addrLan = typeof addrLanRaw === 'string' && addrLanRaw.trim() ? addrLanRaw.trim() : undefined;
  const lastSeenRaw = Number(raw.last_seen_ms ?? raw.lastSeenMs ?? 0);
  const lastSeenMs = Number.isFinite(lastSeenRaw) && lastSeenRaw > 0 ? lastSeenRaw : undefined;
  const pickStr = (...vals: unknown[]): string | undefined => {
    for (const v of vals) {
      if (typeof v === 'string' && v.trim()) return v.trim();
    }
    return undefined;
  };
  const deviceName = pickStr(raw.deviceName, raw.device_name, raw.name);
  const hostname = pickStr(raw.hostname, raw.host_name, raw.hostName);
  const model = pickStr(raw.model, raw.hw_model, raw.hardware_model);
  const platform = pickStr(raw.platform, raw.os);
  const deviceType = pickStr(raw.deviceType, raw.device_type);
  const arch = pickStr(raw.arch);

  const rawCanRunBot = raw.can_run_bot ?? raw.canRunBot;
  const canRunBot =
    typeof rawCanRunBot === 'boolean'
      ? rawCanRunBot
      : roleTier >= ROLE_TIER.LAPTOP &&
        formFactor === 'desktop' &&
        botCap !== 'control_only' &&
        botCap !== 'managed_only';
  const rawVendorReady = raw.vendor_ready ?? raw.vendorReady;
  const vendorReady =
    typeof rawVendorReady === 'boolean' ? rawVendorReady : undefined;

  return {
    deviceId,
    name: formatNodeDisplayName(raw.name, deviceId, isLocal),
    ...(deviceName ? { deviceName } : {}),
    ...(hostname ? { hostname } : {}),
    ...(model ? { model } : {}),
    ...(platform ? { platform } : {}),
    ...(deviceType ? { deviceType } : {}),
    ...(arch ? { arch } : {}),
    osLabel: formatNodeOsLabel(raw.osLabel ?? raw.os, isLocal),
    deviceFormFactor: formFactor,
    roleTier,
    online: Boolean(raw.online),
    isMetered: Boolean(raw.isMetered ?? raw.is_metered),
    rttMs: Number(raw.rttMs ?? raw.rtt_ms ?? 0),
    isLocal,
    isPrimary: Boolean(raw.isPrimary ?? (primaryId !== '' && deviceId === primaryId)),
    remoteControlAllowed: Boolean(raw.remoteControlAllowed ?? raw.allow_desktop_takeover ?? true),
    headless: Boolean(raw.headless),
    botCap,
    canRunBot,
    ...(vendorReady !== undefined ? { vendorReady } : {}),
    isExecDevice: Boolean(raw.isExecDevice ?? raw.is_exec_device),
    isManaged: Boolean(raw.isManaged ?? raw.is_managed),
    scopeMask: Number(raw.scopeMask ?? raw.scope_mask ?? 0x07),
    ...(addrLan ? { addrLan } : {}),
    ...(lastSeenMs !== undefined ? { lastSeenMs } : {}),
    harnessCaps,
  };
}

export function mapExecSwitchError(err: unknown, vendor: VendorId): string {
  if (err instanceof RpcError) {
    switch (err.code) {
      case BF_ERRORS.BF_CLUSTER_E_HARNESS_NOT_ENABLED:
        return `目标电脑未安装或未启用 ${vendor} AI 引擎，无法切为主运行设备。`;
      case BF_ERRORS.BF_CLUSTER_E_DEVICE_OFFLINE:
        return '目标电脑当前离线，请待其上线后重试。';
      case BF_ERRORS.BF_CLUSTER_E_STALE_EPOCH:
        return '该 Bot 的运行电脑已被其他端或管理 Bot 修改，已为你刷新最新状态。';
      case BF_ERRORS.BF_CLUSTER_E_BOT_BUSY:
        return '该 Bot 正在执行轮次，请选择等待本轮结束或立即停止并切换。';
      case BF_ERRORS.BF_CLUSTER_E_NOT_MANAGED:
        return '目标电脑未在该 Bot 纳管可用设备清单内，跨机执行已被拦截。';
      default:
        if (err.errorName === 'DM_INVALID') {
          return '手机与平板仅作控制端，不可作为 Bot 运行电脑。';
        }
        return err.message;
    }
  }
  return err instanceof Error ? err.message : '切换主运行设备失败';
}

const MOBILE_OS_RE = /\b(?:ios|ipados|android)\b/i;

export function canSetNodeAsPrimary(
  node: ClusterNode,
  status: Pick<ClusterStatusInfo, 'primaryDeviceId'>,
): boolean {
  if (!node.deviceId || !node.online) return false;
  if (node.roleTier < ROLE_TIER.LAPTOP) return false;
  if (node.deviceFormFactor !== 'desktop') return false;
  if (node.botCap === 'control_only') return false;
  // S3 P2-2: check both node.platform and node.osLabel so iOS/iPadOS/Android nodes are reliably excluded.
  const osMeta = `${node.platform ?? ''} ${node.osLabel ?? ''}`;
  if (MOBILE_OS_RE.test(osMeta)) return false;
  if (node.isPrimary) return false;
  if (status.primaryDeviceId && node.deviceId === status.primaryDeviceId) return false;
  return true;
}

export function isCurrentPrimaryNodeOnline(
  nodes: readonly ClusterNode[],
  status: Pick<ClusterStatusInfo, 'role' | 'primaryDeviceId'>,
): boolean {
  const primaryNode = nodes.find(
    (n) => n.isPrimary || (status.primaryDeviceId !== '' && n.deviceId === status.primaryDeviceId),
  );
  if (primaryNode) return primaryNode.online === true;
  return status.role === 'PRIMARY' || status.role === 'STANDALONE';
}

const TOPOLOGY_EVENTS = new Set([
  'node_online',
  'node_offline',
  'node_updated',
  'peer_online',
  'peer_connected',
  'node_reconnected',
  'dev.node.updated',
  'dev.node.removed',
  'topology_changed',
  'role_changed',
  'primary_changed',
  'cua_lease_changed',
]);

export interface TopicDevClusterPushClassification {
  isClusterRoleChanged: boolean;
  isHandoverRollback: boolean;
  isTopologyEvent: boolean;
  targetDeviceId: string;
  reason: string;
}

export function classifyTopicDevClusterPush(
  payload: Record<string, unknown> | null | undefined,
): TopicDevClusterPushClassification {
  if (!payload || typeof payload !== 'object') {
    return {
      isClusterRoleChanged: false,
      isHandoverRollback: false,
      isTopologyEvent: false,
      targetDeviceId: '',
      reason: '',
    };
  }
  const ev = String(payload.event ?? payload.action ?? '').trim().toLowerCase();
  const hasStructuralRole =
    typeof payload.role === 'string' &&
    typeof payload.primary === 'string' &&
    payload.cluster_epoch !== undefined;
  const isClusterRoleChanged = ev === 'cluster_role_changed' || hasStructuralRole;
  const hasStructuralRollback =
    typeof payload.reason === 'string' &&
    typeof payload.target_device_id === 'string' &&
    payload.role === undefined;
  const isHandoverRollback = ev === 'handover_rollback' || hasStructuralRollback;
  const hasStructuralTopology =
    typeof payload.device_id === 'string' && payload.online !== undefined;
  const isTopologyEvent =
    !isClusterRoleChanged &&
    !isHandoverRollback &&
    (TOPOLOGY_EVENTS.has(ev) || hasStructuralTopology);
  return {
    isClusterRoleChanged,
    isHandoverRollback,
    isTopologyEvent,
    targetDeviceId: typeof payload.target_device_id === 'string' ? payload.target_device_id : '',
    reason: typeof payload.reason === 'string' ? payload.reason : '',
  };
}

export interface PrimarySwitchErrorInfo {
  message: string;
  code: number;
  errorName: string;
  isOfflineCode: boolean;
  isTargetPeerOffline: boolean;
  isStaleEpoch: boolean;
}

const PRIMARY_SWITCH_DM_MESSAGES: Readonly<Record<string, string>> = {
  DM_FAILD: '主设备切换未能完成，请检查设备连接后重试',
  DM_INVALID: '目标设备参数无效，无法设为主设备',
  DM_NOT_FOUND: '未找到目标设备，请刷新设备列表后重试',
  DM_TIMEOUT: '切换主设备超时，请检查集群网络后重试',
  DM_PERM: '当前设备无权执行主设备切换操作',
};

const PRIMARY_SWITCH_DM_CODES: Readonly<Record<number, string>> = {
  [-100000]: PRIMARY_SWITCH_DM_MESSAGES.DM_FAILD,
  [-100001]: PRIMARY_SWITCH_DM_MESSAGES.DM_INVALID,
  [-100003]: PRIMARY_SWITCH_DM_MESSAGES.DM_NOT_FOUND,
  [-100007]: PRIMARY_SWITCH_DM_MESSAGES.DM_TIMEOUT,
  [-100008]: PRIMARY_SWITCH_DM_MESSAGES.DM_PERM,
};

export function mapPrimarySwitchError(err: unknown): PrimarySwitchErrorInfo {
  const isRpc = err instanceof RpcError;
  const rec = err && typeof err === 'object' ? (err as Record<string, unknown>) : null;
  const code = isRpc
    ? err.code
    : typeof rec?.code === 'number' && Number.isFinite(rec.code)
      ? rec.code
      : -1;
  const errorName = isRpc
    ? (err.errorName ?? '').trim()
    : typeof rec?.errorName === 'string'
      ? rec.errorName.trim()
      : '';
  const rawMsg = isRpc
    ? err.message
    : typeof rec?.message === 'string'
      ? rec.message
      : typeof err === 'string'
        ? err
        : '';
  const isTargetPeerOffline = /target_peer_offline/i.test(rawMsg);

  if (code === BF_ERRORS.BF_CLUSTER_E_CAP_UNSUPPORTED || errorName === 'BF_CLUSTER_E_CAP_UNSUPPORTED') {
    return {
      message: '该设备不支持作为集群主设备',
      code,
      errorName: errorName || 'BF_CLUSTER_E_CAP_UNSUPPORTED',
      isOfflineCode: false,
      isTargetPeerOffline: false,
      isStaleEpoch: false,
    };
  }
  if (code === BF_ERRORS.BF_CLUSTER_E_BOT_BUSY || errorName === 'BF_CLUSTER_E_BOT_BUSY') {
    return {
      message: '当前有正在执行的任务轮次尚未排空，请稍后重试',
      code,
      errorName: errorName || 'BF_CLUSTER_E_BOT_BUSY',
      isOfflineCode: false,
      isTargetPeerOffline: false,
      isStaleEpoch: false,
    };
  }
  if (code === BF_ERRORS.BF_CLUSTER_E_STALE_EPOCH || errorName === 'BF_CLUSTER_E_STALE_EPOCH') {
    return {
      message: '集群状态已变更，已自动刷新最新设备列表',
      code,
      errorName: errorName || 'BF_CLUSTER_E_STALE_EPOCH',
      isOfflineCode: false,
      isTargetPeerOffline: false,
      isStaleEpoch: true,
    };
  }
  if (code === BF_ERRORS.BF_CLUSTER_E_DEVICE_OFFLINE || errorName === 'BF_CLUSTER_E_DEVICE_OFFLINE') {
    return {
      message: '目标电脑已离线，无法设为主设备',
      code,
      errorName: errorName || 'BF_CLUSTER_E_DEVICE_OFFLINE',
      isOfflineCode: true,
      isTargetPeerOffline,
      isStaleEpoch: false,
    };
  }
  if (errorName && PRIMARY_SWITCH_DM_MESSAGES[errorName]) {
    return {
      message: PRIMARY_SWITCH_DM_MESSAGES[errorName],
      code,
      errorName,
      isOfflineCode: false,
      isTargetPeerOffline: false,
      isStaleEpoch: false,
    };
  }
  if (PRIMARY_SWITCH_DM_CODES[code]) {
    return {
      message: PRIMARY_SWITCH_DM_CODES[code],
      code,
      errorName: errorName || 'DM_ERR',
      isOfflineCode: false,
      isTargetPeerOffline: false,
      isStaleEpoch: false,
    };
  }
  return {
    message: '切换主设备失败，请检查设备连接后重试',
    code,
    errorName: errorName || 'PRIMARY_SWITCH_FAILED',
    isOfflineCode: false,
    isTargetPeerOffline,
    isStaleEpoch: false,
  };
}

import { BF_ERRORS, ROLE_TIER, type ClusterRole, type DeviceFormFactor, type RoleTier, type VendorId } from '@botflow/core/protocol';
import {
  classifyTopicDevClusterPush, mapPrimarySwitchError,
  type PrimarySwitchErrorInfo, type TopicDevClusterPushClassification,
} from '@botflow/core/state/cluster';
import { RpcError } from '../rpc/client';
import { hostBridge, isControlOnlyHost } from '../rpc/host_bridge';

export { classifyTopicDevClusterPush, mapPrimarySwitchError, type PrimarySwitchErrorInfo, type TopicDevClusterPushClassification };
export type NodeBotCap = 'harness_ready' | 'managed_only' | 'control_only';
export type NodeConnectionState = 'online' | 'degraded' | 'offline' | 'cooldown';
export interface NodeHarnessCap { enabled: boolean; version?: string; binName?: string }
export interface NodeCapabilities { canExec: boolean; canRemoteDesk: boolean; canVoiceProxy: boolean; canCua: boolean }
export interface NodeVendorState { vendor: string; enabled: boolean; status: string; cooldownRemainingMs: number }
export interface ClusterNode {
  deviceId: string; name: string; deviceName?: string; hostname?: string; model?: string; platform?: string;
  deviceType?: string; arch?: string; osLabel: string; deviceFormFactor: DeviceFormFactor; roleTier: RoleTier;
  online: boolean; connectionState?: NodeConnectionState; isMetered?: boolean; rttMs: number;
  isLocal: boolean; isPrimary: boolean; remoteControlAllowed: boolean; headless?: boolean;
  botCap?: NodeBotCap; canRunBot?: boolean; vendorReady?: boolean; capabilities?: NodeCapabilities;
  vendorStates?: NodeVendorState[]; isExecDevice?: boolean; isManaged?: boolean; scopeMask?: number;
  addrLan?: string; lastSeenMs?: number; harnessCaps: Partial<Record<VendorId, NodeHarnessCap>>;
}
export interface BotManagedDeviceItem { targetDeviceId: string; scopeMask: number; enabled: boolean }
export interface ClusterStatusInfo {
  role: ClusterRole; epoch: number; primaryDeviceId: string; localDeviceId: string; primaryDeviceName: string;
  electionPolicy: 'auto_priority' | 'preferred' | 'manual_only'; preferredPrimaryId: string; failoverTimeoutSec: number;
  handoverState: string; localRoleTier: RoleTier; meteredNetworkLimit: boolean; relayBwLimitKbps: number;
  remoteControlEnabled: boolean; activeRemoteSessions: number; allowlist: Array<{ deviceId: string; name: string; trusted: boolean }>;
}
export interface CuaLeaseStatus { holderDeviceId: string | null; holderName: string | null; active: boolean; expiresAtMs: number }
export interface CuaAuditEntry { id: number; botId: number; targetDeviceId: string; action: string; status: string; tsMs: number }
export type ExecSwitchMode = 'reject' | 'wait_idle' | 'stop_now';

const pickStr = (...vals: unknown[]): string | undefined => {
  for (const v of vals) if (typeof v === 'string' && v.trim()) return v.trim();
  return undefined;
};
function formatNodeOsLabel(rawOs: unknown, isLocal: boolean): string {
  const s = typeof rawOs === 'string' ? rawOs.trim() : '';
  if (s && s.toLowerCase() !== 'desktop') return s;
  if (isLocal && !isControlOnlyHost()) {
    if (hostBridge.windowChromeStyle === 'mac') return 'macOS';
    if (hostBridge.windowChromeStyle === 'win') return 'Windows';
    if (typeof navigator !== 'undefined' && /Mac/i.test(navigator.platform || navigator.userAgent)) return 'macOS';
  }
  return '桌面端';
}
export function formatDeviceLabel(deviceId: string | undefined, boundNode?: ClusterNode): string {
  if (boundNode?.name) return boundNode.name;
  const trimmed = (deviceId ?? '').trim();
  return !trimmed || trimmed === 'dev_local' ? (isControlOnlyHost() ? '当前连接电脑' : '本机电脑') : trimmed;
}
function parseSingleHarnessEntry(entry: unknown): NodeHarnessCap | null {
  if (typeof entry === 'boolean') return { enabled: entry };
  if (typeof entry === 'string') return entry.trim() ? { enabled: true, version: entry.trim() } : { enabled: true };
  if (!entry || typeof entry !== 'object') return null;
  const r = entry as Record<string, unknown>;
  const st = typeof r.status === 'string' ? r.status.trim().toLowerCase() : '';
  const enabled = r.enabled !== undefined ? Boolean(r.enabled) : st ? (st === 'ok' || st === 'verified' || st === 'ready') : true;
  const version = pickStr(r.version);
  const binName = pickStr(r.binName, r.bin_name, r.bin, r.cli, r.exe_name);
  return { enabled, ...(version ? { version } : {}), ...(binName ? { binName } : {}) };
}
export function parseHarnessCaps(raw: Record<string, unknown>): Partial<Record<VendorId, NodeHarnessCap>> {
  const out: Partial<Record<VendorId, NodeHarnessCap>> = {};
  let parsedJson: unknown;
  if (typeof raw.harnesses_json === 'string' && raw.harnesses_json.trim()) {
    try { parsedJson = JSON.parse(raw.harnesses_json); } catch { parsedJson = undefined; }
  }
  for (const cand of [parsedJson, raw.harnesses, raw.harness_caps, raw.harnessCaps, raw.vendor_states]) {
    if (Array.isArray(cand)) {
      for (const item of cand) {
        if (typeof item === 'string' && item.trim()) out[item.trim() as VendorId] = { enabled: true, binName: item.trim() };
        else if (item && typeof item === 'object') {
          const rec = item as Record<string, unknown>;
          const key = String(rec.vendor ?? rec.id ?? rec.name ?? '').trim();
          const cap = key ? parseSingleHarnessEntry(rec) : null;
          if (cap) out[key as VendorId] = cap;
        }
      }
    } else if (cand && typeof cand === 'object') {
      for (const [k, v] of Object.entries(cand as Record<string, unknown>)) {
        const cap = k.trim() ? parseSingleHarnessEntry(v) : null;
        if (cap) out[k.trim() as VendorId] = cap;
      }
    }
  }
  return out;
}
export function normalizeClusterNode(raw: Record<string, unknown>, primaryId: string, localId: string): ClusterNode {
  const deviceId = String(raw.deviceId ?? raw.device_id ?? '');
  const roleTier = Number(raw.roleTier ?? raw.role_tier ?? ROLE_TIER.LAPTOP) as RoleTier;
  const formFactor = String(raw.deviceFormFactor ?? raw.device_form_factor ?? (roleTier <= ROLE_TIER.PORTABLE_CTRL ? 'phone' : 'desktop')) as DeviceFormFactor;
  const harnessCaps = parseHarnessCaps(raw);
  const botCapRaw = raw.botCap ?? raw.bot_cap;
  const botCap: NodeBotCap | undefined = botCapRaw === 'harness_ready' || botCapRaw === 'managed_only' || botCapRaw === 'control_only'
    ? botCapRaw : Object.values(harnessCaps).some((c) => c?.enabled === true) && roleTier >= ROLE_TIER.LAPTOP ? 'harness_ready' : undefined;
  const isLocal = Boolean(raw.is_local ?? raw.isLocal ?? ((localId !== '' && deviceId === localId) || deviceId === 'dev_local'));
  const isPrimary = Boolean(raw.is_primary ?? raw.isPrimary ?? (primaryId !== '' && deviceId === primaryId));
  const rawName = pickStr(raw.name);
  const name = !rawName || rawName === 'dev_local' || (isLocal && rawName === deviceId && /^dev_local$/i.test(deviceId))
    ? (isLocal || deviceId === 'dev_local' ? (isControlOnlyHost() ? '当前连接电脑' : '本机电脑') : deviceId || '未命名设备') : rawName;
  const csRaw = typeof raw.connection_state === 'string' ? raw.connection_state.trim().toLowerCase() : '';
  const connectionState: NodeConnectionState | undefined = csRaw === 'online' || csRaw === 'degraded' || csRaw === 'offline' || csRaw === 'cooldown' ? csRaw : undefined;
  const online = typeof raw.online === 'boolean' ? raw.online : connectionState ? (connectionState === 'online' || connectionState === 'degraded') : Boolean(raw.online);
  const capsRec = raw.capabilities && typeof raw.capabilities === 'object' ? (raw.capabilities as Record<string, unknown>) : null;
  const capabilities: NodeCapabilities | undefined = capsRec ? {
    canExec: Boolean(capsRec.can_exec ?? capsRec.canExec), canRemoteDesk: Boolean(capsRec.can_remote_desk ?? capsRec.canRemoteDesk),
    canVoiceProxy: Boolean(capsRec.can_voice_proxy ?? capsRec.canVoiceProxy), canCua: Boolean(capsRec.can_cua ?? capsRec.canCua),
  } : undefined;
  const vendorStates: NodeVendorState[] | undefined = Array.isArray(raw.vendor_states)
    ? (raw.vendor_states as Record<string, unknown>[]).filter((v) => v && typeof v === 'object' && typeof v.vendor === 'string').map((v) => ({
        vendor: String(v.vendor).trim(), enabled: Boolean(v.enabled), status: String(v.status ?? ''),
        cooldownRemainingMs: Math.max(0, Number(v.cooldown_remaining_ms ?? 0) || 0),
      })) : undefined;
  const rawCanRunBot = raw.can_run_bot ?? raw.canRunBot;
  const canRunBot = typeof rawCanRunBot === 'boolean' ? rawCanRunBot : capabilities ? capabilities.canExec
    : roleTier >= ROLE_TIER.LAPTOP && formFactor === 'desktop' && botCap !== 'control_only' && botCap !== 'managed_only';
  const rawVendorReady = raw.vendor_ready ?? raw.vendorReady;
  const lastSeenRaw = Number(raw.last_seen_ms ?? raw.lastSeenMs ?? 0);
  const opt = {
    addrLan: pickStr(raw.addr_lan, raw.addrLan), deviceName: pickStr(raw.deviceName, raw.device_name, raw.name),
    hostname: pickStr(raw.hostname, raw.host_name, raw.hostName), model: pickStr(raw.model, raw.hw_model, raw.hardware_model),
    platform: pickStr(raw.platform, raw.os), deviceType: pickStr(raw.deviceType, raw.device_type), arch: pickStr(raw.arch),
  };
  return {
    deviceId, name, osLabel: formatNodeOsLabel(raw.osLabel ?? raw.os, isLocal), deviceFormFactor: formFactor, roleTier,
    online, ...(connectionState ? { connectionState } : {}), isMetered: Boolean(raw.isMetered ?? raw.is_metered),
    rttMs: Number(raw.rttMs ?? raw.rtt_ms ?? 0), isLocal, isPrimary,
    remoteControlAllowed: Boolean(raw.remoteControlAllowed ?? raw.allow_desktop_takeover ?? capabilities?.canRemoteDesk ?? true),
    headless: Boolean(raw.headless), botCap, canRunBot,
    ...(typeof rawVendorReady === 'boolean' ? { vendorReady: rawVendorReady } : {}),
    ...(capabilities ? { capabilities } : {}), ...(vendorStates ? { vendorStates } : {}),
    isExecDevice: Boolean(raw.isExecDevice ?? raw.is_exec_device), isManaged: Boolean(raw.isManaged ?? raw.is_managed),
    scopeMask: Number(raw.scopeMask ?? raw.scope_mask ?? 0x07),
    ...(Number.isFinite(lastSeenRaw) && lastSeenRaw > 0 ? { lastSeenMs: lastSeenRaw } : {}),
    ...(opt.addrLan ? { addrLan: opt.addrLan } : {}), ...(opt.deviceName ? { deviceName: opt.deviceName } : {}),
    ...(opt.hostname ? { hostname: opt.hostname } : {}), ...(opt.model ? { model: opt.model } : {}),
    ...(opt.platform ? { platform: opt.platform } : {}), ...(opt.deviceType ? { deviceType: opt.deviceType } : {}),
    ...(opt.arch ? { arch: opt.arch } : {}), harnessCaps,
  };
}
export function mapExecSwitchError(err: unknown, vendor: VendorId): string {
  if (!(err instanceof RpcError)) return err instanceof Error ? err.message : '切换主运行设备失败';
  if (err.code === BF_ERRORS.BF_CLUSTER_E_HARNESS_NOT_ENABLED) return `目标电脑未安装或未启用 ${vendor} AI 引擎，无法切为主运行设备。`;
  if (err.code === BF_ERRORS.BF_CLUSTER_E_DEVICE_OFFLINE) return '目标电脑当前离线，请待其上线后重试。';
  if (err.code === BF_ERRORS.BF_CLUSTER_E_STALE_EPOCH) return '该 Bot 的运行电脑已被其他端或管理 Bot 修改，已为你刷新最新状态。';
  if (err.code === BF_ERRORS.BF_CLUSTER_E_BOT_BUSY) return '该 Bot 正在执行轮次，请选择等待本轮结束或立即停止并切换。';
  if (err.code === BF_ERRORS.BF_CLUSTER_E_NOT_MANAGED) return '目标电脑未在该 Bot 纳管可用设备清单内，跨机执行已被拦截。';
  return err.errorName === 'DM_INVALID' ? '手机与平板仅作控制端，不可作为 Bot 运行电脑。' : err.message;
}
export function canSetNodeAsPrimary(node: ClusterNode, status: Pick<ClusterStatusInfo, 'primaryDeviceId'>): boolean {
  if (!node.deviceId || !node.online || node.roleTier < ROLE_TIER.LAPTOP || node.deviceFormFactor !== 'desktop' || node.botCap === 'control_only') return false;
  return !/\b(?:ios|ipados|android)\b/i.test(`${node.platform ?? ''} ${node.osLabel ?? ''}`) && !node.isPrimary && !(status.primaryDeviceId && node.deviceId === status.primaryDeviceId);
}
export function isCurrentPrimaryNodeOnline(nodes: readonly ClusterNode[], status: Pick<ClusterStatusInfo, 'role' | 'primaryDeviceId'>): boolean {
  const pri = nodes.find((n) => n.isPrimary || (status.primaryDeviceId !== '' && n.deviceId === status.primaryDeviceId));
  return pri ? pri.online === true : status.role === 'PRIMARY' || status.role === 'STANDALONE';
}
export const createDefaultClusterStatus = (): ClusterStatusInfo => ({
  role: 'STANDALONE', epoch: 1, primaryDeviceId: '', localDeviceId: '', primaryDeviceName: '本机',
  electionPolicy: 'auto_priority', preferredPrimaryId: '', failoverTimeoutSec: 180, handoverState: 'idle',
  localRoleTier: ROLE_TIER.WORKSTATION, meteredNetworkLimit: false, relayBwLimitKbps: 0,
  remoteControlEnabled: true, activeRemoteSessions: 0, allowlist: [],
});
export function mergeClusterStatusFromRaw(prev: ClusterStatusInfo, stRaw: Record<string, unknown>) {
  const primaryId = String(stRaw.primary_device_id ?? stRaw.primaryDeviceId ?? prev.primaryDeviceId);
  const localId = String(stRaw.local_device_id ?? stRaw.localDeviceId ?? prev.localDeviceId);
  const next: ClusterStatusInfo = {
    ...prev, role: (stRaw.role ?? prev.role) as ClusterRole, epoch: Number(stRaw.cluster_epoch ?? stRaw.epoch ?? prev.epoch),
    primaryDeviceId: primaryId, localDeviceId: localId,
    electionPolicy: (stRaw.policy_mode ?? stRaw.electionPolicy ?? prev.electionPolicy) as ClusterStatusInfo['electionPolicy'],
    preferredPrimaryId: String(stRaw.preferred_primary_id ?? stRaw.preferredPrimaryId ?? prev.preferredPrimaryId),
    failoverTimeoutSec: Number(stRaw.outage_timeout_sec ?? stRaw.failoverTimeoutSec ?? prev.failoverTimeoutSec),
    handoverState: String(stRaw.handover_state ?? stRaw.handoverState ?? prev.handoverState),
    remoteControlEnabled: Boolean(stRaw.allow_desktop_takeover ?? stRaw.remoteControlEnabled ?? prev.remoteControlEnabled),
  };
  return { next, primaryId, localId };
}
export function resolveNodeHarnessEnabled(node: ClusterNode, vendor: VendorId, localDiag?: { ready?: boolean; status?: string } | null): boolean {
  if (node.roleTier < ROLE_TIER.LAPTOP) return false;
  const explicit = node.harnessCaps[vendor];
  return explicit !== undefined ? explicit.enabled === true : node.botCap === 'harness_ready' || Boolean(node.isLocal && localDiag && (localDiag.ready || localDiag.status === 'ok'));
}
export function resolveOfflinePrimarySwitchOutcome(
  nodes: readonly ClusterNode[], status: ClusterStatusInfo, targetDeviceId: string, mapped: PrimarySwitchErrorInfo,
): { canUpgradeForce: boolean; error: string } {
  const target = nodes.find((n) => n.deviceId === targetDeviceId);
  return target?.online === true && !isCurrentPrimaryNodeOnline(nodes, status) && !mapped.isTargetPeerOffline
    ? { canUpgradeForce: true, error: '当前主设备已离线，可切换为强制接管' } : { canUpgradeForce: false, error: '目标电脑已离线，无法设为主设备' };
}

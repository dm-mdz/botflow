import { ROLE_TIER, type RoleTier, type VendorId } from '@botflow/core/protocol';
import {
  executeExecDeviceSwitch, planExecDeviceSwitch, type ExecDeviceBusyChoice, type ExecDeviceSwitchMode,
  type ExecDeviceSwitchPlan, type ExecDeviceSwitchResult, type ExecDeviceSwitchRpcFn,
} from '@botflow/core/state';
import { clientDiagRing } from '../lib/client_diag_ring';
import { observeHostServerClock } from '../lib/server_clock';
import { rpcClient } from '../rpc/client';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { catalogStore } from './catalog.svelte';
import * as ch from './cluster_helpers';
import {
  execSwitchBotExecDeviceRpc, fetchBotManagedDevicesRpc, fetchCuaStatusRpc, runPrimarySwitchFlow,
  saveBotManagedDevicesRpc, saveClusterPolicyRpc, saveRemoteControlPolicyRpc, type SwitchBotExecDeviceResult,
} from './cluster_rpc_ops';
import { clearComputeNodesSnapshot as clearStoredComputeNodesSnapshot, readComputeNodesSnapshotRaw, writeComputeNodesSnapshotRaw } from './prefs.svelte';
import { presenceStore } from './presence.svelte';
import { workspaceStore } from './workspace.svelte';

export {
  canSetNodeAsPrimary, classifyTopicDevClusterPush, formatDeviceLabel, isCurrentPrimaryNodeOnline,
  mapExecSwitchError, mapPrimarySwitchError, normalizeClusterNode, parseHarnessCaps,
  type BotManagedDeviceItem, type ClusterNode, type ClusterStatusInfo, type CuaAuditEntry,
  type CuaLeaseStatus, type ExecSwitchMode, type NodeBotCap, type NodeCapabilities,
  type NodeConnectionState, type NodeHarnessCap, type NodeVendorState,
  type PrimarySwitchErrorInfo, type TopicDevClusterPushClassification,
} from './cluster_helpers';
export {
  executeExecDeviceSwitch, planExecDeviceSwitch, type ExecDeviceBusyChoice, type ExecDeviceSwitchMode,
  type ExecDeviceSwitchPlan, type ExecDeviceSwitchResult, type ExecDeviceSwitchRpcFn,
};
export interface PrimarySwitchResult {
  ok: boolean; mode: 'handover_6407' | 'force_6406'; state?: string;
  pending?: boolean; canUpgradeForce?: boolean; notice?: string; error?: string;
}

const HANDOVER_FALLBACK_REFRESH_MS = 12_000;
const isComputeCapable = (n: ch.ClusterNode): boolean =>
  typeof n.canRunBot === 'boolean' ? n.canRunBot : n.roleTier >= ROLE_TIER.LAPTOP && n.deviceFormFactor === 'desktop' && n.botCap !== 'control_only' && n.botCap !== 'managed_only';
export const isNodeHarnessReady = (node: ch.ClusterNode): boolean =>
  node.botCap === 'harness_ready' ? true : node.botCap === 'managed_only' || node.botCap === 'control_only' ? false
    : node.roleTier >= ROLE_TIER.LAPTOP && node.deviceFormFactor === 'desktop' && Object.values(node.harnessCaps ?? {}).some((c) => c?.enabled === true);

function parsePersistedComputeNodes(raw: string | null): ch.ClusterNode[] {
  if (!raw) return [];
  try {
    const arr = JSON.parse(raw) as unknown;
    if (!Array.isArray(arr)) return [];
    return arr.filter((i): i is Record<string, unknown> => Boolean(i && typeof i === 'object' && typeof (i as Record<string, unknown>).deviceId === 'string' && String((i as Record<string, unknown>).deviceId).trim())).map((r) => {
      const deviceId = String(r.deviceId).trim();
      return {
        deviceId, name: typeof r.name === 'string' && r.name.trim() ? r.name.trim() : deviceId,
        osLabel: typeof r.osLabel === 'string' && r.osLabel.trim() ? r.osLabel.trim() : '桌面端',
        deviceFormFactor: 'desktop', roleTier: (typeof r.roleTier === 'number' ? r.roleTier : ROLE_TIER.LAPTOP) as RoleTier,
        online: false, rttMs: 0, isLocal: Boolean(r.isLocal), isPrimary: Boolean(r.isPrimary),
        remoteControlAllowed: true, canRunBot: true, harnessCaps: {},
        ...(typeof r.botCap === 'string' ? { botCap: r.botCap as ch.ClusterNode['botCap'] } : {}),
        ...(typeof r.vendorReady === 'boolean' ? { vendorReady: r.vendorReady } : {}),
      };
    });
  } catch { return []; }
}
const serializeComputeNodes = (nodes: readonly ch.ClusterNode[]): string => JSON.stringify(
  nodes.filter((n) => isComputeCapable(n) && Boolean(n.deviceId)).map((n) => ({
    deviceId: n.deviceId, name: n.name, osLabel: n.osLabel, roleTier: n.roleTier, isLocal: n.isLocal, isPrimary: n.isPrimary,
    ...(n.botCap ? { botCap: n.botCap } : {}), ...(typeof n.vendorReady === 'boolean' ? { vendorReady: n.vendorReady } : {}),
  })),
);
const recordSwitchDiag = (toDev: string, mode: 'handover_6407' | 'force_6406', state: string, epochVal: number, fbEpoch: number) =>
  clientDiagRing.record('CLI_WS', 6, 'PRIMARY_SWITCH', { to_dev: toDev, mode, state: state || 'committed', seq: Number.isFinite(epochVal) ? epochVal : fbEpoch });
const recordSwitchFailDiag = (toDev: string, mode: 'handover_6407' | 'force_6406', rc: number, errName: string, reason: string) =>
  clientDiagRing.record('CLI_WS', 3, 'PRIMARY_SWITCH_FAIL', { to_dev: toDev || 'unknown', mode, rc, err_name: errName, reason });

class ClusterStore {
  status = $state<ch.ClusterStatusInfo>(ch.createDefaultClusterStatus());
  nodes = $state<ch.ClusterNode[]>(parsePersistedComputeNodes(readComputeNodesSnapshotRaw()));
  managedByBot = $state<Record<number, ch.BotManagedDeviceItem[]>>({});
  cuaLease = $state<ch.CuaLeaseStatus>({ holderDeviceId: null, holderName: null, active: false, expiresAtMs: 0 });
  cuaAudit = $state<ch.CuaAuditEntry[]>([]);
  switchingDeviceId = $state<string | null>(null);
  pendingHandoverTargetId = $state<string | null>(null);
  lastSwitchNotice = $state<string | null>(null);
  lastSwitchError = $state<string | null>(null);
  private unsubDev: (() => void) | null = null;
  private unsubExecHostAlive: (() => void) | null = null;
  private timers: Record<'topo' | 'heal' | 'handover', ReturnType<typeof setTimeout> | null> = { topo: null, heal: null, handover: null };
  private nodesFetchSeq = 0;
  private observedOnlineAtByDev = new Map<string, number>();
  private authoritativeOfflineAfterObserved = new Set<string>();
  private refreshListeners = new Set<() => void>();
  private roleChangedListeners = new Set<(payload: Record<string, unknown>) => void>();

  onRefresh(cb: () => void): () => void {
    this.refreshListeners.add(cb);
    return () => this.refreshListeners.delete(cb);
  }
  onRoleChanged(cb: (payload: Record<string, unknown>) => void): () => void {
    this.roleChangedListeners.add(cb);
    return () => this.roleChangedListeners.delete(cb);
  }
  private clearTimer(key: 'topo' | 'heal' | 'handover'): void {
    if (this.timers[key]) clearTimeout(this.timers[key]!);
    this.timers[key] = null;
  }
  clearSwitchFeedback(): void {
    this.lastSwitchNotice = this.lastSwitchError = null;
  }
  init(): void {
    if (!this.unsubDev) {
      this.unsubDev = pushRouter.onTopic(TOPICS.TOPIC_DEV, (payload) => {
        const cls = ch.classifyTopicDevClusterPush(payload);
        if (cls.isClusterRoleChanged || cls.isHandoverRollback) {
          const prevTarget = cls.targetDeviceId || this.pendingHandoverTargetId || '';
          this.clearTimer('handover');
          this.pendingHandoverTargetId = this.switchingDeviceId = null;
          if (cls.isClusterRoleChanged) for (const cb of this.roleChangedListeners) cb(payload);
          else {
            this.lastSwitchNotice = null;
            this.lastSwitchError = '平滑切主超时已自动回滚，主设备保持不变';
            recordSwitchFailDiag(prevTarget, 'handover_6407', -1, 'HANDOVER_ROLLBACK', cls.reason || 'rollback');
          }
          void this.refreshCluster().catch(() => {});
          return;
        }
        if (!cls.isTopologyEvent) return;
        this.clearTimer('topo');
        this.timers.topo = setTimeout(() => {
          this.timers.topo = null;
          void this.refreshCluster().catch(() => {});
        }, 300);
      });
    }
    if (!this.unsubExecHostAlive) this.unsubExecHostAlive = presenceStore.onExecHostAlive((devId) => { this.markNodeObservedOnline(devId); });
  }
  destroy(): void {
    this.unsubDev?.();
    this.unsubExecHostAlive?.();
    this.unsubDev = this.unsubExecHostAlive = null;
    for (const k of ['topo', 'heal', 'handover'] as const) this.clearTimer(k);
    this.observedOnlineAtByDev.clear();
    this.authoritativeOfflineAfterObserved.clear();
  }
  isAuthoritativelyOffline(deviceId: string): boolean { return Boolean((deviceId ?? '').trim() && this.authoritativeOfflineAfterObserved.has(deviceId.trim())); }
  markNodeObservedOnline(deviceId: string): boolean {
    const devId = (deviceId ?? '').trim();
    const idx = devId ? this.nodes.findIndex((n) => n.deviceId === devId) : -1;
    if (idx < 0 || this.nodes[idx]!.isLocal || this.nodes[idx]!.online) return false;
    this.observedOnlineAtByDev.set(devId, Date.now());
    this.authoritativeOfflineAfterObserved.delete(devId);
    clientDiagRing.record('CLI_WS', 6, 'NODE_HEAL_ONLINE', { exec_dev: devId }, { coalesceKey: `node_heal:${devId}` });
    this.nodes = this.nodes.map((n, i) => (i === idx ? { ...n, online: true } : n));
    if (this.timers.topo === null && this.timers.heal === null) {
      this.timers.heal = setTimeout(() => {
        this.timers.heal = null;
        void this.refreshNodes().catch(() => {});
      }, 300);
    }
    return true;
  }
  private applyNodeListResponse(ndRaw: Record<string, unknown>, reqSeq: number, reqStartedMs: number, botId?: number): boolean {
    if (ndRaw.server_now_ms !== undefined) observeHostServerClock(ndRaw.server_now_ms);
    const pri = typeof ndRaw.primary_device_id === 'string' && ndRaw.primary_device_id.trim() ? ndRaw.primary_device_id.trim() : '';
    const ep = Number(ndRaw.cluster_epoch);
    if (pri || (Number.isFinite(ep) && ep > 0)) {
      this.status = { ...this.status, ...(pri ? { primaryDeviceId: pri } : {}), ...(Number.isFinite(ep) && ep > 0 ? { epoch: ep } : {}) };
    }
    const rawNodes = Array.isArray(ndRaw.nodes) ? (ndRaw.nodes as Record<string, unknown>[]) : Array.isArray(ndRaw.items) ? (ndRaw.items as Record<string, unknown>[]) : null;
    if (!rawNodes || reqSeq < this.nodesFetchSeq) return false;
    const { primaryDeviceId: primaryId, localDeviceId: localId } = this.status;
    const nextNodes = rawNodes.map((raw) => {
      const node = ch.normalizeClusterNode(raw, primaryId, localId);
      const obsAt = this.observedOnlineAtByDev.get(node.deviceId);
      if (obsAt !== undefined) {
        if (!node.online && obsAt > reqStartedMs) return { ...node, online: true };
        this.observedOnlineAtByDev.delete(node.deviceId);
        if (!node.online) this.authoritativeOfflineAfterObserved.add(node.deviceId);
        else this.authoritativeOfflineAfterObserved.delete(node.deviceId);
      } else if (node.online) this.authoritativeOfflineAfterObserved.delete(node.deviceId);
      return node;
    });
    this.nodes = nextNodes;
    if (nextNodes.some((n) => isComputeCapable(n))) writeComputeNodesSnapshotRaw(serializeComputeNodes(nextNodes));
    const primaryNode = nextNodes.find((n) => n.deviceId === primaryId);
    if (primaryNode) this.status = { ...this.status, primaryDeviceName: primaryNode.name };
    if (botId) this.managedByBot = { ...this.managedByBot, [botId]: nextNodes.filter((n) => n.isManaged).map((n) => ({ targetDeviceId: n.deviceId, scopeMask: n.scopeMask ?? 0x07, enabled: true })) };
    return true;
  }
  hydrateComputeNodesSnapshot(): ch.ClusterNode[] {
    const hydrated = parsePersistedComputeNodes(readComputeNodesSnapshotRaw());
    if (hydrated.length > 0 && this.nodes.length === 0) this.nodes = hydrated;
    return hydrated;
  }
  clearComputeNodesSnapshot(): void { clearStoredComputeNodesSnapshot(); }
  getComputeNodes(): ch.ClusterNode[] { return this.nodes.filter((n) => isComputeCapable(n)); }
  getDesktopComputeNodes(): ch.ClusterNode[] { return this.nodes.filter((n) => n.roleTier >= ROLE_TIER.LAPTOP && n.deviceFormFactor === 'desktop' && n.botCap !== 'control_only'); }
  getHarnessReadyNodes(): ch.ClusterNode[] { return this.getDesktopComputeNodes().filter((n) => isNodeHarnessReady(n)); }
  isNodeVendorReady(node: ch.ClusterNode, vendor: VendorId): boolean { return typeof node.vendorReady === 'boolean' ? node.vendorReady : this.isNodeHarnessEnabled(node, vendor); }
  isNodeHarnessEnabled(node: ch.ClusterNode, vendor: VendorId): boolean { return ch.resolveNodeHarnessEnabled(node, vendor, node.isLocal ? catalogStore.harnessDiag[vendor] : null); }
  getManagedItems(botId: number): ch.BotManagedDeviceItem[] { return this.managedByBot[botId] ?? []; }
  isDeviceManagedByBot(botId: number, deviceId: string): boolean { return this.getManagedItems(botId).some((i) => i.targetDeviceId === deviceId && i.enabled); }
  async refreshCluster(botId?: number): Promise<void> {
    const reqSeq = ++this.nodesFetchSeq;
    const reqStartedMs = Date.now();
    const [stRaw, ndRaw] = await Promise.all([
      rpcClient.call<Record<string, unknown>>('dev.cluster.status', {}),
      rpcClient.call<Record<string, unknown>>('dev.node.list', botId ? { bot_id: botId } : {}),
    ]);
    this.status = ch.mergeClusterStatusFromRaw(this.status, stRaw).next;
    this.applyNodeListResponse(ndRaw, reqSeq, reqStartedMs, botId);
    const primaryId = this.status.primaryDeviceId;
    if (this.pendingHandoverTargetId && primaryId === this.pendingHandoverTargetId) {
      this.clearTimer('handover');
      this.pendingHandoverTargetId = this.switchingDeviceId = this.lastSwitchError = null;
      this.lastSwitchNotice = `已将「${this.nodes.find((n) => n.deviceId === primaryId)?.name ?? primaryId}」设为集群主设备`;
    }
    for (const cb of this.refreshListeners) cb();
  }
  async refreshNodes(botId?: number): Promise<void> {
    const reqSeq = ++this.nodesFetchSeq;
    const reqStartedMs = Date.now();
    this.applyNodeListResponse(await rpcClient.call<Record<string, unknown>>('dev.node.list', botId ? { bot_id: botId } : {}), reqSeq, reqStartedMs, botId);
  }
  async loadBotManagedDevices(botId: number): Promise<ch.BotManagedDeviceItem[]> {
    const items = await fetchBotManagedDevicesRpc(botId);
    if (items) this.managedByBot = { ...this.managedByBot, [botId]: items };
    return this.managedByBot[botId] ?? [];
  }
  switchBotExecDevice(input: { botId: number; botUid?: string; vendor: VendorId; targetDeviceId: string; expectedBindEpoch?: number; mode?: ch.ExecSwitchMode; choice?: ExecDeviceBusyChoice }): Promise<SwitchBotExecDeviceResult> {
    return execSwitchBotExecDeviceRpc(input, (id) => workspaceStore.getBot(id)?.execDeviceId ?? '', (id, dev, ep) => workspaceStore.updateBotExecBindingLocal(id, dev, ep));
  }
  async setBotManagedDevices(botId: number, items: ch.BotManagedDeviceItem[]): Promise<void> {
    const prev = this.managedByBot[botId] ?? [];
    this.managedByBot = { ...this.managedByBot, [botId]: items };
    try { await saveBotManagedDevicesRpc(botId, items); } catch (err) {
      this.managedByBot = { ...this.managedByBot, [botId]: prev };
      throw err;
    }
  }
  async updateClusterPolicy(patch: { electionPolicy?: ch.ClusterStatusInfo['electionPolicy']; preferredPrimaryId?: string; failoverTimeoutSec?: number; localRoleTier?: RoleTier; meteredNetworkLimit?: boolean; relayBwLimitKbps?: number }): Promise<void> {
    const merged = { ...this.status, ...patch };
    await saveClusterPolicyRpc(merged, patch);
    this.status = merged;
  }
  async promotePrimary(targetDeviceId?: string, force = false): Promise<Record<string, unknown>> {
    const res = await rpcClient.call<Record<string, unknown>>('dev.primary.promote', { target_device_id: targetDeviceId || this.status.localDeviceId, force });
    await this.refreshCluster();
    return res ?? {};
  }
  async handoverPrimary(targetDeviceId: string): Promise<Record<string, unknown>> {
    return (await rpcClient.call<Record<string, unknown>>('dev.primary.handover', { target_device_id: targetDeviceId, wait_idle: true })) ?? {};
  }
  switchPrimaryDevice(targetDeviceId: string, opts?: { force?: boolean; primaryUnreachableBannerVisible?: boolean }): Promise<PrimarySwitchResult> {
    return runPrimarySwitchFlow(targetDeviceId, opts, {
      getSwitchingDeviceId: () => this.switchingDeviceId, setSwitchingDeviceId: (v) => { this.switchingDeviceId = v; },
      getPendingHandoverTargetId: () => this.pendingHandoverTargetId, setPendingHandoverTargetId: (v) => { this.pendingHandoverTargetId = v; },
      setLastSwitchError: (v) => { this.lastSwitchError = v; }, setLastSwitchNotice: (v) => { this.lastSwitchNotice = v; },
      getNodes: () => this.nodes, getStatus: () => this.status,
      handoverPrimary: (id) => this.handoverPrimary(id), promotePrimary: (id, force) => this.promotePrimary(id, force),
      refreshCluster: () => this.refreshCluster(),
      scheduleHandoverFallback: () => {
        this.clearTimer('handover');
        this.timers.handover = setTimeout(() => {
          this.timers.handover = null;
          void this.refreshCluster().catch(() => undefined);
        }, HANDOVER_FALLBACK_REFRESH_MS);
      },
    }, {
      isCurrentPrimaryNodeOnline: ch.isCurrentPrimaryNodeOnline, recordPrimarySwitchDiag: recordSwitchDiag,
      recordPrimarySwitchFailDiag: recordSwitchFailDiag, mapPrimarySwitchError: ch.mapPrimarySwitchError,
      resolveOfflinePrimarySwitchOutcome: (nodes, st, target, mapped) => ch.resolveOfflinePrimarySwitchOutcome(nodes as ch.ClusterNode[], st, target, mapped as ch.PrimarySwitchErrorInfo),
    });
  }
  async setRemoteControlPolicy(enabled: boolean, disconnectAll = false, targetDeviceId?: string): Promise<void> {
    const res = await saveRemoteControlPolicyRpc(enabled, disconnectAll, targetDeviceId);
    this.status = { ...this.status, remoteControlEnabled: res.allow_desktop_takeover ?? enabled, activeRemoteSessions: typeof res.active_sessions === 'number' ? res.active_sessions : disconnectAll ? 0 : this.status.activeRemoteSessions };
  }
  async refreshCuaStatus(botId?: number): Promise<void> {
    const { lease, audit } = await fetchCuaStatusRpc(botId);
    this.cuaLease = lease;
    this.cuaAudit = audit;
  }
  async forceReleaseCuaLease(targetDeviceId?: string): Promise<void> {
    const devId = (targetDeviceId ?? '').trim();
    await rpcClient.call('tool.cu.lease.release', { force: true, ...(devId ? { target_device_id: devId } : {}) });
    this.cuaLease = { holderDeviceId: null, holderName: null, active: false, expiresAtMs: 0 };
  }
}

export const clusterStore = new ClusterStore();

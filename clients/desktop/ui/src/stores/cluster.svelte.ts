import type { VendorId } from '../gen/vendors.gen';
import { ROLE_TIER, type RoleTier } from '../gen/wire.gen';
import { rpcClient } from '../rpc/client';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { catalogStore } from './catalog.svelte';
import {
  classifyTopicDevClusterPush, isCurrentPrimaryNodeOnline, mapPrimarySwitchError,
  type BotManagedDeviceItem, type ClusterNode, type ClusterStatusInfo,
  type CuaAuditEntry, type CuaLeaseStatus, type ExecSwitchMode,
} from './cluster_helpers';
import {
  createDefaultClusterStatus, extractManagedDevicesFromNodes, extractRawNodesList,
  filterDesktopComputeNodes, mergeClusterStatusFromRaw, reconcileFetchedNodesWithHeal,
  recordPrimarySwitchDiag, recordPrimarySwitchFailDiag, resolveNodeHarnessEnabled,
  resolveOfflinePrimarySwitchOutcome, tryHealObservedOnlineNode,
} from './cluster_heal_ops';
import { presenceStore } from './presence.svelte';
import {
  clearComputeNodesSnapshot as clearStoredComputeNodesSnapshot,
  readComputeNodesSnapshotRaw,
  writeComputeNodesSnapshotRaw,
} from './prefs.svelte';
import { workspaceStore } from './workspace.svelte';

export {
  canSetNodeAsPrimary, classifyTopicDevClusterPush, formatDeviceLabel,
  isCurrentPrimaryNodeOnline, mapExecSwitchError, mapPrimarySwitchError,
  normalizeClusterNode, parseHarnessCaps,
  type BotManagedDeviceItem, type ClusterNode, type ClusterStatusInfo,
  type CuaAuditEntry, type CuaLeaseStatus, type ExecSwitchMode,
  type NodeBotCap, type NodeHarnessCap, type PrimarySwitchErrorInfo,
  type TopicDevClusterPushClassification,
} from './cluster_helpers';

export interface PrimarySwitchResult {
  ok: boolean;
  mode: 'handover_6407' | 'force_6406';
  state?: string;
  pending?: boolean;
  canUpgradeForce?: boolean;
  notice?: string;
  error?: string;
}

const HANDOVER_FALLBACK_REFRESH_MS = 12_000;

export function isNodeHarnessReady(node: ClusterNode): boolean {
  if (node.botCap === 'harness_ready') return true;
  if (node.botCap === 'managed_only' || node.botCap === 'control_only') return false;
  return node.roleTier >= ROLE_TIER.LAPTOP && node.deviceFormFactor === 'desktop' && Object.values(node.harnessCaps ?? {}).some((c) => c?.enabled === true);
}

function isComputeCapableNode(node: ClusterNode): boolean {
  if (typeof node.canRunBot === 'boolean') return node.canRunBot;
  return (
    node.roleTier >= ROLE_TIER.LAPTOP &&
    node.deviceFormFactor === 'desktop' &&
    node.botCap !== 'control_only' &&
    node.botCap !== 'managed_only'
  );
}

function parsePersistedComputeNodes(raw: string | null): ClusterNode[] {
  if (!raw) return [];
  try {
    const parsed = JSON.parse(raw) as unknown;
    if (!Array.isArray(parsed)) return [];
    const out: ClusterNode[] = [];
    for (const item of parsed) {
      if (!item || typeof item !== 'object') continue;
      const rec = item as Record<string, unknown>;
      const deviceId = typeof rec.deviceId === 'string' ? rec.deviceId.trim() : '';
      if (!deviceId) continue;
      out.push({
        deviceId,
        name: typeof rec.name === 'string' && rec.name.trim() ? rec.name.trim() : deviceId,
        osLabel: typeof rec.osLabel === 'string' && rec.osLabel.trim() ? rec.osLabel.trim() : '桌面端',
        deviceFormFactor: 'desktop',
        roleTier: (typeof rec.roleTier === 'number' ? rec.roleTier : ROLE_TIER.LAPTOP) as RoleTier,
        online: false,
        rttMs: 0,
        isLocal: Boolean(rec.isLocal),
        isPrimary: Boolean(rec.isPrimary),
        remoteControlAllowed: true,
        canRunBot: true,
        ...(typeof rec.botCap === 'string' ? { botCap: rec.botCap as ClusterNode['botCap'] } : {}),
        ...(typeof rec.vendorReady === 'boolean' ? { vendorReady: rec.vendorReady } : {}),
        harnessCaps: {},
      });
    }
    return out;
  } catch {
    return [];
  }
}

function serializeComputeNodesSnapshot(nodes: readonly ClusterNode[]): string {
  const compute = nodes.filter((n) => isComputeCapableNode(n) && Boolean(n.deviceId));
  return JSON.stringify(
    compute.map((n) => ({
      deviceId: n.deviceId,
      name: n.name,
      osLabel: n.osLabel,
      roleTier: n.roleTier,
      isLocal: n.isLocal,
      isPrimary: n.isPrimary,
      ...(n.botCap ? { botCap: n.botCap } : {}),
      ...(typeof n.vendorReady === 'boolean' ? { vendorReady: n.vendorReady } : {}),
    })),
  );
}

class ClusterStore {
  status = $state<ClusterStatusInfo>(createDefaultClusterStatus());
  nodes = $state<ClusterNode[]>(parsePersistedComputeNodes(readComputeNodesSnapshotRaw()));
  managedByBot = $state<Record<number, BotManagedDeviceItem[]>>({});
  cuaLease = $state<CuaLeaseStatus>({
    holderDeviceId: null,
    holderName: null,
    active: false,
    expiresAtMs: 0,
  });
  cuaAudit = $state<CuaAuditEntry[]>([]);
  switchingDeviceId = $state<string | null>(null);
  pendingHandoverTargetId = $state<string | null>(null);
  lastSwitchNotice = $state<string | null>(null);
  lastSwitchError = $state<string | null>(null);
  private unsubDev: (() => void) | null = null;
  private unsubExecHostAlive: (() => void) | null = null;
  private topologyRefreshTimer: ReturnType<typeof setTimeout> | null = null;
  private nodeHealRefreshTimer: ReturnType<typeof setTimeout> | null = null;
  private handoverFallbackTimer: ReturnType<typeof setTimeout> | null = null;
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

  private clearHandoverTimer(): void {
    if (this.handoverFallbackTimer) {
      clearTimeout(this.handoverFallbackTimer);
      this.handoverFallbackTimer = null;
    }
  }

  clearSwitchFeedback(): void {
    this.lastSwitchNotice = null;
    this.lastSwitchError = null;
  }

  init(): void {
    if (!this.unsubDev) {
      this.unsubDev = pushRouter.onTopic(TOPICS.TOPIC_DEV, (payload) => {
        const cls = classifyTopicDevClusterPush(payload);
        if (cls.isClusterRoleChanged) {
          this.clearHandoverTimer();
          this.pendingHandoverTargetId = null;
          this.switchingDeviceId = null;
          for (const cb of this.roleChangedListeners) cb(payload);
          void this.refreshCluster().catch(() => {});
          return;
        }
        if (cls.isHandoverRollback) {
          const prevTarget = cls.targetDeviceId || this.pendingHandoverTargetId || '';
          this.clearHandoverTimer();
          this.pendingHandoverTargetId = null;
          this.switchingDeviceId = null;
          this.lastSwitchNotice = null;
          this.lastSwitchError = '平滑切主超时已自动回滚，主设备保持不变';
          recordPrimarySwitchFailDiag(prevTarget, 'handover_6407', -1, 'HANDOVER_ROLLBACK', cls.reason || 'rollback');
          void this.refreshCluster().catch(() => {});
          return;
        }
        if (!cls.isTopologyEvent) return;
        if (this.topologyRefreshTimer) clearTimeout(this.topologyRefreshTimer);
        this.topologyRefreshTimer = setTimeout(() => {
          this.topologyRefreshTimer = null;
          void this.refreshCluster().catch(() => {});
        }, 300);
      });
    }
    if (!this.unsubExecHostAlive) {
      this.unsubExecHostAlive = presenceStore.onExecHostAlive((devId) => {
        this.markNodeObservedOnline(devId);
      });
    }
  }

  destroy(): void {
    this.unsubDev?.();
    this.unsubDev = null;
    this.unsubExecHostAlive?.();
    this.unsubExecHostAlive = null;
    if (this.topologyRefreshTimer) {
      clearTimeout(this.topologyRefreshTimer);
      this.topologyRefreshTimer = null;
    }
    if (this.nodeHealRefreshTimer) {
      clearTimeout(this.nodeHealRefreshTimer);
      this.nodeHealRefreshTimer = null;
    }
    this.clearHandoverTimer();
    this.observedOnlineAtByDev.clear();
    this.authoritativeOfflineAfterObserved.clear();
  }

  isAuthoritativelyOffline(deviceId: string): boolean {
    const devId = (deviceId ?? '').trim();
    return Boolean(devId && this.authoritativeOfflineAfterObserved.has(devId));
  }

  markNodeObservedOnline(deviceId: string): boolean {
    const nextNodes = tryHealObservedOnlineNode(
      this.nodes,
      deviceId,
      this.observedOnlineAtByDev,
      this.authoritativeOfflineAfterObserved,
    );
    if (!nextNodes) return false;
    this.nodes = nextNodes;
    if (this.topologyRefreshTimer === null && this.nodeHealRefreshTimer === null) {
      this.nodeHealRefreshTimer = setTimeout(() => {
        this.nodeHealRefreshTimer = null;
        void this.refreshNodes().catch(() => {});
      }, 300);
    }
    return true;
  }

  private applyFetchedNodes(
    rawNodes: Record<string, unknown>[], primaryId: string, localId: string, reqSeq: number, reqStartedMs: number,
  ): boolean {
    if (reqSeq < this.nodesFetchSeq) return false;
    const nextNodes = reconcileFetchedNodesWithHeal(
      rawNodes, primaryId, localId, reqStartedMs, this.observedOnlineAtByDev, this.authoritativeOfflineAfterObserved,
    );
    this.nodes = nextNodes;
    if (nextNodes.some((n) => isComputeCapableNode(n))) {
      writeComputeNodesSnapshotRaw(serializeComputeNodesSnapshot(nextNodes));
    }
    return true;
  }

  hydrateComputeNodesSnapshot(): ClusterNode[] {
    const hydrated = parsePersistedComputeNodes(readComputeNodesSnapshotRaw());
    if (hydrated.length > 0 && this.nodes.length === 0) {
      this.nodes = hydrated;
    }
    return hydrated;
  }

  clearComputeNodesSnapshot(): void {
    clearStoredComputeNodesSnapshot();
  }

  getComputeNodes(): ClusterNode[] {
    return this.nodes.filter((n) => isComputeCapableNode(n));
  }

  getDesktopComputeNodes(): ClusterNode[] {
    return filterDesktopComputeNodes(this.nodes);
  }

  getHarnessReadyNodes(): ClusterNode[] {
    return this.getDesktopComputeNodes().filter((n) => isNodeHarnessReady(n));
  }

  isNodeVendorReady(node: ClusterNode, vendor: VendorId): boolean {
    if (typeof node.vendorReady === 'boolean') return node.vendorReady;
    return this.isNodeHarnessEnabled(node, vendor);
  }

  isNodeHarnessEnabled(node: ClusterNode, vendor: VendorId): boolean {
    return resolveNodeHarnessEnabled(node, vendor, node.isLocal ? catalogStore.harnessDiag[vendor] : null);
  }

  getManagedItems(botId: number): BotManagedDeviceItem[] {
    return this.managedByBot[botId] ?? [];
  }

  isDeviceManagedByBot(botId: number, deviceId: string): boolean {
    return this.getManagedItems(botId).some((i) => i.targetDeviceId === deviceId && i.enabled);
  }

  async refreshCluster(botId?: number): Promise<void> {
    const reqSeq = ++this.nodesFetchSeq;
    const reqStartedMs = Date.now();
    const [stRaw, ndRaw] = await Promise.all([
      rpcClient.call<Record<string, unknown>>('dev.cluster.status', {}),
      rpcClient.call<Record<string, unknown>>('dev.node.list', botId ? { bot_id: botId } : {}),
    ]);
    const { next, primaryId, localId } = mergeClusterStatusFromRaw(this.status, stRaw);
    this.status = next;

    const rawNodes = extractRawNodesList(ndRaw);
    const nodesApplied = rawNodes
      ? this.applyFetchedNodes(rawNodes, primaryId, localId, reqSeq, reqStartedMs)
      : false;

    const primaryNode = this.nodes.find((n) => n.deviceId === primaryId);
    if (primaryNode) this.status = { ...this.status, primaryDeviceName: primaryNode.name };
    if (this.pendingHandoverTargetId && primaryId === this.pendingHandoverTargetId) {
      this.clearHandoverTimer();
      const targetName = primaryNode?.name ?? primaryId;
      this.pendingHandoverTargetId = null;
      this.switchingDeviceId = null;
      this.lastSwitchError = null;
      this.lastSwitchNotice = `已将「${targetName}」设为集群主设备`;
    }
    if (botId && nodesApplied) {
      this.managedByBot = { ...this.managedByBot, [botId]: extractManagedDevicesFromNodes(this.nodes) };
    }
    for (const cb of this.refreshListeners) cb();
  }

  async refreshNodes(botId?: number): Promise<void> {
    const reqSeq = ++this.nodesFetchSeq;
    const reqStartedMs = Date.now();
    const ndRaw = await rpcClient.call<Record<string, unknown>>(
      'dev.node.list',
      botId ? { bot_id: botId } : {},
    );
    const rawNodes = extractRawNodesList(ndRaw);
    if (!rawNodes) return;
    const { primaryDeviceId: primaryId, localDeviceId: localId } = this.status;
    if (!this.applyFetchedNodes(rawNodes, primaryId, localId, reqSeq, reqStartedMs)) return;
    const primaryNode = this.nodes.find((n) => n.deviceId === primaryId);
    if (primaryNode) this.status = { ...this.status, primaryDeviceName: primaryNode.name };
    if (botId) {
      this.managedByBot = { ...this.managedByBot, [botId]: extractManagedDevicesFromNodes(this.nodes) };
    }
  }

  async loadBotManagedDevices(botId: number): Promise<BotManagedDeviceItem[]> {
    const res = await rpcClient.call<Record<string, unknown>>('bot.managed_devices.list', {
      bot_id: botId,
    });
    const rawList = Array.isArray(res.devices)
      ? (res.devices as Record<string, unknown>[])
      : Array.isArray(res.items)
        ? (res.items as Record<string, unknown>[])
        : null;
    if (!rawList) return this.managedByBot[botId] ?? [];
    const items: BotManagedDeviceItem[] = rawList.map((d) => ({
      targetDeviceId: String(d.device_id ?? d.targetDeviceId ?? d.target_device_id ?? ''),
      scopeMask: Number(d.scope_mask ?? d.scopeMask ?? 0x07),
      enabled: Boolean(d.enabled),
    }));
    this.managedByBot = { ...this.managedByBot, [botId]: items };
    return items;
  }

  async switchBotExecDevice(input: {
    botId: number; botUid?: string; vendor: VendorId; targetDeviceId: string; expectedBindEpoch?: number; mode?: ExecSwitchMode;
  }): Promise<{ ok: true; bindEpoch: number; execDeviceId: string; state: 'committed' | 'pending' }> {
    const uid = input.botUid?.trim();
    const res = await rpcClient.call<{ bind_epoch?: number; exec_device_id?: string; state?: string }>(
      'bot.exec_device.switch',
      {
        bot_id: input.botId,
        ...(uid ? { bot_uid: uid } : {}),
        target_device_id: input.targetDeviceId,
        expected_bind_epoch: input.expectedBindEpoch,
        mode: input.mode ?? 'reject',
      },
    );
    const state: 'committed' | 'pending' = String(res?.state ?? '').trim().toLowerCase() === 'pending' ? 'pending' : 'committed';
    const fallbackEpoch = state === 'pending' ? (input.expectedBindEpoch ?? 0) : (input.expectedBindEpoch ?? 0) + 1;
    const nextEpoch = typeof res?.bind_epoch === 'number' ? res.bind_epoch : fallbackEpoch;
    const nextDev = typeof res?.exec_device_id === 'string' && res.exec_device_id.trim()
      ? res.exec_device_id.trim()
      : state === 'pending' ? (workspaceStore.getBot(input.botId)?.execDeviceId ?? '') : input.targetDeviceId;
    if (nextDev) workspaceStore.updateBotExecBindingLocal(input.botId, nextDev, nextEpoch);
    return { ok: true, bindEpoch: nextEpoch, execDeviceId: nextDev, state };
  }

  async setBotManagedDevices(botId: number, items: BotManagedDeviceItem[]): Promise<void> {
    const prev = this.managedByBot[botId] ?? [];
    this.managedByBot = { ...this.managedByBot, [botId]: items };
    try {
      await rpcClient.call('bot.managed_devices.set', {
        bot_id: botId,
        items: items.map((i) => ({
          target_device_id: i.targetDeviceId,
          scope_mask: i.scopeMask,
          enabled: i.enabled,
        })),
      });
    } catch (err) {
      this.managedByBot = { ...this.managedByBot, [botId]: prev };
      throw err;
    }
  }

  async updateClusterPolicy(patch: {
    electionPolicy?: ClusterStatusInfo['electionPolicy'];
    preferredPrimaryId?: string;
    failoverTimeoutSec?: number;
    localRoleTier?: RoleTier;
    meteredNetworkLimit?: boolean;
    relayBwLimitKbps?: number;
  }): Promise<void> {
    const merged = { ...this.status, ...patch };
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
    this.status = merged;
  }

  async promotePrimary(targetDeviceId?: string, force = false): Promise<Record<string, unknown>> {
    const res = await rpcClient.call<Record<string, unknown>>('dev.primary.promote', {
      target_device_id: targetDeviceId || this.status.localDeviceId,
      force,
    });
    await this.refreshCluster();
    return res ?? {};
  }

  async handoverPrimary(targetDeviceId: string): Promise<Record<string, unknown>> {
    const res = await rpcClient.call<Record<string, unknown>>('dev.primary.handover', {
      target_device_id: targetDeviceId,
      wait_idle: true,
    });
    return res ?? {};
  }

  async switchPrimaryDevice(
    targetDeviceId: string,
    opts?: { force?: boolean; primaryUnreachableBannerVisible?: boolean },
  ): Promise<PrimarySwitchResult> {
    if (this.switchingDeviceId) {
      return { ok: false, mode: opts?.force ? 'force_6406' : 'handover_6407', error: '正在切换主设备，请稍候' };
    }
    const primaryOnline =
      !opts?.primaryUnreachableBannerVisible && isCurrentPrimaryNodeOnline(this.nodes, this.status);
    const useForce = opts?.force === true || !primaryOnline;
    const mode: 'handover_6407' | 'force_6406' = useForce ? 'force_6406' : 'handover_6407';
    this.switchingDeviceId = targetDeviceId;
    this.lastSwitchError = null;
    this.lastSwitchNotice = null;
    try {
      if (!useForce) {
        const res = await this.handoverPrimary(targetDeviceId);
        const state = String(res.state ?? '').trim().toLowerCase();
        recordPrimarySwitchDiag(targetDeviceId, mode, state, Number(res.cluster_epoch ?? this.status.epoch), this.status.epoch);
        if (state === 'freezing' || state === 'pending') {
          this.pendingHandoverTargetId = targetDeviceId;
          this.lastSwitchNotice = '已发起平滑切主，等待数据冲刷完成…';
          this.clearHandoverTimer();
          this.handoverFallbackTimer = setTimeout(() => {
            this.handoverFallbackTimer = null;
            void this.refreshCluster().catch(() => {});
          }, HANDOVER_FALLBACK_REFRESH_MS);
          return { ok: true, mode, state, pending: true, notice: this.lastSwitchNotice };
        }
        this.pendingHandoverTargetId = null;
        await this.refreshCluster();
        const targetName = this.nodes.find((n) => n.deviceId === targetDeviceId)?.name ?? targetDeviceId;
        this.lastSwitchNotice = `已将「${targetName}」设为集群主设备`;
        return { ok: true, mode, state: state || 'committed', pending: false, notice: this.lastSwitchNotice };
      }
      const res = await this.promotePrimary(targetDeviceId, true);
      recordPrimarySwitchDiag(targetDeviceId, mode, 'committed', Number(res.cluster_epoch ?? this.status.epoch), this.status.epoch);
      this.pendingHandoverTargetId = null;
      const targetName = this.nodes.find((n) => n.deviceId === targetDeviceId)?.name ?? targetDeviceId;
      this.lastSwitchNotice = `已强制将「${targetName}」设为集群主设备`;
      return { ok: true, mode, state: 'committed', pending: false, notice: this.lastSwitchNotice };
    } catch (err) {
      const mapped = mapPrimarySwitchError(err);
      recordPrimarySwitchFailDiag(
        targetDeviceId,
        mode,
        mapped.code,
        mapped.errorName,
        mapped.isTargetPeerOffline ? 'target_peer_offline' : 'rpc_error',
      );
      if (mapped.isStaleEpoch) {
        await this.refreshCluster().catch(() => {});
        this.lastSwitchError = mapped.message;
        return { ok: false, mode, canUpgradeForce: false, error: mapped.message };
      }
      if (mapped.isOfflineCode && !useForce) {
        await this.refreshCluster().catch(() => {});
        const outcome = resolveOfflinePrimarySwitchOutcome(this.nodes, this.status, targetDeviceId, mapped);
        this.lastSwitchError = outcome.error;
        return { ok: false, mode, canUpgradeForce: outcome.canUpgradeForce, error: outcome.error };
      }
      this.lastSwitchError = mapped.message;
      return { ok: false, mode, canUpgradeForce: false, error: mapped.message };
    } finally {
      if (!this.pendingHandoverTargetId) this.switchingDeviceId = null;
    }
  }

  async setRemoteControlPolicy(
    enabled: boolean,
    disconnectAll = false,
    targetDeviceId?: string,
  ): Promise<void> {
    const devId = (targetDeviceId ?? '').trim();
    const res = await rpcClient.call<{
      allow_desktop_takeover?: boolean;
      active_sessions?: number;
      disconnected?: number;
    }>('dev.remote_control.policy', {
      action: disconnectAll ? 'disconnect_all' : 'set',
      allow_desktop_takeover: enabled,
      ...(devId ? { target_device_id: devId } : {}),
    });
    this.status = {
      ...this.status,
      remoteControlEnabled: res.allow_desktop_takeover ?? enabled,
      activeRemoteSessions:
        typeof res.active_sessions === 'number'
          ? res.active_sessions
          : disconnectAll
            ? 0
            : this.status.activeRemoteSessions,
    };
  }

  async refreshCuaStatus(botId?: number): Promise<void> {
    const [leaseRaw, auditRes] = await Promise.all([
      rpcClient.call<Record<string, unknown>>('tool.cu.lease.status', {}),
      rpcClient.call<{ items?: CuaAuditEntry[] }>('tool.cu.audit.list', { bot_id: botId, limit: 20 }),
    ]);
    const holder = (leaseRaw.holder_dev ?? leaseRaw.holderDeviceId ?? null) as string | null;
    this.cuaLease = {
      active: Boolean(leaseRaw.held ?? leaseRaw.active),
      holderDeviceId: holder || null,
      holderName: (leaseRaw.holderName ?? holder ?? null) as string | null,
      expiresAtMs: Number(leaseRaw.expire_ms ?? leaseRaw.expiresAtMs ?? 0),
    };
    this.cuaAudit = auditRes.items ?? [];
  }

  async forceReleaseCuaLease(targetDeviceId?: string): Promise<void> {
    const devId = (targetDeviceId ?? '').trim();
    await rpcClient.call('tool.cu.lease.release', { force: true, ...(devId ? { target_device_id: devId } : {}) });
    this.cuaLease = { holderDeviceId: null, holderName: null, active: false, expiresAtMs: 0 };
  }
}

export const clusterStore = new ClusterStore();

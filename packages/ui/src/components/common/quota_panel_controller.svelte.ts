import { untrack } from 'svelte';
import type { VendorId } from '@botflow/core/protocol';
import { isEn } from '../../lib/i18n/index.svelte';
import { isControlOnlyHost } from '../../app/host_platform_adapter';
import { acctUsageStore } from '../../bindings/acct_usage.svelte';
import { catalogStore } from '../../bindings/catalog.svelte';
import { clusterStore } from '../../bindings/cluster.svelte';
import * as qd from '../../lib/quota_display_format';
import * as qh from '../../lib/quota_fetch_helper';

export type { QuotaRefreshFeedback, QuotaRefreshFeedbackKind } from '../../lib/quota_display_format';
export interface QuotaVisibleEntry {
  prov: qh.QuotaDisplayChannel; vendorQuota: qh.QuotaInfo | undefined;
  usage: qh.VendorUsageSummary | undefined; probing: boolean; failed: boolean;
}
export interface QuotaPanelControllerOptions { isOpen: () => boolean }

function createRefreshFeedbackState(isDestroyed: () => boolean) {
  let value = $state<qd.QuotaRefreshFeedback | null>(null);
  let timer: ReturnType<typeof setTimeout> | null = null;
  function clear(dropState = true): void {
    if (timer !== null) clearTimeout(timer);
    timer = null;
    if (dropState) value = null;
  }
  function set(kind: qd.QuotaRefreshFeedbackKind): void {
    clear(false);
    value = qd.formatQuotaRefreshFeedback(kind);
    timer = setTimeout(() => {
      timer = null;
      if (!isDestroyed()) value = null;
    }, qd.REFRESH_FEEDBACK_TTL_MS);
  }
  return { get value() { return value; }, clear, set };
}

function resolveFallbackProviders(
  quotasByVendor: ReadonlyMap<VendorId, qh.QuotaInfo>, isLocalTarget: boolean, isNodeOffline: boolean, activeDeviceId: string,
): qh.QuotaDisplayChannel[] {
  const devKey = isLocalTarget ? '__local__' : activeDeviceId;
  const out: qh.QuotaDisplayChannel[] = [];
  let synId = -200;
  for (const v of catalogStore.vendors) {
    if (v.reserved) continue;
    const info = quotasByVendor.get(v.id) ?? acctUsageStore.quotaByDevice[devKey]?.[v.id]?.info;
    const hasLocal = isLocalTarget && Object.values(acctUsageStore.quotaByProvider).some((q) => q?.vendor === v.id && q.buckets.length > 0);
    if (!(info && info.dataSource !== 'unavailable') && !hasLocal) continue;
    const explicit = isLocalTarget ? acctUsageStore.providers.find((p) => p.vendor === v.id) : undefined;
    out.push({ id: explicit?.id ?? synId--, vendor: v.id, label: explicit?.label ?? '', active: explicit ? explicit.active : true, healthy: !isNodeOffline && (explicit ? explicit.healthy !== false : true) });
  }
  return out;
}

/** BF-917 + BF-866 + T3-FE-P2 Single-Source Quota Controller (4869 cache + TOPIC_ACCT push + 4880 manual refresh). */
export function createQuotaPanelController(opts: QuotaPanelControllerOptions) {
  const init = qh.getCachedQuotaSnapshot();
  const ctl = { wasOpen: false, destroyed: false, gen: 0, manual: false, provSig: '', hostSig: '', hydratedSig: '' };
  let refreshing = $state(false);
  let hostMenuOpen = $state(false);
  let targetOfflineFlag = $state(false);
  let quotasByVendor = $state<Map<VendorId, qh.QuotaInfo>>(init.quotasByVendor);
  let usageByVendor = $state<Map<VendorId, qh.VendorUsageSummary>>(init.usageByVendor);
  let budgetLimitUsd = $state(init.budgetLimitUsd);
  let failedVendors = $state<VendorId[]>([]);
  const feedback = createRefreshFeedbackState(() => ctl.destroyed);
  const controlOnly = $derived(isControlOnlyHost());
  const localHostPill = $derived(controlOnly ? (isEn() ? 'Connected' : '当前连接') : (isEn() ? 'Local' : '本机'));
  const desktopNodes = $derived(qh.filterQuotaEligibleNodes(clusterStore.getDesktopComputeNodes()));
  const localNode = $derived(desktopNodes.find((n) => n.isLocal) ?? desktopNodes.find((n) => n.isPrimary) ?? desktopNodes[0] ?? null);
  const activeDeviceId = $derived(acctUsageStore.selectedQuotaDeviceId && desktopNodes.some((n) => n.deviceId === acctUsageStore.selectedQuotaDeviceId) ? acctUsageStore.selectedQuotaDeviceId : (localNode?.deviceId ?? ''));
  const selectedNode = $derived(desktopNodes.find((n) => n.deviceId === activeDeviceId) ?? localNode);
  const showHostSwitcher = $derived(Boolean(selectedNode && (desktopNodes.length > 1 || (controlOnly && desktopNodes.some((n) => !n.isLocal)))));
  const isLocalTarget = $derived(!selectedNode || selectedNode.isLocal);
  const activeCacheKey = $derived(isLocalTarget ? '' : activeDeviceId);
  const isNodeOffline = $derived(Boolean(selectedNode && !selectedNode.online));
  const isTargetOffline = $derived(Boolean(isNodeOffline || targetOfflineFlag || (!isLocalTarget && acctUsageStore.quotaOfflineByDevice[activeDeviceId])));
  const baseProviders = $derived(qh.resolveQuotaChannelsForNode(selectedNode));
  const providers = $derived(baseProviders.length > 0 ? baseProviders : resolveFallbackProviders(quotasByVendor, isLocalTarget, isNodeOffline, activeDeviceId));
  const visibleEntries = $derived<QuotaVisibleEntry[]>(qd.buildQuotaVisibleEntries(providers, usageByVendor, failedVendors, isLocalTarget, refreshing, (prov) => qh.resolveQuotaInfoForChannel(prov, quotasByVendor, isLocalTarget, activeDeviceId)));
  const totalQuotaWindows = $derived(qd.countQuotaWindows(visibleEntries, budgetLimitUsd, controlOnly));

  function resetUiFlags(): void {
    hostMenuOpen = false;
    refreshing = false;
    ctl.manual = false;
    failedVendors = [];
    feedback.clear(true);
  }
  function hydrateSnapshot(cacheKey: string, offlineOverride = false) {
    const snap = qh.getCachedQuotaSnapshot(cacheKey);
    quotasByVendor = snap.quotasByVendor;
    usageByVendor = snap.usageByVendor;
    budgetLimitUsd = snap.budgetLimitUsd;
    targetOfflineFlag = snap.offline || offlineOverride;
    return snap;
  }
  function selectHost(devId: string): void {
    if (!devId) return;
    ctl.gen += 1;
    ctl.hydratedSig = devId;
    resetUiFlags();
    acctUsageStore.setSelectedQuotaDevice(devId);
    const node = desktopNodes.find((n) => n.deviceId === devId) ?? null;
    const snap = hydrateSnapshot(!node || node.isLocal ? '' : devId, Boolean(node && !node.online));
    if (!(node && !node.online) && (snap.isStale || snap.quotasByVendor.size === 0)) void refreshQuotas(false, devId);
  }
  async function refreshQuotas(force = false, targetDevId?: string): Promise<void> {
    const { reqDevId, reqNode, reqIsLocal } = qd.resolveQuotaRefreshTarget(targetDevId, activeDeviceId, clusterStore.status.primaryDeviceId || '', controlOnly, desktopNodes, selectedNode);
    if (reqNode && !reqNode.online) {
      targetOfflineFlag = true;
      if (force) feedback.set('offline');
      return;
    }
    const vendors = qd.resolveQuotaRefreshVendors(targetDevId, reqNode, baseProviders, providers, qh.resolveQuotaChannelsForNode);
    if (vendors.length === 0 || (refreshing && !targetDevId && !(force && !ctl.manual))) return;
    const gen = ++ctl.gen;
    refreshing = true;
    ctl.manual = force;
    const reqCacheKey = reqIsLocal ? '' : reqDevId;
    const syncOpts = { targetDeviceId: reqCacheKey, isLocalDevice: reqIsLocal, force };
    try {
      const prevMap = qh.getCachedQuotaSnapshot(reqCacheKey).quotasByVendor;
      const res = force
        ? (await Promise.all([qh.syncVendorQuotas(vendors, prevMap, syncOpts), qh.delayMs(qh.QUOTA_REFRESH_MIN_SPIN_MS)]))[0]
        : await qh.syncVendorQuotas(vendors, prevMap, syncOpts);
      if (ctl.destroyed || gen !== ctl.gen || (activeDeviceId && reqDevId && reqDevId !== activeDeviceId)) return;
      quotasByVendor = res.quotasByVendor;
      usageByVendor = res.usageByVendor;
      budgetLimitUsd = res.budgetLimitUsd;
      failedVendors = res.failedVendors;
      targetOfflineFlag = res.offline;
      const fbKind = force ? qd.resolveQuotaRefreshFeedbackKind(res) : null;
      if (fbKind) feedback.set(fbKind);
    } finally {
      if (!ctl.destroyed && gen === ctl.gen) {
        refreshing = false;
        ctl.manual = false;
      }
    }
  }
  function syncOnOpen(): void {
    hostMenuOpen = false;
    ctl.hydratedSig = activeDeviceId;
    if (desktopNodes.length <= 1) void clusterStore.refreshNodes().catch(() => {});
    const snap = hydrateSnapshot(activeCacheKey, Boolean(selectedNode && !selectedNode.online));
    if (!isNodeOffline && (snap.offline || snap.isStale || quotasByVendor.size === 0)) void refreshQuotas(false);
  }
  $effect(() => {
    const hostSig = activeDeviceId;
    const sig = baseProviders.map((p) => `${p.vendor}:${p.id}:${p.active ? '1' : '0'}`).sort().join('|');
    if (acctUsageStore.selectedQuotaDeviceId && acctUsageStore.selectedQuotaDeviceId !== hostSig) acctUsageStore.setSelectedQuotaDevice(hostSig);
    if (hostSig !== ctl.hostSig) {
      const hadPrev = ctl.hostSig !== '';
      ctl.hostSig = hostSig;
      ctl.provSig = sig;
      if (hadPrev && hostSig !== ctl.hydratedSig) {
        ctl.gen += 1;
        ctl.hydratedSig = hostSig;
        untrack(() => resetUiFlags());
        const snap = hydrateSnapshot(activeCacheKey);
        if (opts.isOpen() && (snap.isStale || snap.quotasByVendor.size === 0)) void refreshQuotas(false, hostSig);
      }
      return;
    }
    if (sig && ctl.provSig && sig !== ctl.provSig) {
      untrack(() => (failedVendors = []));
      if (opts.isOpen() && !isNodeOffline) void refreshQuotas(false);
    }
    if (sig) ctl.provSig = sig;
  });
  $effect(() => {
    const open = opts.isOpen();
    if (open && !ctl.wasOpen) {
      ctl.wasOpen = true;
      untrack(() => syncOnOpen());
    } else if (!open) {
      const prevOpen = ctl.wasOpen;
      ctl.wasOpen = false;
      untrack(() => {
        hostMenuOpen = false;
        if (prevOpen) feedback.clear(true);
      });
    }
    ctl.destroyed = false;
    return () => {
      ctl.destroyed = true;
      feedback.clear(false);
    };
  });
  return {
    get controlOnly() { return controlOnly; }, get localHostPill() { return localHostPill; },
    get desktopNodes() { return desktopNodes; }, get selectedNode() { return selectedNode; },
    get activeDeviceId() { return activeDeviceId; }, get showHostSwitcher() { return showHostSwitcher; },
    get isLocalTarget() { return isLocalTarget; }, get activeCacheKey() { return activeCacheKey; },
    get isNodeOffline() { return isNodeOffline; }, get isTargetOffline() { return isTargetOffline; },
    get providers() { return providers; }, get visibleEntries() { return visibleEntries; },
    get totalQuotaWindows() { return totalQuotaWindows; }, get refreshing() { return refreshing; },
    get hostMenuOpen() { return hostMenuOpen; }, get budgetLimitUsd() { return budgetLimitUsd; },
    get refreshFeedback() { return feedback.value; },
    toggleHostMenu: () => (hostMenuOpen = !hostMenuOpen), setHostMenuOpen: (next: boolean) => (hostMenuOpen = next),
    selectHost, refreshQuotas, syncOnOpen,
  };
}
export type QuotaPanelController = ReturnType<typeof createQuotaPanelController>;

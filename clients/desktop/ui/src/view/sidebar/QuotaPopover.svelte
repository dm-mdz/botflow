<script lang="ts">
  import './quota-popover.css';
  import type { VendorId } from '../../gen/vendors.gen';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { getVendorDisplayName } from '../../lib/vendor-connection';
  import { isControlOnlyHost } from '../../rpc/host_bridge';
  import { acctUsageStore } from '../../stores/acct_usage.svelte';
  import { clusterStore, formatDeviceLabel } from '../../stores/cluster.svelte';
  import { overlayGate } from '../../stores/overlay_gate.svelte';
  import SegmentedBar, { type SegmentTone } from '../common/SegmentedBar.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import { attachPopoverDismiss } from '../common/popover-dismiss';
  import * as qh from './quota-fetch-helper';

  interface Props {
    open?: boolean;
    triggerEl?: HTMLElement | null;
    onClose?: () => void;
    onOpenUsage?: () => void;
    onOpenSettings?: () => void;
  }

  let {
    open = false,
    triggerEl = null,
    onClose = () => undefined,
    onOpenUsage = () => undefined,
    onOpenSettings = () => undefined,
  }: Props = $props();

  const initialCache = qh.getCachedQuotaSnapshot();
  let popEl: HTMLDivElement | undefined = $state();
  let refreshing = $state(false);
  let wasOpen = false;
  let destroyed = false;
  let syncGen = 0;
  let hostMenuOpen = $state(false);
  let targetOfflineFlag = $state(false);
  let quotasByVendor = $state<Map<VendorId, qh.QuotaInfo>>(initialCache.quotasByVendor);
  let usageByVendor = $state<Map<VendorId, qh.VendorUsageSummary>>(initialCache.usageByVendor);
  let budgetLimitUsd = $state(initialCache.budgetLimitUsd);
  let failedVendors = $state<VendorId[]>([]);
  let lastProviderSig = '';
  let lastHostSig = '';
  let hydratedHostSig = '';

  const controlOnly = $derived(isControlOnlyHost());
  const localHostPill = $derived(
    controlOnly ? (isEn() ? 'Connected' : '当前连接') : (isEn() ? 'Local' : '本机'),
  );
  const desktopNodes = $derived(qh.filterQuotaEligibleNodes(clusterStore.getDesktopComputeNodes()));
  const localNode = $derived(
    desktopNodes.find((n) => n.isLocal) ?? desktopNodes.find((n) => n.isPrimary) ?? desktopNodes[0] ?? null,
  );
  const activeDeviceId = $derived.by(() => {
    const sel = acctUsageStore.selectedQuotaDeviceId;
    return sel && desktopNodes.some((n) => n.deviceId === sel) ? sel : (localNode?.deviceId ?? '');
  });
  const selectedNode = $derived(desktopNodes.find((n) => n.deviceId === activeDeviceId) ?? localNode);
  const showHostSwitcher = $derived(
    Boolean(selectedNode && (desktopNodes.length > 1 || (controlOnly && desktopNodes.some((n) => !n.isLocal)))),
  );
  const isLocalTarget = $derived(!selectedNode || selectedNode.isLocal);
  const activeCacheKey = $derived(isLocalTarget ? '' : activeDeviceId);
  const isNodeOffline = $derived(Boolean(selectedNode && !selectedNode.online));
  const isTargetOffline = $derived(
    Boolean(
      isNodeOffline ||
        targetOfflineFlag ||
        (!isLocalTarget && acctUsageStore.quotaOfflineByDevice[activeDeviceId]),
    ),
  );
  const providers = $derived(qh.resolveQuotaChannelsForNode(selectedNode));

  const visibleEntries = $derived.by(() =>
    providers
      .map((prov) => {
        const vendorQuota = qh.resolveQuotaInfoForChannel(prov, quotasByVendor, isLocalTarget, activeDeviceId);
        const usage = isLocalTarget ? usageByVendor.get(prov.vendor) : undefined;
        const hasLoadedQuota = Boolean(vendorQuota && vendorQuota.dataSource !== 'unavailable');
        const probing = refreshing && prov.vendor === 'agy' && !hasLoadedQuota;
        const failed = failedVendors.includes(prov.vendor);
        return { prov, vendorQuota, usage, probing, failed };
      })
      .filter((entry) =>
        qh.shouldShowQuotaChannel(entry.vendorQuota, entry.usage, { probing: entry.probing, failed: entry.failed }),
      ),
  );

  function toneForPct(pct: number): SegmentTone {
    return pct < 10 ? 'danger' : pct < 25 ? 'warn' : 'accent';
  }

  function applySyncResult(res: Awaited<ReturnType<typeof qh.syncVendorQuotas>>): void {
    quotasByVendor = res.quotasByVendor;
    usageByVendor = res.usageByVendor;
    budgetLimitUsd = res.budgetLimitUsd;
    failedVendors = res.failedVendors;
    targetOfflineFlag = res.offline;
  }

  function selectHost(devId: string): void {
    if (!devId) return;
    syncGen += 1;
    hydratedHostSig = devId;
    hostMenuOpen = false;
    refreshing = false;
    failedVendors = [];
    acctUsageStore.setSelectedQuotaDevice(devId);
    const node = desktopNodes.find((n) => n.deviceId === devId) ?? null;
    const snap = qh.getCachedQuotaSnapshot(!node || node.isLocal ? '' : devId);
    quotasByVendor = snap.quotasByVendor;
    usageByVendor = snap.usageByVendor;
    budgetLimitUsd = snap.budgetLimitUsd;
    targetOfflineFlag = snap.offline || Boolean(node && !node.online);
    if (node && !node.online) return;
    if (snap.isStale || snap.quotasByVendor.size === 0) void refreshQuotas(false, devId);
  }

  async function refreshQuotas(force = false, targetDevId?: string): Promise<void> {
    const reqDevId = targetDevId ?? activeDeviceId;
    const reqNode = desktopNodes.find((n) => n.deviceId === reqDevId) ?? (targetDevId ? null : selectedNode);
    const reqIsLocal = !reqNode || reqNode.isLocal;
    if (reqNode && !reqNode.online) {
      targetOfflineFlag = true;
      return;
    }
    const channels = targetDevId ? qh.resolveQuotaChannelsForNode(reqNode) : providers;
    if (channels.length === 0 || (refreshing && !targetDevId)) return;
    const gen = ++syncGen;
    refreshing = true;
    const reqCacheKey = reqIsLocal ? '' : reqDevId;
    const prevMap = qh.getCachedQuotaSnapshot(reqCacheKey).quotasByVendor;
    const vendors = channels.map((p) => p.vendor);
    const syncOpts = { targetDeviceId: reqCacheKey, isLocalDevice: reqIsLocal };
    const isCurrent = () => !destroyed && gen === syncGen && reqDevId === activeDeviceId;
    try {
      const first = force
        ? (await Promise.all([
            qh.syncVendorQuotas(vendors, prevMap, { ...syncOpts, force: true }),
            qh.delayMs(qh.QUOTA_REFRESH_MIN_SPIN_MS),
          ]))[0]
        : await qh.syncVendorQuotas(vendors, prevMap, { ...syncOpts, force: false });
      if (!isCurrent()) return;
      applySyncResult(first);
      const staleVendors = vendors.filter((v) => first.quotasByVendor.get(v)?.dataSource === 'estimated');
      if (staleVendors.length > 0 && !first.offline && (force || open)) {
        const second = await qh.syncVendorQuotas(staleVendors, first.quotasByVendor, { ...syncOpts, force: !force });
        if (isCurrent()) applySyncResult(second);
      }
    } finally {
      if (!destroyed && gen === syncGen) refreshing = false;
    }
  }

  $effect(() => {
    const hostSig = activeDeviceId;
    const sig = providers
      .map((p) => `${p.vendor}:${p.id}:${p.active ? '1' : '0'}`)
      .sort()
      .join('|');
    if (acctUsageStore.selectedQuotaDeviceId && acctUsageStore.selectedQuotaDeviceId !== hostSig) {
      acctUsageStore.setSelectedQuotaDevice(hostSig);
    }
    if (hostSig !== lastHostSig) {
      const hadPrevHost = lastHostSig !== '';
      lastHostSig = hostSig;
      lastProviderSig = sig;
      if (hadPrevHost && hostSig !== hydratedHostSig) {
        syncGen += 1;
        hydratedHostSig = hostSig;
        hostMenuOpen = false;
        refreshing = false;
        failedVendors = [];
        const snap = qh.getCachedQuotaSnapshot(activeCacheKey);
        quotasByVendor = snap.quotasByVendor;
        usageByVendor = snap.usageByVendor;
        budgetLimitUsd = snap.budgetLimitUsd;
        targetOfflineFlag = snap.offline;
        if (open && (snap.isStale || snap.quotasByVendor.size === 0)) {
          void refreshQuotas(false, hostSig);
        }
      }
      return;
    }
    if (!sig) return;
    if (lastProviderSig && sig !== lastProviderSig) {
      failedVendors = [];
      if (open && !isNodeOffline) void refreshQuotas(false);
    }
    lastProviderSig = sig;
  });

  $effect(() => {
    if (open && !wasOpen) {
      wasOpen = true;
      hostMenuOpen = false;
      hydratedHostSig = activeDeviceId;
      if (desktopNodes.length <= 1) void clusterStore.refreshNodes().catch(() => {});
      const snap = qh.getCachedQuotaSnapshot(activeCacheKey);
      quotasByVendor = snap.quotasByVendor;
      usageByVendor = snap.usageByVendor;
      budgetLimitUsd = snap.budgetLimitUsd;
      targetOfflineFlag = snap.offline || Boolean(selectedNode && !selectedNode.online);
      const hasStale = Array.from(quotasByVendor.values()).some(
        (q) => q.dataSource === 'estimated',
      );
      if (!isNodeOffline && (snap.offline || snap.isStale || quotasByVendor.size === 0 || hasStale)) {
        void refreshQuotas(false);
      }
    } else if (!open) {
      wasOpen = false;
      hostMenuOpen = false;
    }
  });

  $effect(() => {
    destroyed = false;
    return () => {
      destroyed = true;
    };
  });

  $effect(() => {
    if (!open) return;
    const release = overlayGate.acquire('popover:quota');
    const detach = attachPopoverDismiss({
      id: 'quota-popover',
      getInsideElements: () => [popEl, triggerEl],
      onClose,
    });
    return () => {
      detach();
      release();
    };
  });
</script>

{#if open}
  <div
    bind:this={popEl}
    class="bf-pop"
    role="dialog"
    aria-label={t('账号额度状态')}
    data-testid="quota-popover"
  >
    <div class="bf-pop-head">
      <span class="bf-pop-title">{t('账号额度')}</span>
      <div class="bf-pop-right">
        {#if refreshing}
          <span class="bf-pop-syncing" role="status" data-testid="quota-syncing-indicator">
            {t('更新中…')}
          </span>
        {/if}
        <button
          type="button"
          class="bf-pop-ref"
          class:is-refreshing={refreshing}
          aria-label={isNodeOffline
            ? (isEn() ? 'Target host offline, cannot refresh' : '目标主机离线，无法刷新')
            : t('刷新额度')}
          aria-busy={refreshing ? 'true' : 'false'}
          data-testid="quota-refresh-btn"
          disabled={refreshing || isNodeOffline}
          onclick={() => void refreshQuotas(true)}
        >
          <span class="bf-pop-ref-ico" class:is-spinning={refreshing}>
            <UiIcon name="refresh" size={13.5} />
          </span>
        </button>
      </div>
    </div>

    {#if showHostSwitcher && selectedNode}
      <div class="bf-qp-host-bar">
        <button
          type="button"
          class="bf-qp-host-btn"
          data-testid="quota-host-switcher-btn"
          aria-label={isEn()
            ? `Switch quota host (${formatDeviceLabel(selectedNode.deviceId, selectedNode)})`
            : `切换额度主机（${formatDeviceLabel(selectedNode.deviceId, selectedNode)}）`}
          aria-expanded={hostMenuOpen ? 'true' : 'false'}
          onclick={() => (hostMenuOpen = !hostMenuOpen)}
        >
          <span class="bf-qp-host-dot is-online"></span>
          <span class="bf-qp-host-name">
            {formatDeviceLabel(selectedNode.deviceId, selectedNode)}
          </span>
          {#if selectedNode.isLocal}
            <span class="bf-qp-host-pill">{localHostPill}</span>
          {/if}
          <span class="bf-qp-host-chev" class:is-open={hostMenuOpen}>
            <UiIcon name="chevron-down" size={12} />
          </span>
        </button>
        {#if hostMenuOpen}
          <div
            class="bf-qp-host-list"
            role="radiogroup"
            aria-label={isEn() ? 'Select quota host' : '选择额度主机'}
            data-testid="quota-host-list"
          >
            {#each desktopNodes as node (node.deviceId)}
              {@const checked = node.deviceId === activeDeviceId}
              <button
                type="button"
                role="radio"
                aria-checked={checked ? 'true' : 'false'}
                class="bf-qp-host-opt"
                class:is-selected={checked}
                data-testid="quota-host-opt-{node.deviceId}"
                onclick={() => selectHost(node.deviceId)}
              >
                <span class="bf-qp-host-dot is-online"></span>
                <span class="bf-qp-host-name">{formatDeviceLabel(node.deviceId, node)}</span>
                {#if node.isLocal}
                  <span class="bf-qp-host-pill">{localHostPill}</span>
                {/if}
                {#if checked}
                  <span class="bf-qp-host-check"><UiIcon name="check" size={12} /></span>
                {/if}
              </button>
            {/each}
          </div>
        {/if}
      </div>
    {:else if desktopNodes.length === 1 && selectedNode}
      <div class="bf-qp-host-bar">
        <div class="bf-qp-host-single" data-testid="quota-host-single">
          <span class="bf-qp-host-dot is-online"></span>
          <span class="bf-qp-host-name">
            {formatDeviceLabel(selectedNode.deviceId, selectedNode)}
          </span>
          {#if selectedNode.isLocal}
            <span class="bf-qp-host-pill">{localHostPill}</span>
          {/if}
        </div>
      </div>
    {/if}

    {#if isTargetOffline}
      <div class="bf-qp-offline-banner" role="status" data-testid="quota-host-offline-banner">
        {visibleEntries.length > 0
          ? (isEn() ? 'Host offline · showing last cached snapshot' : '主机已离线 · 显示上次缓存快照')
          : (isEn() ? 'Target host offline, live quota unavailable' : '目标主机离线，暂无法获取实时额度')}
      </div>
    {/if}

    {#if providers.length === 0}
      <div class="bf-pop-empty">
        <p>{t('暂未连接模型账号，登录工具或添加 Key 后可查看实时额度。')}</p>
        <button
          type="button"
          class="bf-cfg-btn"
          onclick={() => {
            onClose();
            onOpenSettings();
          }}
        >
          {t('前往配置账号')}
        </button>
      </div>
    {:else if visibleEntries.length === 0}
      <div class="bf-pop-empty" data-testid="quota-idle-empty">
        <p>{t('已登录通道暂无配额数据或消耗，开始对话后自动展示。')}</p>
      </div>
    {:else}
      <div class="bf-qp-list">
        {#each visibleEntries as entry (entry.prov.id)}
          {@const prov = entry.prov}
          {@const vendorQuota = entry.vendorQuota}
          {@const card = qh.computeQuotaCardDisplay(
            vendorQuota,
            entry.usage,
            budgetLimitUsd,
            prov.active,
            { probing: entry.probing, healthy: prov.healthy, controlOnly },
          )}
          {@const bucketGroups = qh.groupQuotaBuckets(card.buckets, undefined, prov.vendor)}
          {@const todayTok = entry.usage?.todayTokens ?? 0}
          {@const vendorName = getVendorDisplayName(prov.vendor)}
          {@const planLabel = vendorQuota?.plan?.trim() ?? ''}
          {@const showPlanPill = Boolean(planLabel && planLabel.toLowerCase() !== vendorName.toLowerCase())}
          <div class="bf-qp-sec" data-testid="quota-channel-{prov.vendor}">
            <div class="bf-qp-top">
              <div class="bf-qp-id">
                <span class="bf-dot" class:is-ok={prov.healthy} class:is-off={!prov.healthy}></span>
                <span class="bf-qp-name">{vendorName}</span>
                {#if showPlanPill}
                  <span class="bf-qp-plan">{planLabel}</span>
                {/if}
              </div>
              {#if bucketGroups.length > 0}
                {#if todayTok > 0}
                  <div class="bf-qp-right-meta">
                    <span class="bf-qp-tok" data-testid="quota-channel-today-{prov.vendor}">
                      {t('今日 {tokens} tok', { tokens: qh.formatCompactTokens(todayTok) })}
                    </span>
                  </div>
                {/if}
              {:else}
                {@const primaryBadge = qh.resolvePrimaryQuotaBadge(bucketGroups, card.badgeText)}
                <div class="bf-qp-right-meta">
                  {#if todayTok > 0 && !primaryBadge.badgeText.includes('tok')}
                    <span class="bf-qp-tok" data-testid="quota-channel-today-{prov.vendor}">
                      {t('今日 {tokens} tok', { tokens: qh.formatCompactTokens(todayTok) })}
                    </span>
                  {/if}
                  <span
                    class="bf-qp-pct"
                    class:is-warn={primaryBadge.tone === 'warn'}
                    class:is-danger={primaryBadge.tone === 'danger'}
                    data-testid="quota-channel-badge-{prov.vendor}"
                    title={primaryBadge.badgeText}
                  >
                    {primaryBadge.badgeText}
                  </span>
                </div>
              {/if}
            </div>

            {#if bucketGroups.length > 0}
              <div class="bf-qb-list" data-testid="quota-buckets-{prov.vendor}">
                {#each bucketGroups as grp (grp.groupLabel)}
                  {@const shortPool = qh.formatShortQuotaPoolLabel(grp.groupLabel)}
                  <div
                    class="bf-qb-pool"
                    data-testid={grp.isCurrent || bucketGroups.length === 1
                      ? 'quota-pool-current'
                      : 'quota-pool-secondary'}
                  >
                    {#if bucketGroups.length > 1 && (shortPool || grp.groupLabel)}
                      <span class="bf-qb-pool-name" title={grp.groupLabel}>
                        {shortPool || grp.groupLabel}
                      </span>
                    {/if}
                    {#each grp.buckets as b (b.key)}
                      <div class="bf-qb-item" data-testid="quota-bucket-item">
                        <span class="bf-qb-win">{b.windowLabel}</span>
                        <div class="bf-qb-bar">
                          <SegmentedBar
                            percent={b.pct}
                            segments={4}
                            tone={toneForPct(b.pct)}
                            height={6}
                            gap={4}
                            ariaLabel="{grp.groupLabel} {b.windowLabel}"
                          />
                        </div>
                        <span
                          class="bf-qb-meta"
                          class:is-warn={b.barLow && !b.barDanger}
                          class:is-danger={b.barDanger}
                          title={b.resetText}
                        >
                          {b.pct}%{#if b.compactResetText}{' · '}{b.compactResetText}{/if}
                        </span>
                      </div>
                    {/each}
                  </div>
                {/each}
              </div>
            {:else}
              <SegmentedBar
                percent={card.barPct}
                segments={4}
                tone={toneForPct(card.barPct)}
                height={6}
                gap={4}
                ariaLabel="{getVendorDisplayName(prov.vendor)} 剩余额度"
              />
              {#if card.metaLeft}
                <div class="bf-qp-subline">
                  <span title={card.metaLeft}>{card.metaLeft}</span>
                </div>
              {/if}
            {/if}

            {#if entry.failed}
              <div class="bf-qp-stale-row">
                <span class="bf-qp-stale" data-testid="quota-stale-badge-{prov.vendor}">
                  {vendorQuota && vendorQuota.dataSource !== 'unavailable'
                    ? t('上次快照（刷新失败）')
                    : t('刷新失败')}
                </span>
              </div>
            {/if}
          </div>
        {/each}
      </div>
    {/if}

    <div class="bf-pop-foot">
      <button
        type="button"
        class="bf-link-btn"
        data-testid="quota-manage-usage-btn"
        onclick={() => (onClose(), onOpenUsage())}
      >
        {t('用量')}
      </button>
      <button
        type="button"
        class="bf-link-btn"
        data-testid="quota-manage-accounts-btn"
        onclick={() => (onClose(), onOpenSettings())}
      >
        {t('管理账号 ›')}
      </button>
    </div>
  </div>
{/if}

<script lang="ts">
  import './composer_model_popover.css';
  import { untrack } from 'svelte';
  import type { VendorId } from '@botflow/core/protocol';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { resolveModelFamilyBrand } from '../../lib/model_brand';
  import { resolveCleanModelLabel } from '../../lib/model_display';
  import {
    aggregateBaseModels,
    findBaseModelForId,
    resolveModelIdForTier,
    type AggregatedBaseModel,
  } from '../../lib/model_tiers';
  import {
    getVendorDisplayName,
    isVendorActiveForSelection,
    resolveVendorConnectionState,
  } from '../../lib/vendor_connection';
  import { isControlOnlyHost } from '../../app/host_platform_adapter';
  import { acctUsageStore } from '../../bindings/acct_usage.svelte';
  import { catalogStore } from '../../bindings/catalog.svelte';
  import { clusterStore, formatDeviceLabel } from '../../bindings/cluster.svelte';
  import { routerStore } from '../../bindings/router.svelte';
  import { workspaceStore } from '../../bindings/workspace.svelte';
  import { BrandLogo, UiIcon } from '../common';
  import ComposerExecDeviceSection from './ComposerExecDeviceSection.svelte';
  import ComposerTierFooter from './ComposerTierFooter.svelte';
  import type { CodexServiceTier, ComposerVendorCapability } from './composer_selection';

  interface Props {
    open: boolean;
    botId?: number;
    execDeviceId?: string;
    catalog: readonly ComposerVendorCapability[];
    currentVendor: ComposerVendorCapability | null;
    selectedVendor: VendorId;
    selectedModel: string;
    selectedTier: string;
    tiers?: readonly string[];
    supportsServiceTier?: boolean;
    selectedServiceTier?: CodexServiceTier;
    onPickModel: (vendorId: VendorId, modelId: string, tier: string) => void;
    onSelectTier?: (tier: string) => void;
    onSelectServiceTier?: (serviceTier: CodexServiceTier) => void;
  }

  let {
    open,
    botId,
    execDeviceId,
    catalog,
    currentVendor,
    selectedVendor,
    selectedModel,
    selectedTier,
    tiers,
    supportsServiceTier = false,
    selectedServiceTier = '',
    onPickModel,
    onSelectTier,
    onSelectServiceTier,
  }: Props = $props();

  const expandScopeKey = $derived(`${open ? '1' : '0'}:${selectedVendor}`);
  let manualExpandOverride = $state<{ scope: string; vendor: VendorId | null } | null>(null);
  let loadingGenState = $state<number | null>(null);
  let refreshGeneration = 0;

  const loadingDevices = $derived(open && loadingGenState !== null);
  const manualExpandedVendor = $derived<VendorId | null | undefined>(
    manualExpandOverride?.scope === expandScopeKey ? manualExpandOverride.vendor : undefined,
  );

  const controlOnly = $derived(isControlOnlyHost());
  const bot = $derived(botId ? (workspaceStore.getBot(botId) ?? null) : null);
  const computeNodes = $derived(clusterStore.getComputeNodes());
  const localNode = $derived(computeNodes.find((n) => n.isLocal) ?? computeNodes[0] ?? null);
  const currentExecDeviceId = $derived(
    execDeviceId || bot?.execDeviceId || localNode?.deviceId || clusterStore.status.localDeviceId || '',
  );
  const catalogOffline = $derived(catalogStore.isDeviceCatalogOffline(currentExecDeviceId));
  const currentExecNode = $derived(
    clusterStore.nodes.find((n) => n.deviceId === currentExecDeviceId) ?? localNode,
  );
  const currentExecLabel = $derived.by(() => {
    if (currentExecNode) {
      const raw = formatDeviceLabel(currentExecNode.deviceId, currentExecNode);
      if (raw === '当前连接电脑' || raw === '本机电脑') return t(raw);
      return raw;
    }
    return clusterStore.status.primaryDeviceName || (controlOnly ? t('当前连接') : t('本机'));
  });
  const execSectionVisible = $derived(Boolean(bot));
  const displayDeviceNodes = $derived(computeNodes.length ? computeNodes : currentExecNode ? [currentExecNode] : []);
  const canSwitchExecDevice = $derived(Boolean(bot && computeNodes.length > 0));
  const modelsRefreshing = $derived(Boolean(catalogStore.refreshingKey));

  function refreshDevices(id?: number): void {
    const generation = ++refreshGeneration;
    loadingGenState = generation;
    void clusterStore.refreshCluster(id).catch(() => undefined).finally(() => {
      if (generation === refreshGeneration) loadingGenState = null;
    });
  }

  $effect(() => {
    if (!open) return;
    const bid = botId;
    const generation = ++refreshGeneration;
    if (bid && bid > 0 && untrack(() => computeNodes.length) <= 1) {
      queueMicrotask(() => {
        if (generation !== refreshGeneration) return;
        loadingGenState = generation;
        void clusterStore.refreshCluster(bid).catch(() => undefined).finally(() => {
          if (generation === refreshGeneration) loadingGenState = null;
        });
      });
    }
    const targetDev = untrack(() => currentExecDeviceId);
    if ((execDeviceId || bot?.execDeviceId) && !untrack(() => catalogStore.getDeviceBucket(targetDev))) {
      void catalogStore.refreshCatalog(false, targetDev).catch(() => undefined);
    }
    return () => { ++refreshGeneration; };
  });

  const explicitExecDeviceId = $derived((execDeviceId || bot?.execDeviceId || '').trim());
  const exactLocalDeviceId = $derived(
    (clusterStore.nodes.find((n) => n.isLocal)?.deviceId || clusterStore.status.localDeviceId || '').trim(),
  );
  const exactExecNode = $derived(
    explicitExecDeviceId ? (clusterStore.nodes.find((n) => n.deviceId === explicitExecDeviceId) ?? null) : null,
  );
  const quotaDeviceKey = $derived(
    !explicitExecDeviceId || exactExecNode?.isLocal === true || (exactLocalDeviceId !== '' && explicitExecDeviceId === exactLocalDeviceId)
      ? '__local__'
      : explicitExecDeviceId,
  );
  const hostQuotaByVendor = $derived(
    acctUsageStore.quotaByDevice[quotaDeviceKey] ??
      (quotaDeviceKey === '__local__' && exactLocalDeviceId ? acctUsageStore.quotaByDevice[exactLocalDeviceId] : undefined),
  );
  const connCtx = $derived({
    harnessDiag: catalogStore.harnessDiag,
    providers: acctUsageStore.providers,
    quotaByProvider: quotaDeviceKey === '__local__' ? acctUsageStore.quotaByProvider : undefined,
    quotaByDeviceVendor: hostQuotaByVendor,
  });

  const nonReservedCatalog = $derived(catalog.filter((v) => !v.reserved));
  const readyVendors = $derived(nonReservedCatalog.filter((v) => isVendorActiveForSelection(v.id, connCtx)));
  const visibleVendors = $derived(readyVendors.length > 0 ? readyVendors : nonReservedCatalog);

  const vendorGroupState = $derived.by(() => {
    const out: Array<{
      vendor: ComposerVendorCapability;
      displayName: string;
      quotaBadge: string;
      bases: AggregatedBaseModel[];
      hadAnyModels: boolean;
    }> = [];
    let hadAnyRawModels = false;
    for (const v of visibleVendors) {
      const conn = resolveVendorConnectionState(v.id, connCtx);
      const rawModels = v.models.length > 0 ? v.models : v.defaultModel ? [v.defaultModel] : [];
      const bases = aggregateBaseModels({
        vendorId: v.id, models: rawModels, modelLabels: v.modelLabels,
        vendorTiers: v.reasoningTiers, defaultTier: v.defaultTier,
      });
      if (bases.length > 0) hadAnyRawModels = true;
      const curSelectedBase = v.id === selectedVendor ? findBaseModelForId(bases, selectedModel) : null;
      const filteredBases = bases.filter((b) => curSelectedBase?.baseId === b.baseId || catalogStore.isModelVisible(v.id, b.baseId));
      if (filteredBases.length === 0) continue;
      out.push({
        vendor: v,
        displayName: getVendorDisplayName(v.id),
        quotaBadge: conn.quotaPercent !== null ? t('剩余 {pct}%', { pct: conn.quotaPercent }) : '',
        bases: filteredBases,
        hadAnyModels: bases.length > 0,
      });
    }
    return { groups: out, hadAnyRawModels };
  });

  const vendorGroups = $derived(vendorGroupState.groups);
  const hadAnyRawModels = $derived(vendorGroupState.hadAnyRawModels);
  const allModelsHidden = $derived(vendorGroups.length === 0);
  const isMultiVendor = $derived(vendorGroups.length > 1);
  const defaultExpandedVendor = $derived<VendorId | null>(
    vendorGroups.some((g) => g.vendor.id === selectedVendor) ? selectedVendor : (vendorGroups[0]?.vendor.id ?? null),
  );

  const expandedVendor = $derived.by<VendorId | null>(() => {
    if (!isMultiVendor) return vendorGroups[0]?.vendor.id ?? null;
    if (manualExpandedVendor === null) return null;
    if (manualExpandedVendor && vendorGroups.some((g) => g.vendor.id === manualExpandedVendor)) return manualExpandedVendor;
    return defaultExpandedVendor;
  });

  const activeGroupBase = $derived.by(() => {
    const grp = vendorGroups.find((g) => g.vendor.id === selectedVendor);
    return grp ? findBaseModelForId(grp.bases, selectedModel) : null;
  });
  const tierChoices = $derived<readonly string[]>(tiers && tiers.length > 0 ? tiers : (activeGroupBase?.tiers ?? []));
  const hasMultiTiers = $derived(tierChoices.length > 1);
  const hasServiceTier = $derived(supportsServiceTier || currentVendor?.supportsFast === true || currentVendor?.id === 'codex');
  const showFooter = $derived(hasMultiTiers || hasServiceTier || execSectionVisible);

  function pickBase(vendor: ComposerVendorCapability, base: AggregatedBaseModel): void {
    const desiredTier = vendor.id === selectedVendor ? selectedTier : vendor.defaultTier;
    const resolved = resolveModelIdForTier(base, desiredTier, base.defaultModelId);
    onPickModel(vendor.id, resolved.modelId, resolved.tier || vendor.defaultTier);
  }
</script>

{#if open}
  <div class="bf-cp-pop bf-cmp-pop is-open" role="dialog" aria-modal="true" aria-label={t('选择模型')} data-testid="composer-model-popover">
    <div class="bf-cmp-head">
      <span class="bf-cmp-title">{t('选择模型')}</span>
      <span class="bf-cmp-item-right">
        {#if catalogOffline}
          <span class="bf-cmp-item-hint" data-testid="composer-model-stale-hint">
            {isEn() ? 'Device offline · cached models' : '设备离线 · 缓存模型'}
          </span>
        {/if}
        <button type="button" class="bf-cmp-link-btn" data-testid="composer-refresh-models-btn" disabled={modelsRefreshing}
          aria-label={isEn() ? 'Refresh models' : '刷新模型'}
          onclick={() => void catalogStore.forceRefreshModels({ deviceId: currentExecDeviceId || undefined })}>
          <UiIcon name="refresh" size={12} />
          <span>{modelsRefreshing ? (isEn() ? 'Refreshing…' : '刷新中…') : (isEn() ? 'Refresh' : '刷新模型')}</span>
        </button>
      </span>
    </div>
    {#if catalogStore.refreshNotice}
      <div class="bf-cmp-item-hint" role="status" data-testid="composer-refresh-models-notice">{catalogStore.refreshNotice}</div>
    {:else if catalogStore.refreshError}
      <div class="bf-cmp-refresh-err" role="alert" data-testid="composer-refresh-models-error">{catalogStore.refreshError}</div>
    {/if}

    <div class="bf-cmp-groups" data-testid="composer-model-groups">
      {#if allModelsHidden}
        <div class="bf-cmp-empty bf-cmp-empty-stack" data-testid="composer-model-all-hidden">
          <span>{hadAnyRawModels ? t('所有模型均已隐藏，可在设置 → Bot 模型与权限中恢复显示') : t('暂无可用模型，请先在设置中同步或开启厂商模型')}</span>
          <button type="button" class="bf-cmp-cfg-btn" data-testid="composer-model-open-settings"
            onclick={() => routerStore.openSettings(hadAnyRawModels ? 'permissions' : 'accounts')}>
            {hadAnyRawModels ? t('前往设置恢复模型') : t('前往设置配置厂商')}
          </button>
        </div>
      {:else}
        {#each vendorGroups as grp (grp.vendor.id)}
          {@const isExpanded = !isMultiVendor || expandedVendor === grp.vendor.id}
          <div class="bf-cmp-grp" class:is-accordion={isMultiVendor} class:is-open={isExpanded} data-testid="composer-vendor-group-{grp.vendor.id}">
            {#if isMultiVendor}
              <button type="button" class="bf-cmp-acc-head" class:is-open={isExpanded} aria-expanded={isExpanded}
                data-testid="composer-vendor-toggle-{grp.vendor.id}"
                onclick={() => (manualExpandOverride = { scope: expandScopeKey, vendor: expandedVendor === grp.vendor.id ? null : grp.vendor.id })}>
                <span class="bf-cmp-acc-left">
                  <UiIcon name={isExpanded ? 'chevron-down' : 'chevron-right'} size={14} />
                  <BrandLogo brand={grp.vendor.id} size={14} />
                  <span class="bf-cmp-acc-name">{grp.displayName}</span>
                  {#if grp.vendor.id === selectedVendor}<span class="bf-cmp-cur-pill">{t('当前')}</span>{/if}
                </span>
                <span class="bf-cmp-acc-right">
                  {#if grp.quotaBadge}<span class="bf-cmp-grp-quota">{grp.quotaBadge}</span>{/if}
                  <span class="bf-cmp-acc-cnt">{t('{count} 个模型', { count: grp.bases.length })}</span>
                </span>
              </button>
            {:else}
              <div class="bf-cmp-grp-head">
                <span class="bf-cmp-grp-left">
                  <BrandLogo brand={grp.vendor.id} size={13} />
                  <span class="bf-cmp-grp-name">{grp.displayName}</span>
                </span>
                {#if grp.quotaBadge}<span class="bf-cmp-grp-quota">{grp.quotaBadge}</span>{/if}
              </div>
            {/if}
            {#if isExpanded}
              {#if grp.bases.length === 0}
                <div class="bf-cmp-empty">{grp.hadAnyModels ? t('该厂商下所有模型均已隐藏') : t('连接后自动同步模型列表')}</div>
              {:else}
                <div class="bf-cmp-list">
                  {#each grp.bases as base (base.baseId)}
                    {@const isSelected = grp.vendor.id === selectedVendor && activeGroupBase?.baseId === base.baseId}
                    {@const isHiddenBase = !catalogStore.isModelVisible(grp.vendor.id, base.baseId)}
                    {@const itemLabel = resolveCleanModelLabel({ modelId: base.defaultModelId || base.baseId, vendorId: grp.vendor.id, modelLabels: grp.vendor.modelLabels, baseLabel: base.label })}
                    {@const itemBrand = resolveModelFamilyBrand(base.defaultModelId || base.baseId, itemLabel, grp.vendor.id)}
                    <button type="button" class="bf-cmp-item" class:is-active={isSelected}
                      data-testid="composer-model-item-{grp.vendor.id}-{base.baseId}" data-base-id={base.baseId}
                      onclick={() => pickBase(grp.vendor, base)}>
                      <span class="bf-cmp-item-left">
                        <BrandLogo brand={itemBrand} size={14} />
                        <span class="bf-cmp-item-name" title={itemLabel}>{itemLabel}</span>
                      </span>
                      <span class="bf-cmp-item-right">
                        {#if isHiddenBase}<span class="bf-cmp-item-hint" data-testid="composer-model-hidden-badge">{t('已隐藏')}</span>{/if}
                        {#if base.tiers.length > 1}<span class="bf-cmp-item-hint">{t('{count} 档思考', { count: base.tiers.length })}</span>{/if}
                        {#if isSelected}<UiIcon name="check" size={14} />{/if}
                      </span>
                    </button>
                  {/each}
                </div>
              {/if}
            {/if}
          </div>
        {/each}
      {/if}
    </div>

    {#if showFooter}
      <div class="bf-cmp-tier-foot" data-testid="composer-tier-footer">
        <ComposerTierFooter {hasMultiTiers} {tierChoices} {selectedTier} {hasServiceTier} {selectedServiceTier} {onSelectTier} {onSelectServiceTier} />
        {#if execSectionVisible}
          <ComposerExecDeviceSection
            {open} {bot} {selectedVendor} {controlOnly} {computeNodes} {displayDeviceNodes}
            {currentExecDeviceId} {currentExecLabel} {canSwitchExecDevice} {loadingDevices}
            onRefreshDevices={refreshDevices}
          />
        {/if}
      </div>
    {/if}
  </div>
{/if}

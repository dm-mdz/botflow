<script lang="ts">
  import './composer-model-popover.css';
  import { untrack } from 'svelte';
  import type { VendorId } from '../../gen/vendors.gen';
  import { BF_ERRORS } from '../../gen/rpc.gen';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import {
    aggregateBaseModels,
    findBaseModelForId,
    formatThinkingTierPill,
    resolveModelIdForTier,
    type AggregatedBaseModel,
  } from '../../lib/model-tiers';
  import {
    getVendorDisplayName,
    isVendorActiveForSelection,
    resolveVendorConnectionState,
  } from '../../lib/vendor-connection';
  import { RpcError } from '../../rpc/client';
  import { isControlOnlyHost } from '../../rpc/host_bridge';
  import { acctUsageStore } from '../../stores/acct_usage.svelte';
  import { catalogStore } from '../../stores/catalog.svelte';
  import { clusterStore, formatDeviceLabel, mapExecSwitchError, type ClusterNode } from '../../stores/cluster.svelte';
  import { presenceStore } from '../../stores/presence.svelte';
  import { routerStore } from '../../stores/router.svelte';
  import { workspaceStore } from '../../stores/workspace.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import type { CodexServiceTier, ComposerVendorCapability } from './composer-selection';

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

  let manualExpandedVendor = $state<VendorId | null | undefined>(undefined);
  let deviceListOpen = $state(false);
  let switchingDevice = $state(false);
  let loadingDevices = $state(false);
  let refreshGeneration = 0;
  let switchDeviceNotice = $state<string | null>(null);
  let switchDeviceError = $state<string | null>(null);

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
    loadingDevices = true;
    void clusterStore.refreshCluster(id).catch(() => undefined).finally(() => {
      if (generation === refreshGeneration) loadingDevices = false;
    });
  }

  $effect(() => {
    loadingDevices = false;
    if (!open) { deviceListOpen = false; return; }
    switchDeviceNotice = null;
    switchDeviceError = null;
    if (botId && botId > 0 && untrack(() => computeNodes.length) <= 1) {
      refreshDevices(botId);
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
    explicitExecDeviceId
      ? (clusterStore.nodes.find((n) => n.deviceId === explicitExecDeviceId) ?? null)
      : null,
  );
  const quotaDeviceKey = $derived(
    !explicitExecDeviceId ||
      exactExecNode?.isLocal === true ||
      (exactLocalDeviceId !== '' && explicitExecDeviceId === exactLocalDeviceId)
      ? '__local__'
      : explicitExecDeviceId,
  );
  const hostQuotaByVendor = $derived(
    acctUsageStore.quotaByDevice[quotaDeviceKey] ??
      (quotaDeviceKey === '__local__' && exactLocalDeviceId
        ? acctUsageStore.quotaByDevice[exactLocalDeviceId]
        : undefined),
  );
  const connCtx = $derived({
    harnessDiag: catalogStore.harnessDiag,
    providers: acctUsageStore.providers,
    quotaByProvider: quotaDeviceKey === '__local__' ? acctUsageStore.quotaByProvider : undefined,
    quotaByDeviceVendor: hostQuotaByVendor,
  });

  const nonReservedCatalog = $derived(catalog.filter((v) => !v.reserved));
  const readyVendors = $derived(
    nonReservedCatalog.filter((v) => isVendorActiveForSelection(v.id, connCtx)),
  );
  const visibleVendors = $derived(
    readyVendors.length > 0 ? readyVendors : nonReservedCatalog,
  );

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
        vendorId: v.id,
        models: rawModels,
        modelLabels: v.modelLabels,
        vendorTiers: v.reasoningTiers,
        defaultTier: v.defaultTier,
      });
      if (bases.length > 0) hadAnyRawModels = true;
      const curSelectedBase =
        v.id === selectedVendor ? findBaseModelForId(bases, selectedModel) : null;
      const filteredBases = bases.filter((b) => {
        const isCurSelected = curSelectedBase?.baseId === b.baseId;
        return isCurSelected || catalogStore.isModelVisible(v.id, b.baseId);
      });
      if (filteredBases.length === 0) {
        continue;
      }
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
    vendorGroups.some((g) => g.vendor.id === selectedVendor)
      ? selectedVendor
      : (vendorGroups[0]?.vendor.id ?? null),
  );

  $effect(() => {
    void open;
    void selectedVendor;
    manualExpandedVendor = undefined;
  });

  const expandedVendor = $derived.by<VendorId | null>(() => {
    if (!isMultiVendor) return vendorGroups[0]?.vendor.id ?? null;
    if (manualExpandedVendor === null) return null;
    if (manualExpandedVendor && vendorGroups.some((g) => g.vendor.id === manualExpandedVendor)) {
      return manualExpandedVendor;
    }
    return defaultExpandedVendor;
  });

  const activeGroupBase = $derived.by(() => {
    const grp = vendorGroups.find((g) => g.vendor.id === selectedVendor);
    return grp ? findBaseModelForId(grp.bases, selectedModel) : null;
  });

  const tierChoices = $derived<readonly string[]>(
    tiers && tiers.length > 0 ? tiers : (activeGroupBase?.tiers ?? []),
  );
  const hasMultiTiers = $derived(tierChoices.length > 1);
  const hasServiceTier = $derived(
    supportsServiceTier || currentVendor?.supportsFast === true || currentVendor?.id === 'codex',
  );
  const showTierFooter = $derived(hasMultiTiers || hasServiceTier);

  const showFooter = $derived(showTierFooter || execSectionVisible);

  function pickBase(vendor: ComposerVendorCapability, base: AggregatedBaseModel): void {
    const desiredTier = vendor.id === selectedVendor ? selectedTier : vendor.defaultTier;
    const resolved = resolveModelIdForTier(base, desiredTier, base.defaultModelId);
    onPickModel(vendor.id, resolved.modelId, resolved.tier || vendor.defaultTier);
  }

  async function handleSelectExecDevice(targetDeviceId: string): Promise<void> {
    if (!bot || !targetDeviceId || targetDeviceId === currentExecDeviceId || switchingDevice) return;
    switchingDevice = true;
    switchDeviceNotice = null;
    switchDeviceError = null;
    const presence = presenceStore.get(bot.id);
    const isBusy = presence.state === 'STARTING' || presence.state === 'STREAMING';
    try {
      const res = await clusterStore.switchBotExecDevice({
        botId: bot.id,
        botUid: bot.botUid,
        vendor: selectedVendor,
        targetDeviceId,
        expectedBindEpoch: bot.bindEpoch,
        mode: isBusy ? 'wait_idle' : 'reject',
      });
      if (res.state === 'pending') {
        const targetNode = computeNodes.find((n) => n.deviceId === targetDeviceId);
        switchDeviceNotice = t('待当前轮次结束后切换至 {device}', { device: formatDeviceLabel(targetDeviceId, targetNode) });
      }
      void catalogStore.refreshCatalog(false, targetDeviceId).catch(() => undefined);
    } catch (err) {
      switchDeviceError = mapExecSwitchError(err, selectedVendor);
      if (err instanceof RpcError && err.code === BF_ERRORS.BF_CLUSTER_E_STALE_EPOCH) {
        void clusterStore.refreshCluster(bot.id).catch(() => undefined);
      }
    } finally {
      switchingDevice = false;
    }
  }
</script>

{#if open}
  <div
    class="bf-cp-pop bf-cmp-pop is-open"
    role="dialog"
    aria-modal="true"
    aria-label={t('选择模型')}
    data-testid="composer-model-popover"
  >
    <div class="bf-cmp-head">
      <span class="bf-cmp-title">{t('选择模型')}</span>
      <span class="bf-cmp-item-right">
        {#if catalogOffline}
          <span class="bf-cmp-item-hint" data-testid="composer-model-stale-hint">
            {isEn() ? 'Device offline · cached models' : '设备离线 · 缓存模型'}
            <button
              type="button"
              class="bf-cmp-cfg-btn"
              data-testid="composer-model-refresh-btn"
              onclick={() => void catalogStore.refreshCatalog(true, currentExecDeviceId || undefined)}
            >{t('刷新')}</button>
          </span>
        {/if}
        <button
          type="button"
          class="bf-cmp-link-btn"
          data-testid="composer-refresh-models-btn"
          disabled={modelsRefreshing}
          aria-label={isEn() ? 'Refresh models' : '刷新模型'}
          onclick={() => void catalogStore.forceRefreshModels({ deviceId: currentExecDeviceId || undefined })}
        >
          <UiIcon name="refresh" size={12} />
          <span>{modelsRefreshing ? (isEn() ? 'Refreshing…' : '刷新中…') : (isEn() ? 'Refresh' : '刷新模型')}</span>
        </button>
      </span>
    </div>
    {#if catalogStore.refreshNotice}
      <div class="bf-cmp-item-hint" role="status" data-testid="composer-refresh-models-notice">{catalogStore.refreshNotice}</div>
    {:else if catalogStore.refreshError}
      <div class="bf-cmp-dev-err" role="alert" data-testid="composer-refresh-models-error">{catalogStore.refreshError}</div>
    {/if}

    <div class="bf-cmp-groups" data-testid="composer-model-groups">
      {#if allModelsHidden}
        <div class="bf-cmp-empty bf-cmp-empty-stack" data-testid="composer-model-all-hidden">
          <span>
            {hadAnyRawModels
              ? t('所有模型均已隐藏，可在设置 → Bot 模型与权限中恢复显示')
              : t('暂无可用模型，请先在设置中同步或开启厂商模型')}
          </span>
          <button
            type="button"
            class="bf-cmp-cfg-btn"
            data-testid="composer-model-open-settings"
            onclick={() => routerStore.openSettings(hadAnyRawModels ? 'permissions' : 'accounts')}
          >
            {hadAnyRawModels ? t('前往设置恢复模型') : t('前往设置配置厂商')}
          </button>
        </div>
      {:else}
      {#each vendorGroups as grp (grp.vendor.id)}
        {@const isExpanded = !isMultiVendor || expandedVendor === grp.vendor.id}
        <div
          class="bf-cmp-grp"
          class:is-accordion={isMultiVendor}
          class:is-open={isExpanded}
          data-testid="composer-vendor-group-{grp.vendor.id}"
        >
          {#if isMultiVendor}
            <button
              type="button"
              class="bf-cmp-acc-head"
              class:is-open={isExpanded}
              aria-expanded={isExpanded}
              data-testid="composer-vendor-toggle-{grp.vendor.id}"
              onclick={() =>
                (manualExpandedVendor = expandedVendor === grp.vendor.id ? null : grp.vendor.id)}
            >
              <span class="bf-cmp-acc-left">
                <UiIcon name={isExpanded ? 'chevron-down' : 'chevron-right'} size={14} />
                <span class="bf-cmp-acc-name">{grp.displayName}</span>
                {#if grp.vendor.id === selectedVendor}
                  <span class="bf-cmp-cur-pill">{t('当前')}</span>
                {/if}
              </span>
              <span class="bf-cmp-acc-right">
                {#if grp.quotaBadge}
                  <span class="bf-cmp-grp-quota">{grp.quotaBadge}</span>
                {/if}
                <span class="bf-cmp-acc-cnt">
                  {t('{count} 个模型', { count: grp.bases.length })}
                </span>
              </span>
            </button>
          {:else}
            <div class="bf-cmp-grp-head">
              <span class="bf-cmp-grp-name">{grp.displayName}</span>
              {#if grp.quotaBadge}
                <span class="bf-cmp-grp-quota">{grp.quotaBadge}</span>
              {/if}
            </div>
          {/if}
          {#if isExpanded}
            {#if grp.bases.length === 0}
              <div class="bf-cmp-empty">
                {grp.hadAnyModels
                  ? t('该厂商下所有模型均已隐藏')
                  : t('连接后自动同步模型列表')}
              </div>
            {:else}
              <div class="bf-cmp-list">
                {#each grp.bases as base (base.baseId)}
                  {@const isSelected =
                    grp.vendor.id === selectedVendor && activeGroupBase?.baseId === base.baseId}
                  {@const isHiddenBase = !catalogStore.isModelVisible(grp.vendor.id, base.baseId)}
                  <button
                    type="button"
                    class="bf-cmp-item"
                    class:is-active={isSelected}
                    data-testid="composer-model-item-{grp.vendor.id}-{base.baseId}"
                    data-base-id={base.baseId}
                    onclick={() => pickBase(grp.vendor, base)}
                  >
                    <span class="bf-cmp-item-name" title={base.label}>{base.label}</span>
                    <span class="bf-cmp-item-right">
                      {#if isHiddenBase}
                        <span class="bf-cmp-item-hint" data-testid="composer-model-hidden-badge">
                          {t('已隐藏')}
                        </span>
                      {/if}
                      {#if base.tiers.length > 1}
                        <span class="bf-cmp-item-hint">
                          {t('{count} 档思考', { count: base.tiers.length })}
                        </span>
                      {/if}
                      {#if isSelected}
                        <UiIcon name="check" size={14} />
                      {/if}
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
        {#if hasMultiTiers}
          <div class="bf-cmp-tier-row" data-testid="composer-tier-section">
            <span class="bf-cmp-tier-title">
              <UiIcon name="brain" size={13} />
              <span>{t('思考强度')}</span>
            </span>
            <div
              class="bf-cmp-tier-seg"
              role="radiogroup"
              aria-label={t('选择思考强度')}
              data-testid="composer-tier-group"
            >
              {#each tierChoices as tier (tier)}
                {@const active = selectedTier === tier}
                <button
                  type="button"
                  role="radio"
                  class="bf-cmp-tier-btn"
                  class:is-active={active}
                  aria-checked={active}
                  data-testid="composer-tier-btn-{tier}"
                  data-tier={tier}
                  onclick={() => onSelectTier?.(tier)}
                >
                  {formatThinkingTierPill(tier, true)}
                </button>
              {/each}
            </div>
          </div>
        {/if}

        {#if hasServiceTier}
          <div class="bf-cmp-tier-row" data-testid="composer-service-tier-section">
            <span class="bf-cmp-tier-title">
              <UiIcon name="zap" size={13} />
              <span>{t('响应档位')}</span>
            </span>
            <div
              class="bf-cmp-tier-seg"
              role="radiogroup"
              aria-label={t('选择响应档位')}
              data-testid="composer-service-tier-group"
            >
              <button
                type="button"
                role="radio"
                class="bf-cmp-tier-btn"
                class:is-active={!selectedServiceTier || selectedServiceTier === 'default'}
                aria-checked={!selectedServiceTier || selectedServiceTier === 'default'}
                data-testid="composer-service-tier-standard"
                onclick={() => onSelectServiceTier?.('')}
              >
                {t('标准')}
              </button>
              <button
                type="button"
                role="radio"
                class="bf-cmp-tier-btn is-fast"
                class:is-active={selectedServiceTier === 'fast'}
                aria-checked={selectedServiceTier === 'fast'}
                data-testid="composer-service-tier-fast"
                onclick={() => onSelectServiceTier?.('fast')}
              >
                <UiIcon name="zap" size={11} />
                <span>Fast</span>
              </button>
              <button
                type="button"
                role="radio"
                class="bf-cmp-tier-btn is-flex"
                class:is-active={selectedServiceTier === 'flex'}
                aria-checked={selectedServiceTier === 'flex'}
                title={isEn() ? 'Flex Eco: low-priority elastic compute for non-urgent tasks' : 'Flex 弹性节能：低优先弹性算力，适合非紧急任务'}
                data-testid="composer-service-tier-flex"
                onclick={() => onSelectServiceTier?.('flex')}
              >
                <UiIcon name="leaf" size={11} strokeWidth={1.9} />
                <span>Flex</span>
              </button>
            </div>
          </div>
        {/if}
        {#if execSectionVisible}
          <div
            class="bf-cmp-dev-acc"
            class:is-open={deviceListOpen}
            data-testid="composer-exec-device-section"
          >
            <button
              type="button"
              class="bf-cmp-dev-acc-head"
              aria-expanded={deviceListOpen}
              data-testid="composer-exec-device-toggle"
              onclick={() => (deviceListOpen = !deviceListOpen)}
            >
              <span class="bf-cmp-dev-acc-left">
                <UiIcon name={deviceListOpen ? 'chevron-down' : 'chevron-right'} size={13} />
                <span class="bf-cmp-dev-acc-title">{t('工作设备')}</span>
              </span>
              <span class="bf-cmp-dev-acc-cur" title={currentExecLabel}>
                {switchingDevice ? t('切换中…') : currentExecLabel}
              </span>
            </button>
            {#if deviceListOpen}
              <div
                class="bf-cmp-dev-list"
                role="radiogroup"
                aria-label={t('切换工作设备')}
                data-testid="composer-exec-device-list"
              >
                {#each displayDeviceNodes as node (node.deviceId)}
                  {@const label = formatDeviceLabel(node.deviceId, node)}
                  {@const active = node.deviceId === currentExecDeviceId}
                  {@const offline = !node.online}
                  {@const vendorUnready = node.online && !clusterStore.isNodeVendorReady(node, selectedVendor)}
                  <button
                    type="button"
                    role="radio"
                    class="bf-cmp-dev-item"
                    class:is-active={active}
                    aria-checked={active}
                    disabled={!canSwitchExecDevice || offline || switchingDevice}
                    data-testid="composer-exec-device-item-{node.deviceId}"
                    onclick={() => void handleSelectExecDevice(node.deviceId)}
                  >
                    <span class="bf-cmp-dev-name" title={label}>{label}</span>
                    <span class="bf-cmp-dev-meta">
                      {#if offline}
                        <span class="bf-cmp-dev-tag">{t('离线')}</span>
                      {:else if vendorUnready}
                        <span class="bf-cmp-dev-tag">{isEn() ? 'Engine not ready' : '未配置该引擎'}</span>
                      {:else if node.isLocal}
                        <span class="bf-cmp-dev-tag">{controlOnly ? t('当前连接') : t('本机')}</span>
                      {/if}
                      {#if active}
                        <UiIcon name="check" size={13} />
                      {/if}
                    </span>
                  </button>
                {/each}
              </div>
              {#if computeNodes.length === 0}
                <div class="bf-cmp-dev-item" data-testid="composer-exec-device-refresh-row">
                  <span class="bf-cmp-dev-name">{loadingDevices ? t('正在同步设备列表…') : t('暂无可切换工作设备')}</span>
                  <button type="button" class="bf-cmp-dev-tag" data-testid="composer-exec-device-refresh-btn"
                    disabled={loadingDevices} onclick={() => refreshDevices(bot?.id)}>{t('刷新')}</button>
                </div>
              {/if}
            {/if}
            {#if switchDeviceNotice}
              <div class="bf-cmp-dev-note" role="status" data-testid="composer-exec-device-notice">{switchDeviceNotice}</div>
            {/if}
            {#if switchDeviceError}
              <div class="bf-cmp-dev-err" role="alert" data-testid="composer-exec-device-error">{switchDeviceError}</div>
            {/if}
          </div>
        {/if}
      </div>
    {/if}
  </div>
{/if}

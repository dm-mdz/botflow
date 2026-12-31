<script lang="ts">
  import './bot_devices_tab.css';
  import { resolveDeviceIcon } from '../../../lib/device_icon';
  import { t } from '../../../lib/i18n/index.svelte';
  import { isControlOnlyHost } from '../../../app/host_platform_adapter';
  import {
    canSetNodeAsPrimary,
    clusterStore,
    formatDeviceLabel,
    type ClusterNode,
  } from '../../../bindings/cluster.svelte';
  import { routerStore } from '../../../bindings/router.svelte';
  import { workspaceStore } from '../../../bindings/workspace.svelte';
  import { UiIcon } from '../../common';
  import { ClusterPrimaryConfirmModal } from '../../settings';
  import DeviceSquareCard, { type DeviceConnectMode } from './DeviceSquareCard.svelte';
  import {
    buildBulkManagedDeviceItems,
    isCurrentExecNode,
    partitionComputeNodes,
    pruneOfflineClusterNodes,
    removeOfflineClusterNode,
  } from './bot_devices_helpers';

  interface Props {
    botId: number;
    onOpenRemoteCanvas?: (deviceId?: string) => void;
    onOpenTerminal?: (deviceId?: string) => void;
  }

  let { botId, onOpenRemoteCanvas, onOpenTerminal }: Props = $props();
  let managedSavingId = $state<string | null>(null);
  let bulkManagedSaving = $state(false);
  let managedError = $state<string | null>(null);
  let hiddenOfflineIds = $state<string[]>([]);
  let removingOfflineId = $state<string | null>(null);
  let pruningOffline = $state(false);
  let offlineNotice = $state<string | null>(null);
  let offlineError = $state<string | null>(null);
  let primaryTargetNode = $state<ClusterNode | null>(null);
  let activePopoverDeviceId = $state<string | null>(null);

  const controlOnly = $derived(isControlOnlyHost());
  const bot = $derived(workspaceStore.getBot(botId));
  const desktopNodes = $derived(clusterStore.getComputeNodes());
  const partitioned = $derived(
    partitionComputeNodes(desktopNodes, bot?.execDeviceId ?? '', new Set(hiddenOfflineIds)),
  );
  const primaryNodes = $derived(partitioned.primaryNodes);
  const offlineNodes = $derived(partitioned.offlineNodes);

  const currentExecDeviceId = $derived(
    bot ? (primaryNodes.find((n) => isCurrentExecNode(n, bot.execDeviceId))?.deviceId ?? bot.execDeviceId?.trim() ?? '') : '',
  );
  const selectableNodes = $derived(
    bot ? primaryNodes.filter((n) => !isCurrentExecNode(n, bot.execDeviceId)) : [],
  );
  const isManagedSaving = $derived(bulkManagedSaving || managedSavingId !== null);
  const allSelectableManaged = $derived.by(() => {
    if (!bot || selectableNodes.length === 0) return false;
    return selectableNodes.every((n) => clusterStore.isDeviceManagedByBot(bot.id, n.deviceId));
  });
  const hasEnabledManaged = $derived.by(() => {
    if (!bot) return false;
    return clusterStore
      .getManagedItems(bot.id)
      .some((i) => i.enabled && i.targetDeviceId !== currentExecDeviceId);
  });

  const managedCount = $derived.by(() => {
    if (!bot) return 0;
    const set = new Set<string>();
    for (const item of clusterStore.getManagedItems(bot.id)) {
      if (item.enabled) set.add(item.targetDeviceId);
    }
    return primaryNodes.filter(
      (n) => isCurrentExecNode(n, bot.execDeviceId) || set.has(n.deviceId),
    ).length;
  });

  $effect(() => {
    const targetBotId = botId;
    if (targetBotId > 0) {
      void clusterStore.refreshCluster(targetBotId).catch(() => {});
      void clusterStore.loadBotManagedDevices(targetBotId).catch(() => {});
    }
  });

  async function toggleManaged(node: ClusterNode, checked: boolean): Promise<void> {
    if (!bot || isManagedSaving || isCurrentExecNode(node, bot.execDeviceId)) return;
    managedSavingId = node.deviceId;
    managedError = null;
    const current = clusterStore.getManagedItems(bot.id);
    const exists = current.some((i) => i.targetDeviceId === node.deviceId);
    const next = exists
      ? current.map((i) => (i.targetDeviceId === node.deviceId ? { ...i, enabled: checked } : i))
      : [...current, { targetDeviceId: node.deviceId, scopeMask: 0x07, enabled: checked }];
    try {
      await clusterStore.setBotManagedDevices(bot.id, next);
    } catch (err) {
      managedError = err instanceof Error ? err.message : t('更新授权电脑失败，已回滚');
    } finally {
      managedSavingId = null;
    }
  }

  async function handleBulkManaged(selectAll: boolean): Promise<void> {
    if (!bot || isManagedSaving) return;
    if (selectAll && (selectableNodes.length === 0 || allSelectableManaged)) return;
    if (!selectAll && !hasEnabledManaged) return;
    bulkManagedSaving = true;
    managedError = null;
    const current = clusterStore.getManagedItems(bot.id);
    const next = buildBulkManagedDeviceItems(
      current,
      selectableNodes,
      desktopNodes,
      selectAll,
      currentExecDeviceId,
    );
    try {
      await clusterStore.setBotManagedDevices(bot.id, next);
    } catch (err) {
      managedError = err instanceof Error ? err.message : t('更新授权电脑失败，已回滚');
    } finally {
      bulkManagedSaving = false;
    }
  }

  function handleConnectDevice(node: ClusterNode, mode: DeviceConnectMode): void {
    if (mode === 'terminal') {
      if (onOpenTerminal) onOpenTerminal(node.deviceId);
      else routerStore.openWorkbenchTab('terminal');
      return;
    }
    if (onOpenRemoteCanvas) onOpenRemoteCanvas(node.deviceId);
    else routerStore.openWorkbenchTab('remote');
  }

  async function handleRemoveOffline(node: ClusterNode): Promise<void> {
    if (removingOfflineId || pruningOffline) return;
    removingOfflineId = node.deviceId;
    offlineNotice = null;
    offlineError = null;
    try {
      await removeOfflineClusterNode(node.deviceId);
      if (!hiddenOfflineIds.includes(node.deviceId)) {
        hiddenOfflineIds = [...hiddenOfflineIds, node.deviceId];
      }
      clusterStore.nodes = clusterStore.nodes.filter((n) => n.deviceId !== node.deviceId);
      await clusterStore.refreshNodes(bot?.id).catch(() => undefined);
      offlineNotice = t('已移除离线设备「{name}」', { name: formatDeviceLabel(node.deviceId, node) });
    } catch (err) {
      offlineError = err instanceof Error ? err.message : t('移除离线设备失败');
    } finally {
      removingOfflineId = null;
    }
  }

  async function handlePruneOffline(): Promise<void> {
    if (pruningOffline || removingOfflineId) return;
    pruningOffline = true;
    offlineNotice = null;
    offlineError = null;
    try {
      const res = await pruneOfflineClusterNodes(0);
      const removedIds = offlineNodes.map((n) => n.deviceId);
      hiddenOfflineIds = Array.from(new Set([...hiddenOfflineIds, ...removedIds]));
      clusterStore.nodes = clusterStore.nodes.filter(
        (n) => n.online || n.isLocal || n.deviceId === bot?.execDeviceId,
      );
      await clusterStore.refreshNodes(bot?.id).catch(() => undefined);
      offlineNotice =
        res.pruned > 0
          ? t('已清理 {count} 台离线设备', { count: res.pruned })
          : t('没有可清理的离线设备');
    } catch (err) {
      offlineError = err instanceof Error ? err.message : t('清理离线设备失败');
    } finally {
      pruningOffline = false;
    }
  }
</script>

<div class="dev-tab" data-testid="bot-devices-tab" data-control-only={controlOnly ? 'true' : 'false'}>
  {#if !bot}
    <p class="dev-muted">{t('请先在左侧选择一个 Bot 以管理设备。')}</p>
  {:else}
    <div class="dev-sec-head">
      <div class="dev-sec-head-main">
        <strong>{t('设备')}</strong>
        <span class="dev-pill">{t('已授权 {count} 台', { count: managedCount })}</span>
      </div>
      {#if selectableNodes.length > 0 || hasEnabledManaged}
        <div class="dev-bulk-acts" data-testid="devices-bulk-actions">
          <button
            type="button"
            class="dev-act dev-bulk-btn"
            data-testid="devices-select-all-btn"
            disabled={isManagedSaving || selectableNodes.length === 0 || allSelectableManaged}
            onclick={() => void handleBulkManaged(true)}
          >
            <UiIcon name="check-square" size={12} />
            <span>{t('全选设备')}</span>
          </button>
          <button
            type="button"
            class="dev-act dev-bulk-btn"
            data-testid="devices-clear-all-btn"
            disabled={isManagedSaving || !hasEnabledManaged}
            onclick={() => void handleBulkManaged(false)}
          >
            <UiIcon name="x" size={12} />
            <span>{t('清空')}</span>
          </button>
        </div>
      {/if}
    </div>

    {#if managedError}
      <div class="dev-banner is-err" role="alert">{managedError}</div>
    {/if}
    {#if clusterStore.lastSwitchError}
      <div class="dev-banner is-err" role="alert" data-testid="devices-primary-switch-err">
        {t(clusterStore.lastSwitchError)}
      </div>
    {:else if clusterStore.lastSwitchNotice}
      <div class="dev-banner" role="status" data-testid="devices-primary-switch-notice">
        {t(clusterStore.lastSwitchNotice)}
      </div>
    {/if}

    {#if primaryNodes.length === 0}
      <div class="dev-empty">{t('暂无可用设备')}</div>
    {:else}
      <div class="dev-sq-grid" data-testid="device-square-grid">
        {#each primaryNodes as node (node.deviceId)}
          {@const isCurrent = isCurrentExecNode(node, bot.execDeviceId)}
          {@const managed = isCurrent || clusterStore.isDeviceManagedByBot(bot.id, node.deviceId)}
          {@const isPrimaryNode = node.isPrimary || (clusterStore.status.primaryDeviceId !== '' && node.deviceId === clusterStore.status.primaryDeviceId)}
          <DeviceSquareCard
            {node}
            {managed}
            {isCurrent}
            {isPrimaryNode}
            canSetPrimary={canSetNodeAsPrimary(node, clusterStore.status)}
            pendingPrimary={clusterStore.pendingHandoverTargetId === node.deviceId}
            saving={bulkManagedSaving || managedSavingId === node.deviceId}
            popoverOpen={activePopoverDeviceId === node.deviceId}
            onToggleManaged={(n, checked) => void toggleManaged(n, checked)}
            onConnect={handleConnectDevice}
            onSetPrimary={(n) => (primaryTargetNode = n)}
            onPopoverOpenChange={(devId, open) => {
              activePopoverDeviceId = open ? devId : (activePopoverDeviceId === devId ? null : activePopoverDeviceId);
            }}
          />
        {/each}
      </div>
    {/if}

    {#if offlineNodes.length > 0 || offlineNotice || offlineError}
      <details class="dev-sec dev-offline-fold" data-testid="offline-devices-details">
        <summary class="dev-offline-sum" data-testid="offline-devices-summary">
          <span>{t('离线设备 ({count})', { count: offlineNodes.length })}</span>
        </summary>
        <div class="dev-list" data-testid="offline-devices-list">
          {#if offlineNodes.length > 0}
            <div class="dev-card-top">
              <span class="dev-muted">{t('离线且未绑定当前 Bot 的设备可移除')}</span>
              <button
                type="button"
                class="dev-act is-danger"
                data-testid="prune-offline-devices-btn"
                disabled={pruningOffline || removingOfflineId !== null}
                onclick={() => void handlePruneOffline()}
              >
                {pruningOffline ? t('清理中…') : t('清理全部离线')}
              </button>
            </div>
          {/if}
          {#each offlineNodes as node (node.deviceId)}
            {@const rawLabel = formatDeviceLabel(node.deviceId, node)}
            {@const label = controlOnly && (rawLabel === '本机电脑' || rawLabel === '本机') ? t('当前连接电脑') : rawLabel}
            <div class="dev-card is-dim" data-offline-device-id={node.deviceId}>
              <div class="dev-card-top">
                <span class="dev-pick">
                  <UiIcon name={resolveDeviceIcon(node)} size={14} />
                  <span class="dev-name" title={label}>{label}</span>
                </span>
                <button
                  type="button"
                  class="dev-act is-danger"
                  data-testid="offline-device-remove-{node.deviceId}"
                  disabled={removingOfflineId === node.deviceId || pruningOffline}
                  onclick={() => void handleRemoveOffline(node)}
                >
                  {t('移除')}
                </button>
              </div>
              {#if node.addrLan}
                <div class="dev-net-addrs">
                  <span class="dev-net-pill">{t('直连地址')} {node.addrLan}</span>
                </div>
              {/if}
            </div>
          {/each}
          {#if offlineError}<div class="dev-banner is-err" role="alert">{offlineError}</div>{/if}
          {#if offlineNotice}<p class="dev-muted" role="status" data-testid="offline-remove-notice">{offlineNotice}</p>{/if}
        </div>
      </details>
    {/if}
  {/if}
  <ClusterPrimaryConfirmModal
    open={primaryTargetNode !== null}
    targetNode={primaryTargetNode}
    onClose={() => (primaryTargetNode = null)}
  />
</div>

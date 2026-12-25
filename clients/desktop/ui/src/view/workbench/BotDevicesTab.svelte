<script lang="ts">
  import './bot-devices-tab.css';
  import { resolveDeviceIcon } from '../../lib/device-icon';
  import { t } from '../../lib/i18n/index.svelte';
  import { isControlOnlyHost } from '../../rpc/host_bridge';
  import {
    canSetNodeAsPrimary,
    clusterStore,
    formatDeviceLabel,
    type ClusterNode,
  } from '../../stores/cluster.svelte';
  import { routerStore } from '../../stores/router.svelte';
  import { workspaceStore } from '../../stores/workspace.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import ClusterPrimaryConfirmModal from '../settings/ClusterPrimaryConfirmModal.svelte';
  import DeviceSquareCard, { type DeviceConnectMode } from './DeviceSquareCard.svelte';
  import {
    isCurrentExecNode,
    partitionComputeNodes,
    pruneOfflineClusterNodes,
    removeOfflineClusterNode,
  } from './bot-devices-helpers';

  interface Props {
    botId: number;
    onOpenRemoteCanvas?: (deviceId?: string) => void;
    onOpenTerminal?: (deviceId?: string) => void;
  }

  let { botId, onOpenRemoteCanvas, onOpenTerminal }: Props = $props();
  let managedSavingId = $state<string | null>(null);
  let managedError = $state<string | null>(null);
  let hiddenOfflineIds = $state<string[]>([]);
  let removingOfflineId = $state<string | null>(null);
  let pruningOffline = $state(false);
  let offlineNotice = $state<string | null>(null);
  let offlineError = $state<string | null>(null);
  let primaryTargetNode = $state<ClusterNode | null>(null);

  const controlOnly = $derived(isControlOnlyHost());
  const bot = $derived(workspaceStore.getBot(botId));
  const desktopNodes = $derived(clusterStore.getComputeNodes());
  const partitioned = $derived(
    partitionComputeNodes(desktopNodes, bot?.execDeviceId ?? '', new Set(hiddenOfflineIds)),
  );
  const primaryNodes = $derived(partitioned.primaryNodes);
  const offlineNodes = $derived(partitioned.offlineNodes);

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
    if (!bot || isCurrentExecNode(node, bot.execDeviceId)) return;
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
      <strong>{t('设备')}</strong>
      <span class="dev-pill">{t('已授权 {count} 台', { count: managedCount })}</span>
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
            saving={managedSavingId === node.deviceId}
            onToggleManaged={(n, checked) => void toggleManaged(n, checked)}
            onConnect={handleConnectDevice}
            onSetPrimary={(n) => (primaryTargetNode = n)}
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

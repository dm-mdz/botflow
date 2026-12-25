<script lang="ts">
  import { onMount } from 'svelte';
  import { resolveDeviceIcon } from '../../lib/device-icon';
  import { t } from '../../lib/i18n/index.svelte';
  import {
    canSetNodeAsPrimary,
    clusterStore,
    formatDeviceLabel,
    type ClusterNode,
  } from '../../stores/cluster.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import ClusterPrimaryConfirmModal from './ClusterPrimaryConfirmModal.svelte';

  let refreshing = $state(false);
  let targetNode = $state<ClusterNode | null>(null);

  const displayNodes = $derived.by(() => {
    const list = [...clusterStore.nodes];
    return list.sort((a, b) => {
      const aPri = a.isPrimary || a.deviceId === clusterStore.status.primaryDeviceId ? 1 : 0;
      const bPri = b.isPrimary || b.deviceId === clusterStore.status.primaryDeviceId ? 1 : 0;
      if (aPri !== bPri) return bPri - aPri;
      if (a.online !== b.online) return a.online ? -1 : 1;
      return a.name.localeCompare(b.name);
    });
  });

  async function handleRefresh(): Promise<void> {
    if (refreshing) return;
    refreshing = true;
    try {
      await clusterStore.refreshCluster();
    } catch {
      // Cluster status errors are handled by caller / conn banner
    } finally {
      refreshing = false;
    }
  }

  onMount(() => {
    void handleRefresh();
  });
</script>

<section class="bf-st-card" data-testid="cluster-primary-devices-card">
  <div class="bf-st-row">
    <div>
      <h4 class="bf-st-h">{t('集群主设备管理')}</h4>
      <p class="bf-st-sub">
        {t(
          '集群主设备负责全集群数据写入、跨机同步与移动控制端接入，切换主设备不影响各 Bot 已绑定的执行电脑。',
        )}
      </p>
    </div>
    <button
      type="button"
      class="bf-st-btn"
      disabled={refreshing}
      data-testid="settings-cluster-refresh-btn"
      onclick={() => void handleRefresh()}
    >
      {refreshing ? t('刷新中…') : t('刷新')}
    </button>
  </div>

  {#if clusterStore.lastSwitchError}
    <p class="bf-st-err" role="alert" data-testid="settings-primary-switch-err">
      {t(clusterStore.lastSwitchError)}
    </p>
  {:else if clusterStore.lastSwitchNotice}
    <p class="bf-pri-ok" role="status" data-testid="settings-primary-switch-notice">
      {t(clusterStore.lastSwitchNotice)}
    </p>
  {/if}

  {#if displayNodes.length === 0}
    <p class="bf-st-sub">{t('未检测到可用算力节点，请确认核心已连接。')}</p>
  {:else}
    <div class="bf-pri-list" data-testid="settings-cluster-nodes-list">
      {#each displayNodes as node (node.deviceId)}
        {@const isPrimary = node.isPrimary || (clusterStore.status.primaryDeviceId !== '' && node.deviceId === clusterStore.status.primaryDeviceId)}
        {@const canSet = canSetNodeAsPrimary(node, clusterStore.status)}
        {@const isPending = clusterStore.pendingHandoverTargetId === node.deviceId}
        {@const label = formatDeviceLabel(node.deviceId, node)}
        <div class="bf-pri-row" data-testid="settings-cluster-node-{node.deviceId}">
          <span class="bf-pri-ico" aria-hidden="true">
            <UiIcon name={resolveDeviceIcon(node)} size={16} />
          </span>
          <div class="bf-pri-meta">
            <div class="bf-pri-name">
              <span>{label}</span>
              {#if isPrimary}
                <span class="bf-pri-badge" data-testid="settings-primary-badge-{node.deviceId}">
                  {t('主设备')}
                </span>
              {/if}
            </div>
            <div class="bf-pri-sub">
              <span>{node.osLabel === '桌面端' ? t('桌面端') : node.osLabel}</span>
              <span aria-hidden="true">·</span>
              <span class:is-online={node.online}>{node.online ? t('在线') : t('离线')}</span>
              {#if node.addrLan}
                <span aria-hidden="true">·</span>
                <span>{node.addrLan}</span>
              {/if}
            </div>
          </div>
          {#if canSet}
            <button
              type="button"
              class="bf-st-btn"
              disabled={clusterStore.switchingDeviceId !== null || isPending}
              aria-label={t('设为主设备')}
              data-testid="settings-set-primary-btn-{node.deviceId}"
              onclick={() => (targetNode = node)}
            >
              {isPending ? t('切主中…') : t('设为主设备')}
            </button>
          {/if}
        </div>
      {/each}
    </div>
  {/if}
</section>

<ClusterPrimaryConfirmModal
  open={targetNode !== null}
  {targetNode}
  onClose={() => (targetNode = null)}
/>

<style>
  .bf-pri-list {
    display: flex;
    flex-direction: column;
    gap: 8px;
    margin-top: 8px;
  }
  .bf-pri-row {
    display: flex;
    align-items: center;
    gap: 10px;
    padding: 8px 10px;
    border-radius: var(--radius-sm);
    border: 1px solid var(--color-border-subtle);
    background: var(--color-surface-elevated);
  }
  .bf-pri-ico {
    width: 28px;
    height: 28px;
    border-radius: var(--radius-sm);
    background: var(--color-surface-card);
    color: var(--color-text-secondary);
    display: inline-flex;
    align-items: center;
    justify-content: center;
    flex-shrink: 0;
  }
  .bf-pri-meta {
    min-width: 0;
    flex: 1;
    display: flex;
    flex-direction: column;
    gap: 2px;
  }
  .bf-pri-name {
    display: inline-flex;
    align-items: center;
    gap: 6px;
    font-size: 0.82rem;
    font-weight: 600;
    color: var(--color-text-primary);
  }
  .bf-pri-badge {
    font-size: 0.68rem;
    font-weight: 600;
    padding: 1px 6px;
    border-radius: var(--radius-pill);
    background: var(--color-accent-subtle);
    color: var(--color-accent);
  }
  .bf-pri-sub {
    display: inline-flex;
    align-items: center;
    gap: 5px;
    font-size: 0.72rem;
    color: var(--color-text-muted);
  }
  .bf-pri-sub .is-online {
    color: var(--color-success);
  }
  .bf-pri-ok {
    margin: 6px 0 0;
    padding: 6px 10px;
    border-radius: var(--radius-sm);
    background: var(--color-accent-subtle);
    color: var(--color-accent);
    font-size: 0.76rem;
  }
</style>

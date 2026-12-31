<script lang="ts">
  import { onMount } from 'svelte';
  import { resolveDeviceIcon } from '../../../lib/device_icon';
  import { t } from '../../../lib/i18n/index.svelte';
  import {
    canSetNodeAsPrimary,
    clusterStore,
    formatDeviceLabel,
    type ClusterNode,
  } from '../../../bindings/cluster.svelte';
  import { OsBrandIcon, UiIcon } from '../../common';
  import { removeOfflineClusterNode } from '../../workbench';
  import ClusterPrimaryConfirmModal from './ClusterPrimaryConfirmModal.svelte';

  const DELETE_ACTION_WIDTH = 76;

  let refreshing = $state(false);
  let targetNode = $state<ClusterNode | null>(null);
  let openDeleteDeviceId = $state<string | null>(null);
  let removingDeviceId = $state<string | null>(null);
  let removeError = $state<string | null>(null);
  let removeNotice = $state<string | null>(null);
  let swipeDragId = $state<string | null>(null);
  let swipeDragOffset = $state(0);
  let listEl = $state<HTMLDivElement | undefined>(undefined);

  const swipe = { id: '', startX: 0, startY: 0, baseOffset: 0, locked: false, vertical: false, suppressClickUntil: 0 };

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

  function isPrimaryNode(node: ClusterNode): boolean {
    return node.isPrimary || (clusterStore.status.primaryDeviceId !== '' && node.deviceId === clusterStore.status.primaryDeviceId);
  }

  function isRemovableNode(node: ClusterNode): boolean {
    return !node.online && !isPrimaryNode(node) && !node.isLocal && node.deviceId !== clusterStore.status.localDeviceId;
  }

  function resolveNodePlatformLabel(node: ClusterNode): string {
    const raw = (node.osLabel ?? '').replace(/^[·•\s-]+|[·•\s-]+$/g, '').trim();
    if (raw) {
      if (raw === '桌面端') return t('桌面端');
      if (raw === '移动控制端') return t('移动控制端');
      return raw;
    }
    const plat = (node.platform ?? '').replace(/^[·•\s-]+|[·•\s-]+$/g, '').trim();
    if (plat) return plat;
    if (node.botCap === 'control_only' || node.deviceFormFactor === 'phone' || node.deviceFormFactor === 'tablet') {
      return t('移动设备');
    }
    return t('桌面端');
  }

  function rowOffsetPx(deviceId: string): number {
    if (swipeDragId === deviceId) return swipeDragOffset;
    return openDeleteDeviceId === deviceId ? -DELETE_ACTION_WIDTH : 0;
  }

  function handleRowTouchStart(ev: TouchEvent, deviceId: string): void {
    const pt = ev.touches[0];
    if (!pt || removingDeviceId === deviceId) return;
    swipe.id = deviceId;
    swipe.startX = pt.clientX;
    swipe.startY = pt.clientY;
    swipe.baseOffset = openDeleteDeviceId === deviceId ? -DELETE_ACTION_WIDTH : 0;
    swipe.locked = false;
    swipe.vertical = false;
  }

  function handleRowTouchMove(ev: TouchEvent, deviceId: string): void {
    if (swipe.id !== deviceId || swipe.vertical) return;
    const pt = ev.touches[0];
    if (!pt) return;
    const dx = pt.clientX - swipe.startX;
    const dy = pt.clientY - swipe.startY;
    if (!swipe.locked) {
      if (Math.abs(dy) > Math.abs(dx) && Math.abs(dy) > 8) {
        swipe.vertical = true;
        return;
      }
      if (Math.abs(dx) > Math.abs(dy) && Math.abs(dx) > 8) {
        swipe.locked = true;
        swipeDragId = deviceId;
        if (openDeleteDeviceId && openDeleteDeviceId !== deviceId) openDeleteDeviceId = null;
      } else {
        return;
      }
    }
    swipeDragOffset = Math.max(-DELETE_ACTION_WIDTH, Math.min(0, swipe.baseOffset + dx));
  }

  function resetSwipeGesture(): void {
    swipeDragId = null;
    swipeDragOffset = 0;
    Object.assign(swipe, { id: '', locked: false, vertical: false });
  }

  function handleRowTouchEnd(deviceId: string): void {
    if (swipe.id !== deviceId) return;
    if (swipe.locked) {
      const dx = swipeDragOffset - swipe.baseOffset;
      if (swipe.baseOffset === 0) {
        openDeleteDeviceId = swipeDragOffset <= -28 ? deviceId : null;
      } else {
        openDeleteDeviceId = dx > 20 || swipeDragOffset > -DELETE_ACTION_WIDTH + 20 ? null : deviceId;
      }
      swipe.suppressClickUntil = Date.now() + 320;
    }
    resetSwipeGesture();
  }

  function handleRowClick(ev: MouseEvent, deviceId: string): void {
    if (Date.now() < swipe.suppressClickUntil) return;
    if ((ev.target as HTMLElement | null)?.closest('button')) return;
    openDeleteDeviceId = openDeleteDeviceId === deviceId ? null : deviceId;
  }

  function handleRowKeyDown(ev: KeyboardEvent, deviceId: string): void {
    if ((ev.target as HTMLElement | null)?.closest('button')) return;
    if (ev.key === 'Enter' || ev.key === ' ') {
      ev.preventDefault();
      openDeleteDeviceId = openDeleteDeviceId === deviceId ? null : deviceId;
    } else if (ev.key === 'Escape' && openDeleteDeviceId === deviceId) {
      ev.preventDefault();
      openDeleteDeviceId = null;
    }
  }

  async function handleRemoveDevice(node: ClusterNode): Promise<void> {
    if (removingDeviceId || !isRemovableNode(node)) return;
    removingDeviceId = node.deviceId;
    removeError = null;
    removeNotice = null;
    try {
      const res = await removeOfflineClusterNode(node.deviceId);
      if (!res.ok) throw new Error(t('移除离线设备失败'));
      openDeleteDeviceId = null;
      await clusterStore.refreshCluster();
      removeNotice = t('已移除离线设备「{name}」', { name: formatDeviceLabel(node.deviceId, node) });
    } catch (err) {
      removeError = err instanceof Error && err.message.trim() ? err.message : t('移除离线设备失败');
    } finally {
      removingDeviceId = null;
    }
  }

  async function handleRefresh(): Promise<void> {
    if (refreshing) return;
    refreshing = true;
    try {
      await clusterStore.refreshCluster();
    } catch (err) {
      // Cluster status errors are handled by caller / conn banner
      void err;
    } finally {
      refreshing = false;
    }
  }

  $effect(() => {
    const activeId = openDeleteDeviceId;
    if (!activeId || typeof window === 'undefined') return;
    const onOutside = (ev: Event): void => {
      const target = ev.target;
      const openShell = listEl?.querySelector(`[data-swipe-shell="${activeId}"]`);
      if (openShell && target instanceof Node && openShell.contains(target)) return;
      openDeleteDeviceId = null;
    };
    const onEsc = (ev: KeyboardEvent): void => {
      if (ev.key === 'Escape') openDeleteDeviceId = null;
    };
    window.addEventListener('pointerdown', onOutside, true);
    window.addEventListener('keydown', onEsc);
    return () => {
      window.removeEventListener('pointerdown', onOutside, true);
      window.removeEventListener('keydown', onEsc);
    };
  });

  onMount(() => {
    void handleRefresh();
  });
</script>

<section class="bf-st-card" data-testid="cluster-primary-devices-card">
  <div class="bf-st-row">
    <div>
      <h4 class="bf-st-card-title">{t('集群主设备管理')}</h4>
      <p class="bf-st-sub">
        {t('主设备负责数据写入与跨机同步，切主不影响 Bot 绑定电脑')}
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

  {#if removeError}
    <p class="bf-st-err" role="alert" data-testid="settings-cluster-remove-err">
      {removeError}
    </p>
  {:else if removeNotice}
    <p class="bf-pri-ok" role="status" data-testid="settings-cluster-remove-notice">
      {removeNotice}
    </p>
  {/if}

  {#if displayNodes.length === 0}
    <p class="bf-st-sub">{t('暂无可用节点，请检查核心连接')}</p>
  {:else}
    {#snippet nodeBody(node: ClusterNode, isPrimary: boolean, label: string, platformLabel: string)}
      <span class="bf-pri-ico" aria-hidden="true"><UiIcon name={resolveDeviceIcon(node)} size={16} /></span>
      <div class="bf-pri-meta">
        <div class="bf-pri-name">
          <span class="bf-pri-name-txt">{label}</span>
          {#if isPrimary}<span class="bf-pri-badge" data-testid="settings-primary-badge-{node.deviceId}">{t('主设备')}</span>{/if}
        </div>
        <div class="bf-pri-sub" data-testid="settings-cluster-sub-{node.deviceId}">
          <OsBrandIcon {node} size={13} />
          <span>{platformLabel}</span>
          <span aria-hidden="true">·</span>
          <span class:is-online={node.online}>{node.online ? t('在线') : t('离线')}</span>
          {#if node.addrLan}<span aria-hidden="true">·</span><span class="bf-pri-addr">{node.addrLan}</span>{/if}
        </div>
      </div>
    {/snippet}
    <div bind:this={listEl} class="bf-pri-list" data-testid="settings-cluster-nodes-list">
      {#each displayNodes as node (node.deviceId)}
        {@const isPrimary = isPrimaryNode(node)}
        {@const canSet = canSetNodeAsPrimary(node, clusterStore.status)}
        {@const isRemovable = isRemovableNode(node)}
        {@const isDeleteOpen = isRemovable && openDeleteDeviceId === node.deviceId}
        {@const isPending = clusterStore.pendingHandoverTargetId === node.deviceId}
        {@const label = formatDeviceLabel(node.deviceId, node)}
        {@const platformLabel = resolveNodePlatformLabel(node)}
        {#if isRemovable}
          <div class="bf-pri-swipe-shell" data-swipe-shell={node.deviceId} data-testid="settings-cluster-swipe-{node.deviceId}">
            <button
              type="button"
              class="bf-pri-del-btn"
              data-testid="settings-cluster-delete-btn-{node.deviceId}"
              aria-label={t('删除')}
              tabindex={isDeleteOpen ? 0 : -1}
              disabled={removingDeviceId === node.deviceId}
              onclick={() => void handleRemoveDevice(node)}
            >
              {removingDeviceId === node.deviceId ? t('删除中…') : t('删除')}
            </button>
            <div
              class="bf-pri-row is-removable"
              class:is-delete-open={isDeleteOpen}
              class:is-dragging={swipeDragId === node.deviceId}
              style:transform="translate3d({rowOffsetPx(node.deviceId)}px, 0, 0)"
              role="button"
              tabindex="0"
              aria-expanded={isDeleteOpen}
              data-removable="true"
              data-swipe-open={isDeleteOpen ? 'true' : 'false'}
              data-testid="settings-cluster-node-{node.deviceId}"
              onclick={(ev) => handleRowClick(ev, node.deviceId)}
              onkeydown={(ev) => handleRowKeyDown(ev, node.deviceId)}
              ontouchstart={(ev) => handleRowTouchStart(ev, node.deviceId)}
              ontouchmove={(ev) => handleRowTouchMove(ev, node.deviceId)}
              ontouchend={() => handleRowTouchEnd(node.deviceId)}
              ontouchcancel={() => resetSwipeGesture()}
            >
              {@render nodeBody(node, false, label, platformLabel)}
            </div>
          </div>
        {:else}
          <div class="bf-pri-row" data-removable="false" data-testid="settings-cluster-node-{node.deviceId}">
            {@render nodeBody(node, isPrimary, label, platformLabel)}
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
        {/if}
      {/each}
    </div>
  {/if}
</section>

<ClusterPrimaryConfirmModal open={targetNode !== null} {targetNode} onClose={() => (targetNode = null)} />

<style>
  .bf-pri-list { display: flex; flex-direction: column; gap: 8px; margin-top: 8px; }
  .bf-pri-swipe-shell {
    position: relative;
    overflow: hidden;
    border-radius: 10px;
    background: var(--color-danger);
  }
  .bf-pri-del-btn {
    position: absolute; top: 0; right: 0; bottom: 0; width: 76px; border: none;
    background: var(--color-danger); color: var(--color-text-inverse);
    font-size: var(--bf-st-fs-body, 0.8125rem); font-weight: 600; cursor: pointer;
    display: inline-flex; align-items: center; justify-content: center; touch-action: manipulation;
  }
  .bf-pri-del-btn:disabled { opacity: 0.7; cursor: wait; }
  .bf-pri-row {
    position: relative;
    display: flex;
    align-items: center;
    flex-wrap: wrap;
    gap: 10px;
    padding: 10px 12px;
    border-radius: 10px;
    border: 1px solid var(--color-border-subtle);
    background: var(--color-surface-elevated);
  }
  .bf-pri-row.is-removable {
    cursor: pointer;
    touch-action: pan-y;
    transition: transform 180ms ease;
    will-change: transform;
  }
  .bf-pri-row.is-dragging { transition: none; }
  .bf-pri-ico {
    width: 28px; height: 28px; border-radius: var(--radius-sm);
    background: var(--color-surface-card); color: var(--color-text-secondary);
    display: inline-flex; align-items: center; justify-content: center; flex-shrink: 0;
  }
  .bf-pri-meta { min-width: 0; flex: 1 1 160px; display: flex; flex-direction: column; gap: 2px; }
  .bf-pri-name {
    display: flex; align-items: center; flex-wrap: wrap; gap: 6px; min-width: 0;
    font-size: var(--bf-st-fs-body, 0.8125rem); font-weight: 600; color: var(--color-text-primary);
  }
  .bf-pri-name-txt { min-width: 0; overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
  .bf-pri-badge {
    font-size: var(--bf-st-fs-caption, 0.75rem); font-weight: 600; padding: 2px 8px;
    border-radius: var(--radius-pill); background: var(--color-accent-subtle); color: var(--color-accent);
    white-space: nowrap; flex-shrink: 0; word-break: keep-all;
  }
  .bf-pri-addr { font-variant-numeric: tabular-nums; }
  .bf-pri-sub {
    display: flex; align-items: center; flex-wrap: wrap; gap: 5px;
    font-size: var(--bf-st-fs-caption, 0.75rem); color: var(--color-text-muted);
  }
  .bf-pri-sub .is-online { color: var(--color-success); }
  .bf-pri-ok {
    margin: 6px 0 0; padding: 6px 10px; border-radius: var(--radius-sm);
    background: var(--color-accent-subtle); color: var(--color-accent);
    font-size: var(--bf-st-fs-caption, 0.75rem);
  }
  @media (prefers-reduced-motion: reduce) { .bf-pri-row.is-removable { transition: none; } }
</style>

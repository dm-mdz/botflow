<script lang="ts">
  import { resolveDeviceIcon } from '../../lib/device_icon';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { hostBridge } from '../../app/host_platform_adapter';
  import { formatQrBridgeOutcome, scanNativeQr, type BridgeNoticeBanner } from '../../bindings/actions/mobile_bridge_actions';
  import { clusterStore, formatDeviceLabel, type ClusterNode } from '../../bindings/cluster.svelte';
  import { connStore } from '../../bindings/conn.svelte';
  import { routerStore } from '../../bindings/router.svelte';
  import { workspaceStore } from '../../bindings/workspace.svelte';
  import { OsBrandIcon, PullRefreshIndicator, UiIcon, attachTouchPullRefresh, type PullRefreshPhase } from '../../components/common';
  import { ClusterPrimaryConfirmModal } from '../../components/settings';
  import { BACK_PRIORITY, registerCompactBackHandler } from './compact_back_stack';
  import PhoneDeviceDetailSheet from './CompactDeviceDetailSheet.svelte';

  /** ARCH-PHONE-SETTINGS-SPLIT: Tab 4 (Devices) renders STRICTLY cluster compute nodes & remote ops (0 app settings). */
  interface Props { onOpenRemoteDesk: (deviceId: string) => void; onOpenPairEnroll: () => void; }
  let { onOpenRemoteDesk, onOpenPairEnroll }: Props = $props();

  let scrollEl = $state<HTMLDivElement | null>(null), pullPhase = $state<PullRefreshPhase>('idle'), pullPx = $state(0);
  let selectedDeviceId = $state<string | null>(null), detailNode = $state<ClusterNode | null>(null);
  let primaryConfirmNode = $state<ClusterNode | null>(null), qrNotice = $state<BridgeNoticeBanner | null>(null), scanningQr = $state(false);
  let refreshing = $state(false);

  const isMobileNode = (node: ClusterNode): boolean =>
    node.deviceFormFactor === 'phone' || node.deviceFormFactor === 'tablet' || node.botCap === 'control_only';
  const desktopComputeNodes = $derived(clusterStore.getDesktopComputeNodes());
  const computeNodes = $derived.by(() => {
    const list = desktopComputeNodes.length > 0 ? desktopComputeNodes : clusterStore.nodes.filter((n) => !isMobileNode(n));
    return list.slice().sort((a, b) => {
      const aPri = a.isPrimary || a.deviceId === clusterStore.status.primaryDeviceId ? 1 : 0;
      const bPri = b.isPrimary || b.deviceId === clusterStore.status.primaryDeviceId ? 1 : 0;
      if (aPri !== bPri) return bPri - aPri;
      if (a.online !== b.online) return a.online ? -1 : 1;
      return a.name.localeCompare(b.name);
    });
  });
  const onlineCount = $derived(desktopComputeNodes.filter((n) => n.online).length);

  /** T1-TC-20: exact bound Bot count for this host (0-bound host MUST show exact 0, never workspace total). */
  function botCountForNode(node: ClusterNode): number {
    return workspaceStore.bots.filter((b) => !b.hidden && b.execDeviceId === node.deviceId).length;
  }

  function formatSubline(node: ClusterNode, isPrimary: boolean, bCount: number): string {
    const net = node.online ? (isPrimary ? t('在线') : node.rttMs > 0 ? `${Math.round(node.rttMs)}ms` : t('在线')) : t('离线');
    return `${net} · ${t('{count} 位 Bot', { count: bCount })}`;
  }

  async function refreshDevices(): Promise<void> {
    refreshing = true;
    try {
      await clusterStore.refreshCluster().catch(() => undefined);
    } finally {
      refreshing = false;
    }
  }

  $effect(() => {
    const el = scrollEl;
    if (!el) return;
    return attachTouchPullRefresh(el, {
      enabled: () => true,
      onRefresh: refreshDevices,
      onStateChange: (phase, px) => { pullPhase = phase; pullPx = px; },
    });
  });

  $effect(() => {
    const u1 = registerCompactBackHandler(BACK_PRIORITY.NESTED_MODAL, 'nested_modal', () => {
      if (!primaryConfirmNode) return false;
      primaryConfirmNode = null;
      return true;
    });
    const u2 = registerCompactBackHandler(BACK_PRIORITY.TAB_SHEET, 'tab_sheet', () => {
      if (!detailNode) return false;
      detailNode = null;
      return true;
    });
    return () => { u1(); u2(); };
  });

  function selectCard(node: ClusterNode): void {
    selectedDeviceId = node.deviceId;
    detailNode = node;
    void hostBridge.triggerHaptic?.('selection')?.catch(() => undefined);
  }

  async function handleEnrollQrScan(): Promise<void> {
    if (scanningQr) return;
    scanningQr = true;
    try {
      const res = await scanNativeQr();
      const outcome = formatQrBridgeOutcome(res, isEn());
      qrNotice = outcome.notice;
      if (res.ok) {
        if (outcome.prefill) routerStore.openPairGuide(outcome.prefill);
        else onOpenPairEnroll();
      } else if (outcome.triggerManualPair) {
        onOpenPairEnroll();
      }
    } finally { scanningQr = false; }
  }
</script>

<div bind:this={scrollEl} class="ph-scroll ph-dev-scroll" data-testid="phone-devices-tab">
  <PullRefreshIndicator phase={pullPhase} {pullPx} testId="phone-devices-ptr" />
  <div class="ph-dev-head">
    <h2 class="ph-dev-title" data-testid="phone-devices-heading">{t('在线算力电脑 ({count})', { count: onlineCount })}</h2>
    <button type="button" class="ph-enroll-btn" disabled={scanningQr} data-testid="phone-devices-enroll-btn" onclick={() => void handleEnrollQrScan()}>
      <UiIcon name="qr-code" size={15} /><span>{t('入网')}</span>
    </button>
  </div>

  {#if qrNotice}
    <div class="ph-dev-qr-notice" class:is-warn={qrNotice.status !== 'scanned'} role="status" aria-live="polite" data-testid="phone-devices-qr-notice" data-qr-status={qrNotice.status}>
      <span>{qrNotice.text}</span>
      {#if qrNotice.showManualBtn}
        <button type="button" class="ph-dev-qr-manual-btn" data-testid="phone-devices-manual-pair-btn" onclick={onOpenPairEnroll}>{isEn() ? 'Manual Pair' : '手动配对'}</button>
      {/if}
    </div>
  {/if}

  {#if computeNodes.length === 0 && (refreshing || connStore.status === 'reconnecting')}
    <div class="ph-card ph-skel-card" role="status" aria-busy="true" data-testid="phone-devices-skeleton">
      <div class="ph-skel-line is-wide"></div>
      <div class="ph-skel-line is-mid"></div>
    </div>
  {:else if computeNodes.length === 0}
    <div class="ph-empty" data-testid="phone-devices-empty"><UiIcon name="server" size={28} /><span>{t('未检测到算力电脑，下拉刷新或点击入网')}</span></div>
  {:else}
    <div class="ph-dev-grid" data-testid="phone-devices-grid">
      {#each computeNodes as node (node.deviceId)}
        {@const isPrimary = node.isPrimary || (clusterStore.status.primaryDeviceId !== '' && node.deviceId === clusterStore.status.primaryDeviceId)}
        {@const isSelected = selectedDeviceId === node.deviceId}
        {@const bCount = botCountForNode(node)}
        {@const remoteAllowed = node.online && node.remoteControlAllowed !== false}
        <article class="ph-card ph-dev-card" class:is-primary-highlight={isPrimary} class:is-selected={isSelected} data-selected={isSelected ? 'true' : 'false'} data-testid="phone-device-card-{node.deviceId}">
          <button type="button" class="ph-dev-card-select" aria-pressed={isSelected} onclick={() => selectCard(node)}>
            <span class="ph-dev-top">
              <span class="ph-dev-ico" aria-hidden="true"><UiIcon name={resolveDeviceIcon(node)} size={18} /><span class="ph-dot ph-dev-dot" class:is-online={node.online}></span></span>
              <span class="ph-dev-badge" class:is-primary={isPrimary} class:is-online={!isPrimary && node.online}>{isPrimary ? t('主电脑') : node.online ? t('在线') : t('离线')}</span>
            </span>
            <span class="ph-dev-name"><OsBrandIcon {node} size={14} /><span>{formatDeviceLabel(node.deviceId, node)}</span></span>
            <span class="ph-dev-sub" data-testid="phone-device-bots-{node.deviceId}">{formatSubline(node, isPrimary, bCount)}</span>
          </button>
          {#if !isMobileNode(node)}
            <button type="button" class="ph-dev-remote-cta" disabled={!remoteAllowed} data-testid="phone-device-remote-{node.deviceId}" onclick={(ev) => { ev.stopPropagation(); onOpenRemoteDesk(node.deviceId); }}>
              <UiIcon name="monitor" size={14} /><span>{t('远程')}</span>
            </button>
          {/if}
        </article>
      {/each}
    </div>
  {/if}
</div>

<PhoneDeviceDetailSheet node={detailNode} botCount={detailNode ? botCountForNode(detailNode) : 0} onClose={() => (detailNode = null)} {onOpenRemoteDesk} onRequestSetPrimary={(target) => { detailNode = null; primaryConfirmNode = target; }} />
<ClusterPrimaryConfirmModal open={primaryConfirmNode !== null} targetNode={primaryConfirmNode} onClose={() => (primaryConfirmNode = null)} />

<style>
  .ph-dev-scroll { display: flex; flex-direction: column; gap: 12px; }
  .ph-dev-head { display: flex; align-items: center; justify-content: space-between; gap: 8px; padding: 2px 2px 0; flex-shrink: 0; }
  .ph-dev-title { margin: 0; font-size: 14px; font-weight: 600; color: var(--ph-text-2); min-width: 0; flex: 1 1 auto; }
  .ph-enroll-btn { display: inline-flex; align-items: center; gap: 6px; min-height: 40px; padding: 0 14px; flex-shrink: 0; white-space: nowrap; border-radius: 999px; border: 1px solid var(--ph-border-strong); background: var(--ph-surface); color: var(--ph-text); font-size: 13px; font-weight: 600; cursor: pointer; }
  .ph-dev-grid { display: grid; grid-template-columns: repeat(2, minmax(0, 1fr)); gap: 10px; flex-shrink: 0; }
  .ph-dev-card { display: flex; flex-direction: column; gap: 10px; padding: 12px; border-radius: 14px; min-width: 0; flex-shrink: 0; transition: border-color 140ms ease; }
  .ph-dev-card.is-selected { border-color: var(--ph-blue); box-shadow: 0 0 0 1px var(--ph-blue); }
  .ph-dev-card-select { flex: 1 1 auto; min-width: 0; width: 100%; border: none; background: transparent; padding: 0; margin: 0; color: inherit; cursor: pointer; display: flex; flex-direction: column; gap: 6px; text-align: left; }
  .ph-dev-top { display: flex; align-items: flex-start; justify-content: space-between; gap: 6px; width: 100%; }
  .ph-dev-ico { position: relative; width: 36px; height: 36px; flex-shrink: 0; border-radius: 10px; background: var(--ph-surface-2); border: 1px solid var(--ph-border); color: var(--ph-text); display: inline-flex; align-items: center; justify-content: center; }
  .ph-dev-dot { position: absolute; right: -2px; bottom: -2px; width: 8px; height: 8px; border: 1.5px solid var(--ph-surface); }
  .ph-dev-badge { padding: 2px 7px; border-radius: 999px; font-size: 11px; font-weight: 600; white-space: nowrap; background: var(--ph-surface-2); color: var(--ph-text-muted); border: 1px solid var(--ph-border); }
  .ph-dev-badge.is-primary { background: var(--color-accent-subtle); color: var(--color-accent); border-color: transparent; }
  .ph-dev-badge.is-online { background: var(--color-success-subtle); color: var(--color-success); border-color: transparent; }
  .ph-dev-name { display: inline-flex; align-items: center; gap: 5px; font-size: 14px; font-weight: 600; color: var(--ph-text); overflow: hidden; text-overflow: ellipsis; white-space: nowrap; min-width: 0; width: 100%; }
  .ph-dev-name > span { overflow: hidden; text-overflow: ellipsis; white-space: nowrap; min-width: 0; }
  .ph-dev-sub { font-size: 12px; color: var(--ph-text-muted); overflow: hidden; text-overflow: ellipsis; white-space: nowrap; width: 100%; font-variant-numeric: tabular-nums; }
  .ph-dev-remote-cta { width: 100%; min-height: 40px; padding: 0 12px; flex-shrink: 0; border-radius: 9px; border: 1px solid var(--ph-border-strong); background: var(--ph-surface-2); color: var(--ph-text); font-size: 12.5px; font-weight: 600; display: inline-flex; align-items: center; justify-content: center; gap: 5px; white-space: nowrap; cursor: pointer; }
  .ph-dev-remote-cta:disabled { opacity: 0.45; cursor: not-allowed; }
  @media (min-width: 640px) { .ph-dev-grid { grid-template-columns: repeat(3, minmax(0, 1fr)); } }
  .ph-dev-qr-notice { display: flex; align-items: center; justify-content: space-between; gap: 8px; flex-wrap: wrap; flex-shrink: 0; padding: 8px 11px; border-radius: 10px; border: 1px solid var(--ph-border-strong); background: var(--ph-surface); color: var(--ph-text); font-size: 12px; line-height: 1.4; }
  .ph-dev-qr-notice.is-warn { border-color: var(--ph-amber-border); background: var(--ph-amber-bg); color: var(--ph-amber-text); }
  .ph-dev-qr-manual-btn { flex-shrink: 0; min-height: 28px; min-width: 72px; padding: 0 10px; border-radius: 8px; border: 1px solid var(--ph-border-strong); background: var(--ph-surface); color: var(--ph-text); font-size: 12px; font-weight: 600; white-space: nowrap; cursor: pointer; }
</style>

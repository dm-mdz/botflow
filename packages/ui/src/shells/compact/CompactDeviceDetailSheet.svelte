<script lang="ts">
  import './compact_sheet_detent.css';
  import { resolveDeviceIcon } from '../../lib/device_icon';
  import { t } from '../../lib/i18n/index.svelte';
  import { canSetNodeAsPrimary, clusterStore, formatDeviceLabel, type ClusterNode } from '../../bindings/cluster.svelte';
  import { remoteDeskStore } from '../../bindings/remote_desk.svelte';
  import { hostBridge } from '../../app/host_platform_adapter';
  import { OsBrandIcon, UiIcon } from '../../components/common';

  interface Props {
    node: ClusterNode | null;
    botCount?: number;
    onClose: () => void;
    onOpenRemoteDesk: (deviceId: string) => void;
    onRequestSetPrimary: (node: ClusterNode) => void;
  }

  let { node, botCount = 0, onClose, onOpenRemoteDesk, onRequestSetPrimary }: Props = $props();

  const DISMISS_DRAG_THRESHOLD_PX = 72;
  const DETENT_SNAP_THRESHOLD_PX = 56;
  let sheetEl = $state<HTMLDivElement | null>(null);
  let detentState = $state<{ key: string; detent: 'default' | 'full' } | null>(null);
  let dragY = $state(0);
  let dragging = $state(false);
  let dragOrigin: { x: number; y: number } | null = null;
  let prevRawSheetKey = '';
  let openEpoch = 0;
  const sheetKey = $derived.by(() => {
    const raw = node?.deviceId ?? '';
    if (!raw) {
      prevRawSheetKey = '';
      return '';
    }
    if (raw !== prevRawSheetKey) {
      prevRawSheetKey = raw;
      openEpoch += 1;
    }
    return `${raw}#${openEpoch}`;
  });
  const detent = $derived<'default' | 'full'>(sheetKey && detentState?.key === sheetKey ? detentState.detent : 'default');
  const isFullscreen = $derived(detent === 'full');

  function hasScrolledAncestor(target: EventTarget | null): boolean {
    for (let cur = target instanceof HTMLElement ? target : null; cur; cur = cur.parentElement) {
      if (cur.scrollTop > 0) return true;
      if (cur === sheetEl) break;
    }
    return Boolean(sheetEl && sheetEl.scrollTop > 0);
  }

  function resetDrag(): void { dragY = 0; dragging = false; dragOrigin = null; }
  $effect(() => { if (sheetKey) return () => { resetDrag(); }; });

  function setDetent(next: 'default' | 'full'): void {
    if (!sheetKey) return;
    detentState = { key: sheetKey, detent: next };
    resetDrag();
    void hostBridge.triggerHaptic?.('selection')?.catch(() => undefined);
  }

  function handleTouchStart(ev: TouchEvent): void {
    if (!node || ev.touches.length !== 1 || hasScrolledAncestor(ev.target)) return;
    if (ev.target instanceof Element && ev.target.closest('button, a, input, select, textarea')) return;
    dragOrigin = { x: ev.touches[0].clientX, y: ev.touches[0].clientY };
    dragging = false;
    dragY = 0;
  }

  function handleTouchMove(ev: TouchEvent): void {
    if (!dragOrigin || ev.touches.length !== 1) return;
    if (hasScrolledAncestor(ev.target)) return resetDrag();
    const dx = ev.touches[0].clientX - dragOrigin.x;
    const dy = ev.touches[0].clientY - dragOrigin.y;
    if (!dragging) {
      if (Math.abs(dx) > 10 && Math.abs(dx) > Math.abs(dy)) return resetDrag();
      if (!((!isFullscreen && dy <= -6) || dy >= 6)) return;
      dragging = true;
    }
    dragY = isFullscreen ? (dy <= 0 ? 0 : Math.min(240, dy)) : Math.max(-180, Math.min(280, dy));
    if (dragY !== 0 && ev.cancelable) ev.preventDefault();
  }

  function handleTouchEnd(): void {
    if (!dragOrigin) return;
    const curY = dragY;
    const wasDragging = dragging;
    resetDrag();
    if (!wasDragging) return;
    if (!isFullscreen && curY < -DETENT_SNAP_THRESHOLD_PX) return setDetent('full');
    if (isFullscreen && curY > DETENT_SNAP_THRESHOLD_PX) return setDetent('default');
    if (!isFullscreen && curY > DISMISS_DRAG_THRESHOLD_PX) {
      void hostBridge.triggerHaptic?.('light')?.catch(() => undefined);
      onClose();
    }
  }

  const isPrimary = $derived(
    Boolean(node && (node.isPrimary || (clusterStore.status.primaryDeviceId !== '' && node.deviceId === clusterStore.status.primaryDeviceId))),
  );
  const canSetPrimary = $derived(Boolean(node && canSetNodeAsPrimary(node, clusterStore.status)));
  let prevProbeKey = '', probeEpochSeq = 0;
  const probeEpoch = $derived.by(() => {
    const key = node?.online ? (node.deviceId ?? '') : '';
    if (!key) { prevProbeKey = ''; return 0; }
    if (key !== prevProbeKey) { prevProbeKey = key; probeEpochSeq += 1; }
    return probeEpochSeq;
  });
  let probedState = $state<{ epoch: number; deviceId: string; allowed: boolean } | null>(null);

  $effect(() => {
    const devId = node?.deviceId ?? null;
    const epoch = probeEpoch;
    if (!devId || !node?.online || epoch <= 0) return;
    let cancelled = false;
    void remoteDeskStore.refreshHostCapability(devId).then((allowed) => {
      if (!cancelled) probedState = { epoch, deviceId: devId, allowed };
    }).catch(() => undefined);
    return () => { cancelled = true; };
  });

  const remoteAllowed = $derived(
    Boolean(node && node.online && (probeEpoch > 0 && probedState?.epoch === probeEpoch && probedState.deviceId === node.deviceId ? probedState.allowed : node.remoteControlAllowed !== false)),
  );
  function handleKeyDown(ev: KeyboardEvent): void {
    if (ev.key !== 'Escape' || ev.isComposing || ev.keyCode === 229 || ev.defaultPrevented) return;
    ev.preventDefault();
    ev.stopPropagation();
    onClose();
  }
</script>

{#if node}
  <div class="ph-sheet-scrim" role="dialog" aria-modal="true" aria-label={t('算力设备详情')} data-testid="phone-device-detail-sheet" onclick={(ev) => { if (ev.target === ev.currentTarget) onClose(); }} onkeydown={handleKeyDown} tabindex="-1">
    <div bind:this={sheetEl} class="ph-sheet-card ph-dev-detail ph-sheet-detent is-card" class:is-fullscreen={isFullscreen} class:is-dragging={dragging} style:transform={dragY !== 0 ? `translateY(${Math.round(dragY)}px)` : undefined} data-detent={detent} data-drag-y={dragY !== 0 ? Math.round(dragY) : undefined}>
      <div class="ph-dev-drag-zone" role="presentation" data-testid="phone-device-detail-drag-handle" ontouchstart={handleTouchStart} ontouchmove={handleTouchMove} ontouchend={handleTouchEnd} ontouchcancel={resetDrag}>
        <div class="ph-sheet-handle" aria-hidden="true"></div>
        <div class="ph-dev-detail-head">
          <span class="ph-dev-detail-ico" aria-hidden="true"><UiIcon name={resolveDeviceIcon(node)} size={20} /></span>
          <div class="ph-dev-detail-meta">
            <h3>{formatDeviceLabel(node.deviceId, node)}</h3>
            <div class="ph-dev-detail-badges">
              <span class="ph-pill" class:is-amber={isPrimary} class:is-muted={!isPrimary}>{isPrimary ? t('主电脑') : t('算力节点')}</span>
              <span class="ph-pill" class:is-green={node.online} class:is-muted={!node.online}>{node.online ? t('在线') : t('离线')}</span>
            </div>
          </div>
          <button type="button" class="ph-sheet-detent-btn" aria-label={isFullscreen ? t('收起全屏') : t('展开全屏')} aria-expanded={isFullscreen} data-testid="phone-device-detail-fullscreen-btn" onclick={() => setDetent(isFullscreen ? 'default' : 'full')}>
            <UiIcon name={isFullscreen ? 'minimize' : 'maximize'} size={15} />
          </button>
          <button type="button" class="ph-dev-close-btn" aria-label={t('关闭')} data-testid="phone-device-detail-close" onclick={onClose}><UiIcon name="x" size={16} /></button>
        </div>
      </div>
      <dl class="ph-dev-summary" data-testid="phone-device-detail-summary">
        <div class="ph-dev-stat"><dt>{t('平台')}</dt><dd class="ph-dev-stat-os"><OsBrandIcon {node} size={13} /><span>{node.osLabel || t('桌面端')}</span></dd></div>
        <div class="ph-dev-stat"><dt>{t('延迟')}</dt><dd>{node.online ? (node.rttMs > 0 ? `${Math.round(node.rttMs)}ms` : t('直连')) : t('离线')}</dd></div>
        <div class="ph-dev-stat"><dt>{t('Bot 数')}</dt><dd>{botCount}</dd></div>
      </dl>
      <div class="ph-dev-detail-actions">
        <button type="button" class="ph-dev-cta is-primary" disabled={!remoteAllowed} data-testid="phone-device-detail-remote-btn" onclick={() => { const devId = node.deviceId; onClose(); onOpenRemoteDesk(devId); }}>
          <UiIcon name="monitor" size={16} /><span>{t('远程桌面')}</span>
        </button>
        {#if canSetPrimary}
          <button type="button" class="ph-dev-cta is-amber" data-testid="phone-device-detail-set-primary-btn" onclick={() => onRequestSetPrimary(node)}><span>{t('设为主设备')}</span></button>
        {/if}
      </div>
    </div>
  </div>
{/if}

<style>
  .ph-dev-detail { display: flex; flex-direction: column; gap: 12px; }
  .ph-dev-drag-zone { display: flex; flex-direction: column; gap: 12px; touch-action: none; }
  .ph-dev-detail-head { display: flex; align-items: center; gap: 8px; }
  .ph-dev-detail-ico { width: 40px; height: 40px; border-radius: 10px; background: var(--ph-surface-2); border: 1px solid var(--ph-border); color: var(--ph-text); display: inline-flex; align-items: center; justify-content: center; flex-shrink: 0; }
  .ph-dev-detail-meta { flex: 1 1 auto; min-width: 0; display: flex; flex-direction: column; gap: 4px; }
  .ph-dev-detail-meta h3 { margin: 0; font-size: 15px; font-weight: 700; overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
  .ph-dev-detail-badges { display: flex; gap: 6px; }
  .ph-dev-close-btn { width: 32px; height: 32px; border-radius: 999px; border: 1px solid var(--ph-border); background: var(--ph-surface-2); color: var(--ph-text); display: inline-flex; align-items: center; justify-content: center; cursor: pointer; flex-shrink: 0; }
  .ph-dev-summary { margin: 0; padding: 8px; border-radius: 12px; background: var(--ph-surface-2); border: 1px solid var(--ph-border); display: grid; grid-template-columns: repeat(3, minmax(0, 1fr)); gap: 6px; }
  .ph-dev-stat { padding: 6px 8px; border-radius: 8px; background: var(--ph-surface); display: flex; flex-direction: column; gap: 2px; min-width: 0; }
  .ph-dev-stat dt { font-size: 11px; color: var(--ph-text-muted); }
  .ph-dev-stat dd { margin: 0; font-size: 13px; font-weight: 600; color: var(--ph-text); overflow: hidden; text-overflow: ellipsis; white-space: nowrap; font-variant-numeric: tabular-nums; }
  .ph-dev-stat-os { display: inline-flex; align-items: center; gap: 4px; }
  .ph-dev-detail-actions { display: flex; flex-direction: column; gap: 8px; }
  .ph-dev-cta { height: 42px; border-radius: 10px; border: 1px solid var(--ph-border-strong); background: var(--ph-surface-2); color: var(--ph-text); font-size: 14px; font-weight: 600; display: inline-flex; align-items: center; justify-content: center; gap: 7px; cursor: pointer; }
  .ph-dev-cta.is-primary { background: var(--ph-blue); border-color: var(--ph-blue); color: var(--color-text-inverse); }
  .ph-dev-cta.is-amber { background: var(--ph-amber-bg); border-color: var(--ph-amber-border); color: var(--ph-amber-text); }
  .ph-dev-cta:disabled { opacity: 0.45; cursor: not-allowed; }
</style>

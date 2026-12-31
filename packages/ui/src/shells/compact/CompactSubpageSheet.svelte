<script lang="ts">
  import './compact_sheet_detent.css';
  import type { Snippet } from 'svelte';
  import { t } from '../../lib/i18n/index.svelte';
  import { hostBridge } from '../../app/host_platform_adapter';
  import { pluginsStore } from '../../bindings/plugins.svelte';
  import { UiIcon } from '../../components/common';
  import {
    BotExecPermsPane, PluginFramePane, PrefsSettingsPane,
    SecuritySettingsPane, StorageSettingsPane, UsagePane, VaultSettingsPane,
  } from '../../components/settings';
  import { SchedulesTab, ToolsPluginsPane } from '../../components/workbench';
  import type { PhoneSubpageId } from './compact_types';

  interface Props {
    page: PhoneSubpageId | null;
    projId: number;
    vaultSlot?: Snippet<[{ onBack: () => void }]>;
    onClose: () => void;
  }

  let { page, projId, vaultSlot, onClose }: Props = $props();

  const DISMISS_DRAG_THRESHOLD_PX = 72;
  const DETENT_SNAP_THRESHOLD_PX = 56;
  const STATIC_TITLE_MAP: Record<Exclude<PhoneSubpageId, `plugin:${string}`>, string> = {
    schedules: '定时任务', plugins: '工具与插件', usage: '用量统计', prefs: '通用',
    accounts: '模型与权限', permissions: '模型与权限', security: '安全', vault: '密码保险箱', storage: '数据与备份',
  };

  let bodyEl = $state<HTMLDivElement | null>(null);
  let detentState = $state<{ key: string; detent: 'default' | 'full' } | null>(null);
  let dragY = $state(0);
  let dragging = $state(false);
  let dragOrigin: { x: number; y: number } | null = null;
  let prevRawSheetKey = '';
  let openEpoch = 0;
  const sheetKey = $derived.by(() => {
    const raw = page ?? '';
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
  const pluginPageId = $derived(page && page.startsWith('plugin:') ? page.slice('plugin:'.length) : null);

  const sheetTitle = $derived.by(() => {
    if (!page) return '';
    if (pluginPageId !== null) {
      const manifest = pluginsStore.getById(pluginPageId);
      return manifest?.name ? t(manifest.name) : pluginPageId || t('插件');
    }
    return t(STATIC_TITLE_MAP[page as Exclude<PhoneSubpageId, `plugin:${string}`>]);
  });

  function resetDrag(): void { dragY = 0; dragging = false; dragOrigin = null; }
  $effect(() => { if (sheetKey) return () => { resetDrag(); }; });

  function setDetent(next: 'default' | 'full'): void {
    if (!sheetKey) return;
    detentState = { key: sheetKey, detent: next };
    resetDrag();
    void hostBridge.triggerHaptic?.('selection')?.catch(() => undefined);
  }

  function handleTouchStart(ev: TouchEvent): void {
    if (!page || ev.touches.length !== 1) return;
    if (bodyEl && bodyEl.scrollTop > 0 && ev.target instanceof Node && bodyEl.contains(ev.target)) return;
    if (ev.target instanceof Element && ev.target.closest('button, a, input, select, textarea')) return;
    dragOrigin = { x: ev.touches[0].clientX, y: ev.touches[0].clientY };
    dragging = false;
    dragY = 0;
  }

  function handleTouchMove(ev: TouchEvent): void {
    if (!dragOrigin || ev.touches.length !== 1) return;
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
  function handleKeyDown(ev: KeyboardEvent): void {
    if (ev.key !== 'Escape' || ev.isComposing || ev.keyCode === 229 || ev.defaultPrevented) return;
    ev.preventDefault();
    ev.stopPropagation();
    onClose();
  }
</script>

{#if page}
  <div class="ph-subpage-scrim" role="presentation" onclick={(ev) => { if (ev.target === ev.currentTarget) onClose(); }} onkeydown={handleKeyDown}>
    <div class="ph-subpage ph-sheet-detent" class:is-fullscreen={isFullscreen} class:is-dragging={dragging} style:transform={dragY !== 0 ? `translateY(${Math.round(dragY)}px)` : undefined} role="dialog" aria-modal="true" aria-label={sheetTitle} tabindex="-1" data-detent={detent} data-drag-y={dragY !== 0 ? Math.round(dragY) : undefined} data-testid="phone-subpage-{page}">
      <div class="ph-subpage-drag-zone" role="presentation" data-testid="phone-subpage-drag-handle" ontouchstart={handleTouchStart} ontouchmove={handleTouchMove} ontouchend={handleTouchEnd} ontouchcancel={resetDrag}>
        <div class="ph-subpage-handle-row" aria-hidden="true"><div class="ph-sheet-handle"></div></div>
        <header class="ph-subpage-head">
          <div class="ph-subpage-head-lead">
            <button type="button" class="ph-circle-btn" aria-label={t('返回')} data-testid="phone-topbar-back" onclick={onClose}><UiIcon name="chevron-left" size={18} /></button>
            <span class="ph-subpage-title">{sheetTitle}</span>
          </div>
          <button type="button" class="ph-sheet-detent-btn" aria-label={isFullscreen ? t('收起全屏') : t('展开全屏')} aria-expanded={isFullscreen} data-testid="phone-subpage-fullscreen-btn" onclick={() => setDetent(isFullscreen ? 'default' : 'full')}>
            <UiIcon name={isFullscreen ? 'minimize' : 'maximize'} size={15} />
          </button>
        </header>
      </div>
      <div bind:this={bodyEl} class="ph-subpage-body" class:is-plugin-frame={pluginPageId !== null}>
        {#if pluginPageId !== null}<PluginFramePane pluginId={pluginPageId} {projId} />
        {:else if page === 'schedules'}<SchedulesTab />
        {:else if page === 'plugins'}<ToolsPluginsPane {projId} />
        {:else if page === 'usage'}<UsagePane paneVisible={true} />
        {:else if page === 'prefs'}<PrefsSettingsPane showVersionCard={true} />
        {:else if page === 'permissions' || page === 'accounts'}<BotExecPermsPane {projId} />
        {:else if page === 'security'}<SecuritySettingsPane {projId} />
        {:else if page === 'vault'}{#if vaultSlot}{@render vaultSlot({ onBack: onClose })}{:else}<VaultSettingsPane />{/if}
        {:else if page === 'storage'}<StorageSettingsPane />{/if}
      </div>
    </div>
  </div>
{/if}

<style>
  .ph-subpage { animation: ph-subpage-in 220ms cubic-bezier(0.22, 1, 0.36, 1) backwards; }
  @keyframes ph-subpage-in { from { transform: translateY(24px); opacity: 0; } to { transform: translateY(0); opacity: 1; } }
  @media (prefers-reduced-motion: reduce) { .ph-subpage { animation: none; } }
  .ph-subpage-body { flex: 1 1 auto; min-width: 0; min-height: 0; overflow-y: auto; overflow-x: hidden; -webkit-overflow-scrolling: touch; padding: 8px 14px calc(24px + max(env(safe-area-inset-bottom, 0px), var(--bf-safe-bottom, 0px))); box-sizing: border-box; }
  :global(.ph-subpage-body .bf-st-meta) { min-width: 0; }
  .ph-subpage-body.is-plugin-frame { padding: 0; display: flex; flex-direction: column; }
</style>

<script lang="ts">
  import { isEn, t } from '../../../lib/i18n/index.svelte';
  import type { AfarPresentationMode, NativeRemoteDeskMetrics, RemoteDisplayInfo, RemoteInputMode } from '../../../bindings/remote_desk.svelte';
  import { attachPopoverDismiss, UiIcon } from '../../common';
  import {
    AFAR_FPS_PRESETS, AFAR_HUD_AUTO_COLLAPSE_MS, AFAR_PILL_IDLE_DIM_MS, AFAR_RESOLUTION_PRESETS,
    formatDisplayOptionLabel, formatMetricsPillText, loadSavedAfarPillPos, resolveAfarPillDock,
    saveAfarPillPos, type AfarDockEdge,
  } from './afar_stage_helpers';

  interface Props {
    hostName: string;
    presentation: AfarPresentationMode;
    isAfarMode: boolean;
    isCdpMode: boolean;
    isDesktopHost?: boolean;
    isMacHost?: boolean;
    connecting?: boolean;
    canTogglePresentation: boolean;
    canEscalateToAfar: boolean;
    showAtomicHandBack: boolean;
    displays: readonly RemoteDisplayInfo[];
    activeDisplayId: number;
    activeMaxWidth?: number;
    activeMaxHeight?: number;
    activeFps: number;
    inputMode: RemoteInputMode;
    audioDown: boolean;
    audioUp?: boolean;
    audioUpAvailable?: boolean;
    clipboardSync: boolean;
    vaultClipboardGuarded: boolean;
    metrics: NativeRemoteDeskMetrics | null;
    busy?: boolean;
    onTogglePresentation: () => void;
    onSelectDisplay: (displayId: number) => void;
    onApplyDisplayProfile?: (opts: { maxWidth: number; maxHeight: number; fps: number }) => void;
    onToggleKeyboard?: () => void;
    onSendShortcut?: (keys: string) => void;
    onToggleAudio: () => void;
    onToggleMic?: () => void;
    onToggleClipboard: () => void;
    onToggleInputMode: () => void;
    onReleaseAll: () => void;
    onEscalateToAfar?: () => void;
    onEmergencyDisconnect: () => void;
    onHandBack?: () => void;
  }

  let {
    hostName, presentation, isAfarMode, isCdpMode, isDesktopHost = false, isMacHost = false, connecting = false,
    canTogglePresentation, canEscalateToAfar, showAtomicHandBack, displays, activeDisplayId, activeMaxWidth = 0,
    activeMaxHeight = 0, activeFps, inputMode, audioDown, audioUp = false, audioUpAvailable = false, clipboardSync,
    vaultClipboardGuarded, metrics, busy = false, onTogglePresentation, onSelectDisplay, onApplyDisplayProfile,
    onToggleKeyboard, onSendShortcut, onToggleAudio, onToggleMic, onToggleClipboard, onToggleInputMode, onReleaseAll,
    onEscalateToAfar, onEmergencyDisconnect, onHandBack,
  }: Props = $props();

  const isFullscreen = $derived(presentation === 'fullscreen');
  const metricsText = $derived(formatMetricsPillText(metrics, activeFps, t('等待连接')));
  const activeResPreset = $derived(
    AFAR_RESOLUTION_PRESETS.find((p) => p.maxWidth === activeMaxWidth && p.maxHeight === activeMaxHeight) ?? AFAR_RESOLUTION_PRESETS[0],
  );
  const displayBtnLabel = $derived(`${isEn() ? activeResPreset.labelEn : activeResPreset.labelZh}·${activeFps || 60}`);
  const savedPos = loadSavedAfarPillPos();

  let hudExpanded = $state(false);
  let activePopover = $state<'none' | 'more' | 'display' | 'shortcuts'>('none');
  let pillDimmed = $state(false);
  let dockEdge = $state<AfarDockEdge>(savedPos?.edge ?? 'right');
  let pillTopPx = $state(savedPos?.topPx ?? 16);
  let moreBtnEl = $state<HTMLButtonElement | undefined>(undefined);
  let moreMenuEl = $state<HTMLDivElement | undefined>(undefined);
  let displayBtnEl = $state<HTMLButtonElement | undefined>(undefined);
  let displayPopEl = $state<HTMLDivElement | undefined>(undefined);
  let shortcutsBtnEl = $state<HTMLButtonElement | undefined>(undefined);
  let shortcutsPopEl = $state<HTMLDivElement | undefined>(undefined);
  let dimTimer: ReturnType<typeof setTimeout> | null = null;
  let collapseTimer: ReturnType<typeof setTimeout> | null = null;
  let dragStart: { x: number; y: number; moved: boolean } | null = null;
  let suppressNextPillClick = false;
  const moreOpen = $derived(activePopover === 'more');
  const displayOpen = $derived(activePopover === 'display');
  const shortcutsOpen = $derived(activePopover === 'shortcuts');
  const anyPopoverOpen = $derived(activePopover !== 'none');

  function clearDimTimer(): void {
    if (dimTimer) clearTimeout(dimTimer);
    dimTimer = null;
  }
  function clearCollapseTimer(): void {
    if (collapseTimer) clearTimeout(collapseTimer);
    collapseTimer = null;
  }
  function armDimTimer(): void {
    clearDimTimer();
    dimTimer = setTimeout(() => {
      dimTimer = null;
      pillDimmed = true;
    }, AFAR_PILL_IDLE_DIM_MS);
  }
  function armCollapseTimer(): void {
    clearCollapseTimer();
    if (!hudExpanded || anyPopoverOpen) return;
    collapseTimer = setTimeout(() => {
      collapseTimer = null;
      if (!anyPopoverOpen) collapseToPill();
    }, AFAR_HUD_AUTO_COLLAPSE_MS);
  }
  function expandHud(): void {
    clearDimTimer();
    pillDimmed = false;
    hudExpanded = true;
    armCollapseTimer();
  }
  function collapseToPill(): void {
    clearCollapseTimer();
    activePopover = 'none';
    hudExpanded = false;
    pillDimmed = false;
    if (isFullscreen) armDimTimer();
  }
  function togglePopover(kind: 'more' | 'display' | 'shortcuts'): void {
    activePopover = activePopover === kind ? 'none' : kind;
    if (activePopover !== 'none') clearCollapseTimer();
    else armCollapseTimer();
  }
  function pickResolution(maxWidth: number, maxHeight: number): void {
    onApplyDisplayProfile?.({ maxWidth, maxHeight, fps: activeFps || 60 });
    armCollapseTimer();
  }
  function pickFps(fps: number): void {
    onApplyDisplayProfile?.({ maxWidth: activeMaxWidth, maxHeight: activeMaxHeight, fps });
    armCollapseTimer();
  }

  function handlePillClick(): void {
    if (suppressNextPillClick) {
      suppressNextPillClick = false;
      return;
    }
    expandHud();
  }
  function handlePillPointerDown(ev: PointerEvent): void {
    clearDimTimer();
    pillDimmed = false;
    suppressNextPillClick = false;
    dragStart = { x: ev.clientX, y: ev.clientY, moved: false };
    try {
      (ev.currentTarget as HTMLElement | null)?.setPointerCapture?.(ev.pointerId);
    } catch (err) { void err; }
  }
  function handlePillPointerMove(ev: PointerEvent): void {
    if (!dragStart) return;
    if (Math.hypot(ev.clientX - dragStart.x, ev.clientY - dragStart.y) >= 6) dragStart.moved = true;
    if (dragStart.moved) {
      const vh = typeof window !== 'undefined' && window.innerHeight > 0 ? window.innerHeight : 800;
      pillTopPx = Math.max(12, Math.min(vh - 44, Math.round(ev.clientY)));
    }
  }

  function handlePillPointerUp(ev: PointerEvent): void {
    if (!dragStart) return;
    const moved = dragStart.moved;
    dragStart = null;
    if (!moved) return;
    suppressNextPillClick = true;
    const vw = typeof window !== 'undefined' && window.innerWidth > 0 ? window.innerWidth : 390;
    const vh = typeof window !== 'undefined' && window.innerHeight > 0 ? window.innerHeight : 800;
    const snapped = resolveAfarPillDock(ev.clientX, ev.clientY, vw, vh);
    dockEdge = snapped.edge;
    pillTopPx = snapped.topPx;
    saveAfarPillPos(snapped.edge, snapped.topPx);
    armDimTimer();
  }
  $effect(() => {
    if (!isFullscreen) {
      clearDimTimer();
      clearCollapseTimer();
      let cancelled = false;
      queueMicrotask(() => {
        if (cancelled) return;
        hudExpanded = false;
        activePopover = 'none';
        pillDimmed = false;
      });
      return () => { cancelled = true; };
    }
    if (!hudExpanded) armDimTimer();
    return () => { clearDimTimer(); clearCollapseTimer(); };
  });

  $effect(() => {
    if (activePopover === 'none') return;
    return attachPopoverDismiss({
      id: `afar-hud-popover-${activePopover}`,
      getInsideElements: () => [moreBtnEl, moreMenuEl, displayBtnEl, displayPopEl, shortcutsBtnEl, shortcutsPopEl],
      onClose: () => {
        activePopover = 'none';
        armCollapseTimer();
      },
    });
  });
</script>

{#if !isFullscreen}
  <header class="afar-mini-head" data-testid="afar-stage-hud" data-mode="mini_centered">
    <div class="afar-mini-left">
      <span class="afar-status-dot" class:is-live={isAfarMode || isCdpMode} aria-hidden="true"></span>
      <span class="afar-mini-title">{hostName || t('远程桌面')}</span>
      <span class="afar-sr-only" data-testid="afar-hud-metrics-pill">{metricsText}</span>
    </div>
    <div class="afar-mini-acts">
      {#if showAtomicHandBack && onHandBack}
        <button type="button" class="afar-mini-btn is-primary" disabled={busy} aria-label={t('完成并交还')} data-testid="afar-hud-handback-btn" onclick={onHandBack}>
          <UiIcon name="check" size={13} /><span>{t('交还')}</span>
        </button>
      {/if}
      {#if !isCdpMode}
        <button type="button" class="afar-mini-btn is-fullscreen-cta" disabled={!canTogglePresentation || connecting || busy} title={connecting ? (isEn() ? 'Connecting remote desktop…' : '正在连接远程桌面，请稍候…') : t('全屏')} aria-label={connecting ? (isEn() ? 'Fullscreen (connecting)' : '全屏（正在连接）') : t('全屏')} data-connecting={connecting ? 'true' : 'false'} data-testid="afar-hud-presentation-toggle" onclick={onTogglePresentation}>
          <UiIcon name="maximize" size={13} /><span>{t('全屏')}</span>
        </button>
      {/if}
      <button type="button" class="afar-mini-btn is-danger" aria-label={t('关闭')} data-testid="afar-hud-disconnect-btn" onclick={onEmergencyDisconnect}>
        <UiIcon name="x" size={13} /><span>{t('关闭')}</span>
      </button>
    </div>
  </header>
{:else}
  <div
    class="afar-float-hud is-edge-{dockEdge}"
    style:--afar-pill-top="{pillTopPx}px"
    data-testid="afar-stage-hud"
    data-mode="fullscreen"
    data-hud-state={hudExpanded ? 'expanded' : 'pill'}
    data-dock-edge={dockEdge}
    data-pill-dimmed={pillDimmed ? 'true' : 'false'}
  >
    <button
      type="button"
      class="afar-hud-pill"
      class:is-hidden={hudExpanded}
      class:is-dimmed={pillDimmed}
      aria-label="Afar"
      data-testid="afar-hud-pill"
      data-dimmed={pillDimmed ? 'true' : 'false'}
      data-dock-edge={dockEdge}
      onpointerenter={() => { clearDimTimer(); pillDimmed = false; }}
      onpointerleave={() => { if (!dragStart && !hudExpanded && isFullscreen) armDimTimer(); }}
      onpointerdown={handlePillPointerDown}
      onpointermove={handlePillPointerMove}
      onpointerup={handlePillPointerUp}
      onpointercancel={() => { dragStart = null; suppressNextPillClick = false; armDimTimer(); }}
      onclick={handlePillClick}
    >
      <span class="afar-status-dot is-afar-pill" aria-hidden="true"></span>
      <span class="afar-hud-pill-lbl">Afar</span>
    </button>

    <div class="afar-hud-expanded" class:is-open={hudExpanded} data-testid="afar-hud-expanded" data-open={hudExpanded ? 'true' : 'false'}>
      {#if isAfarMode}
        {#if onToggleKeyboard}
          <button type="button" class="afar-cap-btn" disabled={busy} aria-label={isEn() ? 'Keyboard' : '软键盘'} data-testid="afar-hud-kb-btn" onclick={() => { armCollapseTimer(); onToggleKeyboard(); }}>
            <UiIcon name="keyboard" size={13} /><span>{isEn() ? 'Keyboard' : '软键盘'}</span>
          </button>
        {/if}
        {#if onSendShortcut}
          <button bind:this={shortcutsBtnEl} type="button" class="afar-cap-btn" class:is-active={shortcutsOpen} aria-expanded={shortcutsOpen} aria-label={isEn() ? 'Keys' : '快捷'} data-testid="afar-hud-shortcuts-btn" onclick={() => togglePopover('shortcuts')}>
            <UiIcon name="terminal" size={13} /><span>{isEn() ? 'Keys' : '快捷'}</span>
          </button>
        {/if}
        <button type="button" class="afar-cap-btn" class:is-audio-on={audioDown} disabled={busy} aria-label={audioDown ? t('静音') : t('声音')} data-testid="afar-hud-audio-toggle" onclick={() => { armCollapseTimer(); onToggleAudio(); }}>
          <svg width="13" height="13" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true" data-icon={audioDown ? 'volume-2' : 'volume-x'}>
            <path d="M11 5L6 9H2v6h4l5 4V5z" />{#if audioDown}<path d="M15.54 8.46a5 5 0 0 1 0 7.07M19.07 4.93a10 10 0 0 1 0 14.14" />{:else}<path d="M22 9l-6 6M16 9l6 6" />{/if}
          </svg>
          <span>{t('声音')}</span>
        </button>
        {#if audioUpAvailable && onToggleMic}
          <button type="button" class="afar-cap-btn" class:is-audio-on={audioUp} disabled={busy} aria-label={isEn() ? (audioUp ? 'Mute Mic' : 'Mic') : (audioUp ? '关闭麦克风' : '麦克风')} data-testid="afar-hud-mic-toggle" onclick={() => { armCollapseTimer(); onToggleMic(); }}>
            <UiIcon name="mic" size={13} /><span>{isEn() ? 'Mic' : '麦克风'}</span>
          </button>
        {/if}
        <button bind:this={displayBtnEl} type="button" class="afar-cap-btn" class:is-active={displayOpen} aria-expanded={displayOpen} aria-label={isEn() ? 'Resolution & FPS' : '分辨率与帧率'} data-testid="afar-hud-display-btn" onclick={() => togglePopover('display')}>
          <UiIcon name="monitor" size={13} /><span>{displayBtnLabel}</span>
        </button>
      {/if}
      <button bind:this={moreBtnEl} type="button" class="afar-cap-btn is-icon" class:is-active={moreOpen} aria-expanded={moreOpen} aria-label={t('更多设置')} data-testid="afar-hud-more-btn" onclick={() => togglePopover('more')}>
        <UiIcon name="more-horizontal" size={14} />
      </button>
      <span class="afar-hud-sep" aria-hidden="true"></span>
      <button type="button" class="afar-cap-btn" disabled={!canTogglePresentation || busy} aria-label={isEn() ? 'Mini' : '小窗'} data-testid="afar-hud-presentation-toggle" onclick={onTogglePresentation}>
        <UiIcon name="minimize" size={13} /><span>{isEn() ? 'Mini' : '小窗'}</span>
      </button>
      {#if showAtomicHandBack && onHandBack}
        <button type="button" class="afar-cap-btn is-active" disabled={busy} aria-label={t('完成并交还')} data-testid="afar-hud-handback-cap" onclick={onHandBack}>
          <UiIcon name="check" size={13} /><span>{t('交还')}</span>
        </button>
      {/if}
      <button type="button" class="afar-cap-btn is-icon" aria-label={t('收起')} data-testid="afar-hud-collapse-btn" onclick={collapseToPill}>
        <UiIcon name="win-minimize" size={13} />
      </button>
      <button type="button" class="afar-cap-btn is-danger" aria-label={t('断开连接')} data-testid="afar-hud-disconnect-btn" onclick={onEmergencyDisconnect}>
        <UiIcon name="power" size={13} /><span>{t('断开')}</span>
      </button>
    </div>

    <div bind:this={displayPopEl} class="afar-hud-more-menu afar-hud-popover" class:is-open={hudExpanded && displayOpen} role="dialog" aria-label={isEn() ? 'Resolution & FPS' : '分辨率与帧率'} data-testid="afar-hud-display-popover" data-open={hudExpanded && displayOpen ? 'true' : 'false'}>
      <div class="afar-pop-section">
        <span class="afar-pop-title">{isEn() ? 'Resolution' : '分辨率'}</span>
        <div class="afar-pop-chips">
          {#each AFAR_RESOLUTION_PRESETS as preset (preset.id)}
            <button type="button" class="afar-pop-chip" class:is-active={activeResPreset.id === preset.id} disabled={busy} data-testid="afar-res-{preset.id}" onclick={() => pickResolution(preset.maxWidth, preset.maxHeight)}>
              {isEn() ? preset.labelEn : preset.labelZh}
            </button>
          {/each}
        </div>
      </div>
      <div class="afar-pop-section">
        <span class="afar-pop-title">{isEn() ? 'Frame Rate' : '帧率'}</span>
        <div class="afar-pop-chips">
          {#each AFAR_FPS_PRESETS as fpsOpt (fpsOpt)}
            <button type="button" class="afar-pop-chip" class:is-active={(activeFps || 60) === fpsOpt} disabled={busy} data-testid="afar-fps-{fpsOpt}" onclick={() => pickFps(fpsOpt)}>
              {fpsOpt} fps
            </button>
          {/each}
        </div>
      </div>
    </div>

    {#if onSendShortcut}
      <div bind:this={shortcutsPopEl} class="afar-hud-more-menu afar-hud-popover" class:is-open={hudExpanded && shortcutsOpen} role="menu" aria-label={isEn() ? 'Shortcuts' : '快捷键'} data-testid="afar-hud-shortcuts-popover" data-open={hudExpanded && shortcutsOpen ? 'true' : 'false'}>
        <div class="afar-pop-chips">
          <button type="button" class="afar-pop-chip" disabled={busy} data-testid="afar-key-esc" onclick={() => onSendShortcut('Escape')}>Esc</button>
          <button type="button" class="afar-pop-chip" disabled={busy} data-testid="afar-key-tab" onclick={() => onSendShortcut(isMacHost ? 'Meta+Tab' : 'Alt+Tab')}>{isMacHost ? '⌘Tab' : 'Alt+Tab'}</button>
          <button type="button" class="afar-pop-chip" disabled={busy} data-testid="afar-key-copy" onclick={() => onSendShortcut(isMacHost ? 'Meta+C' : 'Ctrl+C')}>{isMacHost ? '⌘C' : 'Ctrl+C'}</button>
          <button type="button" class="afar-pop-chip" disabled={busy} data-testid="afar-key-paste" onclick={() => onSendShortcut(isMacHost ? 'Meta+V' : 'Ctrl+V')}>{isMacHost ? '⌘V' : 'Ctrl+V'}</button>
          <button type="button" class="afar-pop-chip" disabled={busy} data-testid="afar-key-release" onclick={() => onSendShortcut('release_all')}>{t('释放卡键')}</button>
        </div>
      </div>
    {/if}

    <div bind:this={moreMenuEl} class="afar-hud-more-menu" class:is-open={hudExpanded && moreOpen} role="menu" aria-label={t('远程桌面设置')} data-testid="afar-hud-more-menu" data-open={hudExpanded && moreOpen ? 'true' : 'false'}>
      {#if isAfarMode && displays.length > 1}
        <label class="afar-menu-field">
          <span>{t('显示器')}</span>
          <select
            class="afar-menu-select"
            aria-label={t('切换显示器')}
            data-testid="afar-hud-display-select"
            value={String(activeDisplayId)}
            disabled={busy}
            onchange={(ev) => {
              const nextId = Number((ev.currentTarget as HTMLSelectElement).value);
              if (Number.isFinite(nextId)) onSelectDisplay(nextId);
            }}
          >
            {#each displays as disp (disp.display_id)}
              <option value={String(disp.display_id)}>{formatDisplayOptionLabel(disp, t('主显示器'))}</option>
            {/each}
          </select>
        </label>
      {/if}
      {#if isAfarMode}
        <button type="button" role="menuitem" class="afar-menu-item" class:is-active={clipboardSync && !vaultClipboardGuarded} disabled={busy || vaultClipboardGuarded} data-testid="afar-hud-clipboard-toggle" onclick={onToggleClipboard}>
          <UiIcon name="copy" size={13} /><span>{t('剪贴板同步')}</span>
        </button>
        <button type="button" role="menuitem" class="afar-menu-item" class:is-active={inputMode === 'view_only'} disabled={busy} data-testid="afar-hud-input-mode" onclick={onToggleInputMode}>
          <UiIcon name={inputMode === 'view_only' ? 'eye' : 'keyboard'} size={13} /><span>{inputMode === 'view_only' ? t('恢复操控') : t('仅观看')}</span>
        </button>
        <button type="button" role="menuitem" class="afar-menu-item" disabled={busy} data-testid="afar-hud-release-keys" onclick={onReleaseAll}>
          <UiIcon name="keyboard" size={13} /><span>{t('释放卡键')}</span>
        </button>
      {/if}
      {#if isCdpMode && onEscalateToAfar}
        <button type="button" role="menuitem" class="afar-menu-item" disabled={!canEscalateToAfar || busy} data-testid="afar-hud-escalate-btn" onclick={onEscalateToAfar}>
          <UiIcon name="monitor" size={13} /><span>{t('切换高清桌面')}</span>
        </button>
      {/if}
      {#if showAtomicHandBack && onHandBack}
        <button type="button" role="menuitem" class="afar-menu-item is-primary" disabled={busy} data-testid="afar-hud-handback-btn" onclick={onHandBack}>
          <UiIcon name="check" size={13} /><span>{t('完成并交还')}</span>
        </button>
      {/if}
      {#if vaultClipboardGuarded}
        <div class="afar-menu-guard" data-testid="afar-hud-vault-guard">
          <UiIcon name="lock" size={12} /><span>{t('保险箱保护中，剪贴板已锁定')}</span>
        </div>
      {/if}
      {#if isDesktopHost && isAfarMode}
        <div class="afar-menu-metrics" data-testid="afar-hud-desktop-hotkey">
          <UiIcon name="keyboard" size={12} /><span>{isEn() ? 'Ctrl+Alt+Shift+Q · Exit fullscreen / Release grab' : 'Ctrl+Alt+Shift+Q · 退出全屏 / 释放捕获'}</span>
        </div>
      {/if}
      <div class="afar-menu-metrics" data-testid="afar-hud-metrics-pill">
        <UiIcon name="gauge" size={12} /><span>{metricsText}</span>
      </div>
    </div>
  </div>
{/if}

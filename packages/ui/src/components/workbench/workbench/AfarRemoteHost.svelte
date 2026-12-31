<script lang="ts">
  import './afar_stage.css';
  import { deriveMobileTakeoverHudVm } from '@botflow/core/viewmodels';
  import { isEn, t } from '../../../lib/i18n/index.svelte';
  import { getHostClockOffsetMs } from '../../../lib/server_clock';
  import { accountStore } from '../../../bindings/account.svelte';
  import { clusterStore } from '../../../bindings/cluster.svelte';
  import { remoteDeskStore, resolveRemotePermBanner } from '../../../bindings/remote_desk.svelte';
  import { isVaultSensitiveUiActive } from '../../../bindings/remote_desk_vault_ops';
  import { routerStore } from '../../../bindings/router.svelte';
  import { secondClock } from '../../../bindings/second_clock.svelte';
  import AfarStageHud from './AfarStageHud.svelte';
  import AfarStateOverlay from './AfarStateOverlay.svelte';
  import { computeAfarViewportRect, resolveAfarOverlayPhase, resolveTargetDisplayResolution } from './afar_stage_helpers';

  let viewportEl = $state<HTMLDivElement | null>(null);
  let cdpImgEl = $state<HTMLImageElement | null>(null);
  let busy = $state(false);
  let cdpInputText = $state('');
  let softKeyboardOpen = $state(false);

  const viewerDeviceId = $derived(remoteDeskStore.viewerDeviceId || clusterStore.status.localDeviceId || 'botflow_viewer');
  const viewerName = $derived(remoteDeskStore.viewerName || accountStore.accountName || 'BotFlow');
  const vaultSensitiveActive = $derived(
    isVaultSensitiveUiActive({ secureStoreTodoId: routerStore.secureStoreTodoId, settingsOpen: routerStore.settingsOpen, settingsTab: routerStore.settingsTab }),
  );
  const needsSecondClock = $derived(remoteDeskStore.state.cuaBorderState === 'paused_human');
  const hud = $derived(
    deriveMobileTakeoverHudVm(remoteDeskStore.state, {
      allowDesktopTakeover: remoteDeskStore.allowDesktopTakeover,
      displays: remoteDeskStore.displays,
      serverNowMs: needsSecondClock ? secondClock.nowMs + getHostClockOffsetMs() : undefined,
    }),
  );
  const hudActive = $derived(hud.active);
  const isAfarMode = $derived(hud.isAfarMode);
  const isFullscreen = $derived(hud.isFullscreen);
  const presentationMode = $derived(remoteDeskStore.state.presentation);
  const overlayPhase = $derived(resolveAfarOverlayPhase(remoteDeskStore.state));
  const isAfarLive = $derived(isAfarMode && overlayPhase === 'none');
  const isConnecting = $derived(hud.isEscalating || !remoteDeskStore.state.afarSessionId);
  const hostDisplayName = $derived(remoteDeskStore.state.hostDeviceName || remoteDeskStore.state.targetDeviceId || t('远程桌面'));
  const modalNativeHost = $derived(isModalNativeRemoteDeskHost());
  const isDesktopHost = $derived(remoteDeskStore.isDesktopHost);
  const permBanner = $derived(resolveRemotePermBanner(remoteDeskStore.hostCaps));
  const suppressModalHtmlStage = $derived(
    modalNativeHost && hud.isAfarMode && overlayPhase !== 'viewer_unavailable' && overlayPhase !== 'error',
  );
  const hasNativeSoftKeyboard = $derived(remoteDeskStore.hasNativeSoftKeyboard);
  const hasNativePushKey = $derived(remoteDeskStore.hasNativePushKey);

  function isModalNativeRemoteDeskHost(): boolean {
    if (typeof window === 'undefined') return false;
    const g = window as unknown as {
      bfHost?: { remoteDeskModalPresentation?: boolean };
      __BF_TABLET_BOOT__?: unknown;
    };
    return Boolean(g.bfHost?.remoteDeskModalPresentation || g.__BF_TABLET_BOOT__);
  }

  $effect(() => { remoteDeskStore.init(); });
  $effect(() => {
    if (typeof document === 'undefined') return;
    const el = document.documentElement;
    // BF-1066: Modal native hosts (iOS/iPadOS AFStreamViewController) present a full-screen
    // native VC above WKWebView and MUST NEVER hide/lock out .bf-app via transparent cutout CSS.
    if (hudActive && isAfarMode && !isModalNativeRemoteDeskHost()) {
      el.dataset.afarNativeVideo = isFullscreen ? 'fullscreen' : 'mini';
      if (isAfarLive) el.dataset.afarNativeLive = '1';
      else delete el.dataset.afarNativeLive;
      if (remoteDeskStore.isOverlayNativeHost) el.dataset.afarOverlayHost = '1';
      else delete el.dataset.afarOverlayHost;
    } else {
      delete el.dataset.afarNativeVideo;
      delete el.dataset.afarNativeLive;
      delete el.dataset.afarOverlayHost;
    }
    return () => {
      delete el.dataset.afarNativeVideo;
      delete el.dataset.afarNativeLive;
      delete el.dataset.afarOverlayHost;
    };
  });
  // BF-1197: Subscribe to 1Hz secondClock ONLY when cuaBorderState==='paused_human' (never track hud object in $effect -> prevents 93% CPU Svelte feedback loop).
  $effect(() => { if (needsSecondClock) return secondClock.subscribe(); });
  $effect(() => {
    if (remoteDeskStore.state.transport !== 'cdp_throttled') return;
    remoteDeskStore.startCdpFramePump();
    return () => { remoteDeskStore.stopCdpFramePump(); };
  });
  $effect(() => { void remoteDeskStore.enforceVaultClipboardGuard(vaultSensitiveActive).catch(() => undefined); });
  $effect(() => {
    if (!isAfarMode || !viewportEl || typeof ResizeObserver === 'undefined') return;
    const el = viewportEl;
    const pres = presentationMode;
    let lastRectKey = '';
    const sync = (): void => {
      const rect = computeAfarViewportRect(el, pres);
      const key = `${pres}:${rect.x},${rect.y},${rect.width},${rect.height}`;
      if (key === lastRectKey) return;
      lastRectKey = key;
      void remoteDeskStore.updateViewportBounds(rect).catch(() => undefined);
    };
    sync();
    const ro = new ResizeObserver(sync);
    ro.observe(el);
    return () => ro.disconnect();
  });
  $effect(() => {
    if (!hudActive || typeof window === 'undefined') return;
    const onKey = (ev: KeyboardEvent): void => {
      if (ev.key !== 'Escape' || ev.isComposing || ev.keyCode === 229) return;
      if (hud.isViewerUnavailable) {
        ev.preventDefault();
        remoteDeskStore.dismissViewerUnavailable();
      } else if (hud.isCdpMode) {
        ev.preventDefault();
        void runEmergencyDisconnect();
      }
    };
    const onBack = (ev: Event): void => {
      const detail = (ev as CustomEvent<{ handled?: boolean; layer?: string }>).detail;
      if (detail?.handled) return;
      if (detail) {
        detail.handled = true;
        detail.layer = 'afar_remote_desk';
      }
      ev.preventDefault();
      if (hud.isFullscreen && hud.canTogglePresentation && !busy) void runAction(togglePresentation);
      else if (hud.isViewerUnavailable) remoteDeskStore.dismissViewerUnavailable();
      else void runEmergencyDisconnect();
    };
    const onNativePresentation = (ev: Event): void => {
      const mode = (ev as CustomEvent<{ presentation?: string }>).detail?.presentation;
      if (mode !== 'mini_centered' && mode !== 'fullscreen') return;
      remoteDeskStore.syncPresentationFromNative(mode);
      if (typeof requestAnimationFrame === 'function') {
        requestAnimationFrame(() => {
          if (viewportEl && remoteDeskStore.state.transport === 'afar_hevc') {
            void remoteDeskStore.updateViewportBounds(computeAfarViewportRect(viewportEl, remoteDeskStore.state.presentation)).catch(() => undefined);
          }
        });
      }
    };
    const onNativeDisplaySet = (ev: Event): void => {
      const d = (ev as CustomEvent<{ maxWidth?: number; maxHeight?: number; fps?: number }>).detail;
      if (!d || typeof d.fps !== 'number' || !Number.isFinite(d.fps) || d.fps <= 0) return;
      const maxWidth = typeof d.maxWidth === 'number' && Number.isFinite(d.maxWidth) && d.maxWidth >= 0 ? d.maxWidth : 0;
      const maxHeight = typeof d.maxHeight === 'number' && Number.isFinite(d.maxHeight) && d.maxHeight >= 0 ? d.maxHeight : 0;
      void runAction(() => applyDisplayProfile({ maxWidth, maxHeight, fps: d.fps! }));
    };
    const onNativeAudioSet = (ev: Event): void => {
      const d = (ev as CustomEvent<{ audioDown?: boolean; audioUp?: boolean }>).detail;
      if (!d) return;
      if (typeof d.audioUp === 'boolean') void runAction(() => remoteDeskStore.setAudioUp(d.audioUp!));
      else if (typeof d.audioDown === 'boolean') void runAction(() => remoteDeskStore.setAudioDown(d.audioDown!));
    };
    const onNativeClosed = (ev: Event): void => {
      const reason = String((ev as CustomEvent<{ reason?: string }>).detail?.reason ?? '').trim().toLowerCase();
      if (!reason || reason === 'user' || reason === 'user_close' || reason === 'user_closed') {
        void runEmergencyDisconnect();
        return;
      }
      void remoteDeskStore.closeServerSessionPreserveBanner(viewerDeviceId, reason).catch(() => undefined);
    };
    window.addEventListener('keydown', onKey, true);
    window.addEventListener('bf:phone-back', onBack);
    window.addEventListener('bf-remote-desk-presentation', onNativePresentation);
    window.addEventListener('bf-remote-desk-display-set', onNativeDisplaySet);
    window.addEventListener('bf-remote-desk-audio-set', onNativeAudioSet);
    window.addEventListener('bf-remote-desk-closed', onNativeClosed);
    return () => {
      window.removeEventListener('keydown', onKey, true);
      window.removeEventListener('bf:phone-back', onBack);
      window.removeEventListener('bf-remote-desk-presentation', onNativePresentation);
      window.removeEventListener('bf-remote-desk-display-set', onNativeDisplaySet);
      window.removeEventListener('bf-remote-desk-audio-set', onNativeAudioSet);
      window.removeEventListener('bf-remote-desk-closed', onNativeClosed);
    };
  });

  async function runAction(fn: () => Promise<void>): Promise<void> {
    if (busy) return;
    busy = true;
    try { await fn(); } catch (err) { void err; } finally { busy = false; }
  }

  // BF-1066: Never gate emergencyDisconnect/Close/Back behind `if (busy) return;`
  async function runEmergencyDisconnect(): Promise<void> {
    try {
      await remoteDeskStore.emergencyDisconnect(viewerDeviceId);
    } catch (err) {
      void err;
    } finally {
      busy = false;
    }
  }

  async function togglePresentation(): Promise<void> {
    if (!hud.canTogglePresentation || isConnecting || !remoteDeskStore.state.afarSessionId) return;
    const next = hud.isFullscreen ? 'mini_centered' : 'fullscreen';
    const targetRect = computeAfarViewportRect(viewportEl, next, { ignoreElementRect: true });
    const res = await remoteDeskStore.switchPresentationMode(next, { rect: targetRect, skipClipboardSync: vaultSensitiveActive });
    if (res.ok && typeof requestAnimationFrame === 'function') {
      requestAnimationFrame(() => {
        if (viewportEl && remoteDeskStore.state.transport === 'afar_hevc') {
          void remoteDeskStore.updateViewportBounds(computeAfarViewportRect(viewportEl, remoteDeskStore.state.presentation)).catch(() => undefined);
        }
      });
    }
  }

  async function selectDisplay(displayId: number): Promise<void> {
    const sid = remoteDeskStore.state.afarSessionId;
    if (!sid) return;
    const target = resolveTargetDisplayResolution(remoteDeskStore.displays, displayId, remoteDeskStore.state.presentation);
    await remoteDeskStore.setDisplay({
      target_device_id: remoteDeskStore.state.targetDeviceId, session_id: sid, display_id: target.displayId,
      max_width: target.maxWidth, max_height: target.maxHeight, fps: target.fps, chroma444: false, no_cursor: false,
      force_idr: true, view_profile: remoteDeskStore.state.viewProfile,
    });
  }

  async function applyDisplayProfile(opts: { maxWidth: number; maxHeight: number; fps: number }): Promise<void> {
    await remoteDeskStore.applyDisplayProfile(opts);
  }

  function toggleSoftKeyboard(): void {
    if (!remoteDeskStore.hasNativeSoftKeyboard) return;
    softKeyboardOpen = !softKeyboardOpen;
    void remoteDeskStore.setNativeSoftKeyboard(softKeyboardOpen);
  }

  function sendNativeShortcut(keys: string): void {
    if (keys === 'release_all') {
      void remoteDeskStore.sendReleaseAll();
      return;
    }
    void remoteDeskStore.pushNativeKey(keys);
  }

  async function escalateOrReconnect(): Promise<void> {
    if (!remoteDeskStore.state.targetDeviceId) return;
    const rect = computeAfarViewportRect(viewportEl, remoteDeskStore.state.presentation);
    await remoteDeskStore.openAfarRemoteDesk({
      targetDeviceId: remoteDeskStore.state.targetDeviceId, hostDeviceName: hostDisplayName, viewerDeviceId, viewerName,
      viewerFormFactor: remoteDeskStore.viewerFormFactor, presentation: remoteDeskStore.state.presentation,
      skipClipboardSync: vaultSensitiveActive, rect,
    });
  }

  async function handleCdpClick(ev: MouseEvent): Promise<void> {
    if (!hud.isCdpMode || busy) return;
    const rect = (cdpImgEl ?? viewportEl)?.getBoundingClientRect();
    const w = rect && rect.width > 0 ? rect.width : 390;
    const h = rect && rect.height > 0 ? rect.height : 640;
    const x = Math.max(0, Math.min(1, (ev.clientX - (rect?.left ?? 0)) / w));
    const y = Math.max(0, Math.min(1, (ev.clientY - (rect?.top ?? 0)) / h));
    await remoteDeskStore.sendBrowserAct('click', { x: Math.round(x * 1000) / 1000, y: Math.round(y * 1000) / 1000 });
  }

  async function handleCdpTextSubmit(ev: SubmitEvent): Promise<void> {
    ev.preventDefault();
    const text = cdpInputText.trim();
    if (!hud.isCdpMode || !text || busy) return;
    cdpInputText = '';
    await remoteDeskStore.sendBrowserAct('fill', { text });
  }
</script>

{#if hud.active && suppressModalHtmlStage}
  {#if permBanner?.visible}
    <div class="afar-perm-toast" role="alert" data-testid="afar-perm-banner">
      <span>{isEn() ? permBanner.textEn : permBanner.textZh}</span>
      {#if permBanner.permission}
        <button type="button" class="afar-stage-btn is-primary" disabled={busy} data-testid="afar-perm-request-btn" onclick={() => void runAction(() => remoteDeskStore.requestHostPermissions(permBanner.permission))}>
          {isEn() ? 'Request Permission' : '去授权'}
        </button>
      {/if}
    </div>
  {/if}
{:else if hud.active}
  <div
    class="afar-stage-backdrop"
    class:is-fullscreen={hud.isFullscreen}
    class:is-mini={hud.isMiniCentered}
    class:is-afar-live={isAfarLive}
    data-testid="afar-remote-host"
    data-presentation={hud.presentation}
    data-view-profile={hud.viewProfile}
    data-transport={remoteDeskStore.state.transport}
    data-session-id={remoteDeskStore.state.afarSessionId ?? ''}
    data-afar-connecting={isConnecting ? 'true' : 'false'}
  >
    <div class="afar-stage-frame" data-overlay-phase={overlayPhase} data-afar-live={isAfarLive ? 'true' : 'false'}>
      <AfarStageHud
        hostName={hostDisplayName}
        presentation={hud.presentation}
        isAfarMode={hud.isAfarMode}
        isCdpMode={hud.isCdpMode}
        {isDesktopHost}
        isMacHost={Boolean(remoteDeskStore.hostCaps?.isMacHost)}
        connecting={isConnecting}
        canTogglePresentation={hud.canTogglePresentation && !isConnecting}
        canEscalateToAfar={hud.canEscalateToAfar}
        showAtomicHandBack={hud.showAtomicHandBack}
        displays={remoteDeskStore.displays}
        activeDisplayId={remoteDeskStore.activeDisplayId || hud.primaryDisplayId}
        activeMaxWidth={remoteDeskStore.activeMaxWidth}
        activeMaxHeight={remoteDeskStore.activeMaxHeight}
        activeFps={remoteDeskStore.activeFps}
        inputMode={hud.inputMode}
        audioDown={remoteDeskStore.audioDown}
        audioUp={remoteDeskStore.audioUp}
        audioUpAvailable={Boolean(remoteDeskStore.hostCaps?.audioUpAvailable)}
        clipboardSync={hud.clipboardSync}
        vaultClipboardGuarded={vaultSensitiveActive || remoteDeskStore.vaultClipboardGuarded}
        metrics={remoteDeskStore.state.metrics}
        {busy}
        onTogglePresentation={() => void runAction(togglePresentation)}
        onSelectDisplay={(id) => void runAction(() => selectDisplay(id))}
        onApplyDisplayProfile={(opts) => void runAction(() => applyDisplayProfile(opts))}
        onToggleKeyboard={hasNativeSoftKeyboard ? toggleSoftKeyboard : undefined}
        onSendShortcut={hasNativePushKey ? sendNativeShortcut : undefined}
        onToggleAudio={() => void runAction(() => remoteDeskStore.setAudioDown(!remoteDeskStore.audioDown))}
        onToggleMic={() => void runAction(() => remoteDeskStore.setAudioUp(!remoteDeskStore.audioUp))}
        onToggleClipboard={() => void runAction(async () => { if (!vaultSensitiveActive) await remoteDeskStore.setClipboardSync(!hud.clipboardSync, { vaultSensitiveActive }); })}
        onToggleInputMode={() => void runAction(() => remoteDeskStore.setInputPolicy(hud.inputMode === 'view_only' ? 'human_exclusive' : 'view_only', { audioDown: remoteDeskStore.audioDown, audioUp: remoteDeskStore.audioUp, releaseModifiers: hud.inputMode !== 'view_only' }))}
        onReleaseAll={() => void remoteDeskStore.sendReleaseAll()}
        onEscalateToAfar={() => void runAction(escalateOrReconnect)}
        onEmergencyDisconnect={() => void runEmergencyDisconnect()}
        onHandBack={() => void runAction(() => remoteDeskStore.handBackTakeover(viewerDeviceId))}
      />

      {#if permBanner?.visible}
        <div class="afar-stage-banner is-danger" role="alert" data-testid="afar-perm-banner">
          <span>{isEn() ? permBanner.textEn : permBanner.textZh}</span>
          {#if permBanner.permission}
            <button type="button" class="afar-stage-btn is-primary" disabled={busy} data-testid="afar-perm-request-btn" onclick={() => void runAction(() => remoteDeskStore.requestHostPermissions(permBanner.permission))}>
              {isEn() ? 'Request Permission' : '去授权'}
            </button>
          {/if}
        </div>
      {/if}

      {#if hud.banner.visible && overlayPhase === 'none'}
        <div class="afar-stage-banner" class:is-danger={hud.banner.tone === 'danger'} role="status" data-testid="afar-stage-banner">
          <span>{isEn() ? hud.banner.textEn : hud.banner.textZh}</span>
        </div>
      {/if}

      <div class="afar-stage-viewport" class:is-cdp={hud.isCdpMode} bind:this={viewportEl} data-testid="afar-stage-viewport">
        {#if hud.isCdpMode}
          <button type="button" class="afar-stage-cdp-surface" aria-label={hostDisplayName} data-testid="afar-cdp-surface" onclick={(ev) => void handleCdpClick(ev)}>
            {#if remoteDeskStore.state.cdpFrameDataUrl}
              <img bind:this={cdpImgEl} class="afar-stage-cdp-img" src={remoteDeskStore.state.cdpFrameDataUrl} alt={hostDisplayName} />
            {/if}
          </button>
        {/if}

        {#if overlayPhase !== 'none'}
          <AfarStateOverlay
            phase={overlayPhase}
            hostName={hostDisplayName}
            errorCode={remoteDeskStore.state.errorCode}
            canReconnect={hud.banner.canReconnect}
            {busy}
            onReconnect={() => void runAction(escalateOrReconnect)}
            onClose={() => void runEmergencyDisconnect()}
          />
        {/if}
      </div>

      {#if hud.isCdpMode}
        <form class="afar-stage-cdp-bar" onsubmit={(ev) => void handleCdpTextSubmit(ev)}>
          <input type="text" class="afar-stage-cdp-input" bind:value={cdpInputText} placeholder={t('输入内容发送到宿主机聚焦输入框…')} data-testid="afar-cdp-text-input" />
          <button type="submit" class="afar-stage-btn is-primary" disabled={!cdpInputText.trim() || busy} data-testid="afar-cdp-text-send">{t('发送')}</button>
        </form>
      {/if}
    </div>
  </div>
{/if}

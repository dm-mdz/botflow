<script lang="ts">
  import { isEn } from '../../lib/i18n/index.svelte';
  import {
    getCoreEndpoints,
    isControlOnlyHost,
    readHostPlatformSnapshot,
    readWindowBfHost,
  } from '../../app/host_platform_adapter';
  import { clusterStore } from '../../bindings/cluster.svelte';
  import { connStore } from '../../bindings/conn.svelte';
  import { controlPrimaryRedirector } from '../../bindings/control_primary_redirector.svelte';
  import { routerStore } from '../../bindings/router.svelte';
  import { secondClock } from '../../bindings/second_clock.svelte';
  import UiIcon from './UiIcon.svelte';

  interface Props {
    forceVisible?: boolean;
    inFlow?: boolean;
    failoverWindowSec?: number;
    onInspectDevices?: () => void;
    onOpenPairGuide?: () => void;
  }

  let {
    forceVisible = false,
    inFlow = false,
    failoverWindowSec = 15,
    onInspectDevices,
    onOpenPairGuide,
  }: Props = $props();

  const initialConnectedTransitions = connStore.connectedTransitions;
  const controlOnly = $derived(isControlOnlyHost() || readHostPlatformSnapshot().isControlOnly);
  const hasAuthToken = $derived.by(() => {
    void connStore.credentialsRevision;
    void connStore.status;
    void routerStore.pairGuideOpen;
    return Boolean(getCoreEndpoints().authToken);
  });
  const hasLivePrimaryConnection = $derived.by(() => {
    void connStore.credentialsRevision;
    if (connStore.status !== 'connected') return false;
    const rawHost = readWindowBfHost();
    const hasConfiguredApi =
      typeof rawHost?.apiBaseUrl === 'string' && rawHost.apiBaseUrl.trim().length > 0;
    return (
      connStore.connectedTransitions > initialConnectedTransitions ||
      connStore.rttMs > 0 ||
      hasConfiguredApi
    );
  });
  const isUnpaired = $derived(controlOnly && !hasAuthToken && !hasLivePrimaryConnection);
  const isDisconnected = $derived(
    connStore.status !== 'connected' ||
      connStore.coreState === 'restarting' ||
      connStore.coreState === 'tripped',
  );
  const showUnreachable = $derived(
    forceVisible ||
      (controlOnly && hasAuthToken && (isDisconnected || controlPrimaryRedirector.redirecting)),
  );
  const showUnpaired = $derived(!forceVisible && isUnpaired && !routerStore.pairGuideOpen);

  const windowSec = $derived(Math.max(1, Math.round(failoverWindowSec)));
  const countdownSec = $derived.by(() => {
    const tick = Math.floor(secondClock.nowMs / 1000);
    return windowSec - (tick % windowSec);
  });

  $effect(() => {
    if (!showUnreachable) return;
    return secondClock.subscribe();
  });

  const primaryName = $derived(
    clusterStore.status.primaryDeviceName || (isEn() ? 'Primary PC' : '主控电脑'),
  );

  function isPortraitShellMode(): boolean {
    if (typeof document === 'undefined') return false;
    return document.querySelector('.bf-app')?.getAttribute('data-shell-mode') === 'phone_portrait';
  }

  function handleInspectDevices(): void {
    if (isPortraitShellMode()) {
      if (routerStore.activePane === 'chat') {
        routerStore.convId = 0;
        routerStore.activePane = 'home';
      }
      const navBtn = document.querySelector<HTMLButtonElement>('[data-testid="phone-nav-devices"]');
      if (navBtn) {
        navBtn.click();
      } else if (typeof window !== 'undefined') {
        window.dispatchEvent(new CustomEvent('botflow:portrait-select-tab', { detail: { tab: 'devices' } }));
      }
      return;
    }
    if (onInspectDevices) {
      onInspectDevices();
      return;
    }
    routerStore.openSettings('storage');
  }

  function handleOpenPair(): void {
    if (onOpenPairGuide) {
      onOpenPairGuide();
      return;
    }
    routerStore.openPairGuide();
  }
</script>

{#if showUnpaired}
  <div class="bf-pub bf-pub-unpaired" class:is-in-flow={inFlow} role="status" data-testid="unpaired-recovery-banner">
    <span class="bf-pub-ico" aria-hidden="true">
      <UiIcon name="wifi" size={14} />
    </span>
    <span class="bf-pub-msg">
      {isEn()
        ? 'Control-only client is not paired with a primary computer yet.'
        : '尚未与主电脑完成配对，扫码配对后即可恢复全部工作区。'}
    </span>
    <div class="bf-pub-acts">
      <button
        type="button"
        class="bf-pub-btn is-primary"
        data-testid="unpaired-recovery-pair-btn"
        onclick={handleOpenPair}
      >
        {isEn() ? 'Pair Now' : '立即扫码配对'}
      </button>
    </div>
  </div>
{:else if showUnreachable}
  <div class="bf-pub" class:is-in-flow={inFlow} role="status" aria-live="polite" data-testid="primary-unreachable-banner">
    <span class="bf-pub-ico" aria-hidden="true">
      <UiIcon name="wifi" size={14} />
    </span>
    <div class="bf-pub-text">
      <span class="bf-pub-msg">
        {#if controlPrimaryRedirector.redirecting}
          {isEn()
            ? `Switching back to ${primaryName}...`
            : `正在切换至主控设备「${primaryName}」…`}
        {:else}
          {isEn()
            ? `${primaryName} unreachable (attempt ${Math.max(1, connStore.reconnectCount)})`
            : `主控设备「${primaryName}」暂时不可达（第 ${Math.max(1, connStore.reconnectCount)} 次重连）`}
        {/if}
      </span>
      <span class="bf-pub-cd" data-testid="primary-banner-countdown">
        {isEn() ? `Failover check in ${countdownSec}s` : `${countdownSec}s 后探测切换`}
      </span>
    </div>
    <div class="bf-pub-acts">
      <button
        type="button"
        class="bf-pub-btn"
        data-testid="primary-banner-reconnect-btn"
        onclick={() => connStore.reconnectNow()}
      >
        {isEn() ? 'Reconnect' : '立即重连'}
      </button>
      <button
        type="button"
        class="bf-pub-btn"
        data-testid="primary-banner-inspect-devices-btn"
        onclick={handleInspectDevices}
      >
        {isEn() ? 'Inspect Devices' : '检查设备'}
      </button>
      <button
        type="button"
        class="bf-pub-btn is-primary"
        data-testid="primary-banner-pair-btn"
        onclick={handleOpenPair}
      >
        {isEn() ? 'Re-pair' : '重新配对'}
      </button>
    </div>
  </div>
{/if}

<style>
  .bf-pub {
    position: fixed;
    top: calc(56px + max(env(safe-area-inset-top, 0px), var(--bf-safe-top, 0px)));
    left: max(12px, var(--bf-safe-left, 0px));
    right: max(12px, var(--bf-safe-right, 0px));
    z-index: var(--z-sticky);
    display: flex;
    align-items: center;
    gap: var(--space-2);
    flex-wrap: wrap;
    padding: 8px 12px;
    border-radius: var(--radius-md);
    background: color-mix(in srgb, var(--color-warning) 14%, var(--color-surface-card));
    border: 1px solid var(--color-warning);
    box-shadow: var(--shadow-float);
    color: var(--color-text-primary);
    font-size: 0.78rem;
  }
  .bf-pub.is-in-flow {
    position: relative;
    top: auto;
    left: auto;
    right: auto;
    z-index: var(--z-base);
    flex-shrink: 0;
    margin: 2px 12px 6px;
    box-shadow: var(--shadow-card);
  }
  .bf-pub.is-in-flow:first-child {
    margin-top: calc(6px + max(env(safe-area-inset-top, 0px), var(--bf-safe-top, 0px)));
  }
  .bf-pub-unpaired {
    background: var(--color-surface-card);
    border-color: var(--color-border-strong);
  }
  .bf-pub-ico {
    display: inline-flex;
    color: var(--color-warning);
    flex-shrink: 0;
  }
  .bf-pub-unpaired .bf-pub-ico {
    color: var(--color-accent);
  }
  .bf-pub-text {
    display: inline-flex;
    align-items: center;
    gap: 8px;
    flex: 1 1 auto;
    min-width: 0;
    flex-wrap: wrap;
  }
  .bf-pub-msg {
    font-weight: 500;
  }
  .bf-pub-cd {
    padding: 1px 7px;
    border-radius: var(--radius-pill);
    background: var(--color-surface-card);
    border: 1px solid var(--color-border-subtle);
    color: var(--color-text-secondary);
    font-family: var(--font-mono);
    font-size: 0.7rem;
  }
  .bf-pub-acts {
    display: inline-flex;
    align-items: center;
    gap: 6px;
    margin-left: auto;
  }
  .bf-pub-btn {
    padding: 3px 9px;
    border-radius: var(--radius-sm);
    border: 1px solid var(--color-border-strong);
    background: var(--color-surface-card);
    color: var(--color-text-primary);
    font-size: 0.74rem;
    cursor: pointer;
  }
  .bf-pub-btn.is-primary {
    border-color: var(--color-accent);
    background: var(--color-accent);
    color: var(--color-text-inverse);
    font-weight: 600;
  }
</style>

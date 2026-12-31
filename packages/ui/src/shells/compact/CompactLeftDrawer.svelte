<script lang="ts">
  import './compact_drawer.css';
  import uiPkg from '../../../package.json';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { getCoreEndpoints, getHostPlatform, hostBridge, isControlOnlyHost } from '../../app/host_platform_adapter';
  import { accountStore } from '../../bindings/account.svelte';
  import { clusterStore } from '../../bindings/cluster.svelte';
  import { connStore } from '../../bindings/conn.svelte';
  import { pluginsStore } from '../../bindings/plugins.svelte';
  import { prefsStore, type ThemeMode } from '../../bindings/prefs.svelte';
  import { routerStore } from '../../bindings/router.svelte';
  import { tasksStore } from '../../bindings/tasks.svelte';
  import { voiceAsrConfigStore } from '../../bindings/voice_asr_config.svelte';
  import { probeNativeAsr } from '../../bindings/actions/voice_native_asr';
  import { AccountAvatar, createQuotaPanelController, QuotaChannelCard, QuotaHostSwitcher, UiIcon } from '../../components/common';
  import { resolvePluginIcon } from '../../components/settings';
  import type { PhoneSubpageId } from './compact_types';

  interface Props {
    open: boolean;
    initialQuotaExpanded?: boolean;
    onClose: () => void;
    onOpenSubpage: (page: PhoneSubpageId) => void;
    onOpenPair?: () => void;
  }

  let { open, initialQuotaExpanded = false, onClose, onOpenSubpage }: Props = $props();

  let prevOpen = false;
  let openEpochSeq = 0;
  const openEpoch = $derived.by(() => {
    if (!open) {
      prevOpen = false;
      return 0;
    }
    if (!prevOpen) {
      prevOpen = true;
      openEpochSeq += 1;
    }
    return openEpochSeq;
  });
  let keepMounted = $state(false);
  let closeTimer: ReturnType<typeof setTimeout> | null = null;
  const retracting = $derived(!open && keepMounted);

  function clearCloseTimer(): void {
    if (closeTimer === null) return;
    clearTimeout(closeTimer);
    closeTimer = null;
  }

  function finishClose(): void {
    clearCloseTimer();
    if (!open) keepMounted = false;
  }

  $effect(() => {
    void openEpoch;
    if (open) {
      clearCloseTimer();
      let cancelled = false;
      queueMicrotask(() => {
        if (!cancelled) keepMounted = true;
      });
      return () => {
        cancelled = true;
      };
    }
    if (!keepMounted) return;
    clearCloseTimer();
    closeTimer = setTimeout(finishClose, 240);
    return clearCloseTimer;
  });
  let nativeAsrSupported = $state(false);
  $effect(() => {
    if (!open) return;
    let alive = true;
    void probeNativeAsr().then((res) => {
      if (alive) nativeAsrSupported = res.supported;
    });
    return () => { alive = false; };
  });
  let manualQuotaState = $state<{ epoch: number; expanded: boolean } | null>(null);

  const quotaExpanded = $derived(
    openEpoch > 0 && manualQuotaState?.epoch === openEpoch
      ? manualQuotaState.expanded
      : open && initialQuotaExpanded,
  );

  // BF-917: 100% single-source quota controller shared verbatim with Wide QuotaPopover
  const quota = createQuotaPanelController({ isOpen: () => open && quotaExpanded });

  const hostEndpointLabel = $derived.by(() => {
    const raw = getCoreEndpoints().apiBaseUrl;
    try {
      return raw ? new URL(raw).hostname : clusterStore.status.primaryDeviceName || '127.0.0.1';
    } catch {
      return clusterStore.status.primaryDeviceName || '127.0.0.1';
    }
  });
  const scheduleCount = $derived(tasksStore.schedules.length);
  const enabledPlugins = $derived(pluginsStore.enabledPlugins);
  const savedAccountCount = $derived(Math.max(accountStore.mobileVaultAccounts.length, accountStore.accounts.length, accountStore.accountCount));
  const showSelfUpdater = $derived(!isControlOnlyHost() && !['ios', 'ipad', 'android', 'android_tablet', 'harmonyos'].includes(getHostPlatform()));

  function setTheme(mode: ThemeMode): void {
    prefsStore.setThemeMode(mode);
    void hostBridge.triggerHaptic?.('selection')?.catch(() => undefined);
  }

  function openAccountModal(): void {
    onClose();
    routerStore.accountLoginOpen = true;
  }

  const SWIPE_CLOSE_THRESHOLD_PX = 64;
  let dragX = $state(0);
  let dragging = $state(false);
  let swipe: { sx: number; sy: number; dx: number; dy: number; lock: '' | 'h' | 'v' } | null = null;

  function resetSwipe(): void {
    dragX = 0;
    dragging = false;
    swipe = null;
  }

  function handleDrawerTouchStart(ev: TouchEvent): void {
    if (!open || ev.touches.length !== 1) return;
    swipe = { sx: ev.touches[0].clientX, sy: ev.touches[0].clientY, dx: 0, dy: 0, lock: '' };
    dragging = false;
    dragX = 0;
  }

  function handleDrawerTouchMove(ev: TouchEvent): void {
    if (!open || !swipe || ev.touches.length !== 1) return;
    swipe.dx = ev.touches[0].clientX - swipe.sx;
    swipe.dy = ev.touches[0].clientY - swipe.sy;
    if (!swipe.lock && (Math.abs(swipe.dx) > 8 || Math.abs(swipe.dy) > 8)) {
      swipe.lock = swipe.dx < 0 && Math.abs(swipe.dx) > Math.abs(swipe.dy) * 1.2 ? 'h' : 'v';
      dragging = swipe.lock === 'h';
    }
    if (swipe.lock !== 'h') return;
    dragX = Math.min(0, Math.max(-320, swipe.dx));
    if (ev.cancelable) ev.preventDefault();
  }

  function handleDrawerTouchEnd(): void {
    const s = swipe;
    const shouldClose = Boolean(s && s.lock === 'h' && s.dx < -SWIPE_CLOSE_THRESHOLD_PX && Math.abs(s.dx) > Math.abs(s.dy) * 1.2);
    resetSwipe();
    if (!shouldClose) return;
    void hostBridge.triggerHaptic?.('light')?.catch(() => undefined);
    onClose();
  }

  $effect(() => {
    if (!open) resetSwipe();
  });

  function openPage(page: PhoneSubpageId): void {
    onClose();
    onOpenSubpage(page);
  }
</script>

{#if open || keepMounted}
  <div class="ph-scrim" class:is-closing={retracting} role="presentation" aria-hidden={retracting ? 'true' : undefined} data-testid={open ? 'phone-drawer-scrim' : undefined} onclick={(ev) => {
    if (!open) return;
    ev.stopPropagation();
    onClose();
  }}></div>

  <div class="ph-drawer" class:is-closing={retracting} style:transform={dragX < 0 ? `translateX(${Math.round(dragX)}px)` : undefined} style:transition={dragging ? 'none' : undefined} role="dialog" aria-modal={open ? 'true' : undefined} aria-hidden={retracting ? 'true' : undefined} aria-label={t('侧边菜单')} tabindex="-1" data-drag-x={dragX < 0 ? Math.round(dragX) : undefined} data-testid={open ? 'phone-left-drawer' : undefined} ontouchstart={handleDrawerTouchStart} ontouchmove={handleDrawerTouchMove} ontouchend={handleDrawerTouchEnd} ontouchcancel={resetSwipe} onanimationend={(ev) => {
    if (retracting && ev.target === ev.currentTarget) finishClose();
  }}>
    <div class="ph-drawer-scroll">
      <button type="button" class="ph-drawer-account" data-testid="phone-drawer-account-btn" onclick={openAccountModal}>
        <AccountAvatar size={42} showOnlineDot={false} />
        <div class="ph-drawer-acct-meta">
          <span class="ph-drawer-acct-name">{accountStore.accountName || t('未登录')}</span>
          <span class="ph-drawer-acct-sub">
            {connStore.status === 'connected' ? t('已连接') : t('离线')} · {hostEndpointLabel}{#if savedAccountCount > 1} · {savedAccountCount} {t('账号')}{/if}
          </span>
        </div>
        <UiIcon name="chevron-right" size={16} />
      </button>

      <section class="ph-card ph-quota-card" data-testid="phone-drawer-quota-card">
        <div class="ph-quota-head-row">
          <button
            type="button"
            class="ph-quota-toggle"
            aria-expanded={quotaExpanded}
            data-testid="phone-drawer-quota-toggle"
            onclick={() => (manualQuotaState = { epoch: openEpoch, expanded: !quotaExpanded })}
          >
            <UiIcon name="pie-chart" size={17} />
            <div class="ph-quota-title-col">
              <span class="ph-quota-title">{t('账号额度')}</span>
              <span class="ph-quota-sub">
                {quota.totalQuotaWindows > 0
                  ? t('{count} 个配额窗口', { count: quota.totalQuotaWindows })
                  : t('查看主控账号配额')}
              </span>
            </div>
          </button>
          <button
            type="button"
            class="ph-quota-ico-btn"
            class:is-spinning={quota.refreshing}
            data-testid="phone-drawer-quota-refresh"
            aria-label={t('刷新额度')}
            aria-busy={quota.refreshing ? 'true' : 'false'}
            disabled={quota.refreshing || (quota.isNodeOffline && connStore.status !== 'connected')}
            onclick={() => void quota.refreshQuotas(true)}
          >
            <UiIcon name="refresh" size={15} />
          </button>
          <button
            type="button"
            class="ph-quota-ico-btn ph-quota-chev"
            class:is-open={quotaExpanded}
            aria-label={quotaExpanded ? t('收起额度') : t('展开额度')}
            onclick={() => (manualQuotaState = { epoch: openEpoch, expanded: !quotaExpanded })}
          >
            <UiIcon name="chevron-down" size={15} />
          </button>
        </div>

        {#if quota.refreshFeedback}
          <div class="ph-quota-feedback" class:is-warn={quota.refreshFeedback.kind === 'throttled' || quota.refreshFeedback.kind === 'offline'} class:is-ok={quota.refreshFeedback.kind === 'refreshed'} role="status" aria-live="polite" data-testid="phone-drawer-quota-feedback" data-feedback-kind={quota.refreshFeedback.kind}>{quota.refreshFeedback.text}</div>
        {/if}

        {#if quotaExpanded}
          <div class="ph-quota-body" data-testid="phone-drawer-quota-expanded">
            <QuotaHostSwitcher desktopNodes={quota.desktopNodes} selectedNode={quota.selectedNode} activeDeviceId={quota.activeDeviceId} showHostSwitcher={quota.showHostSwitcher} localHostPill={quota.localHostPill} hostMenuOpen={quota.hostMenuOpen} onToggleMenu={quota.toggleHostMenu} onSelectHost={quota.selectHost} />

            {#if quota.isTargetOffline}
              <div class="bf-qp-offline-banner" role="status" data-testid="quota-host-offline-banner">
                {quota.visibleEntries.length > 0
                  ? (isEn() ? 'Host offline · showing last cached snapshot' : '主机已离线 · 显示上次缓存快照')
                  : (isEn() ? 'Target host offline, live quota unavailable' : '目标主机离线，暂无法获取实时额度')}
              </div>
            {/if}

            {#if quota.visibleEntries.length === 0}
              <p class="ph-quota-empty">{t('暂无配额快照，点击右上角刷新探测')}</p>
            {:else}
              <div class="bf-qp-list">
                {#each quota.visibleEntries as entry (entry.prov.id)}
                  <QuotaChannelCard prov={entry.prov} vendorQuota={entry.vendorQuota} usage={entry.usage} probing={entry.probing} failed={entry.failed} budgetLimitUsd={quota.budgetLimitUsd} controlOnly={quota.controlOnly} />
                {/each}
              </div>
            {/if}
          </div>
        {/if}
      </section>

      <div class="ph-drawer-group-lbl" data-testid="phone-drawer-group-toolbar">{t('工具栏')}</div>
      <div class="ph-card ph-drawer-list" data-testid="phone-drawer-section-toolbar">
        <button type="button" class="ph-drawer-item" data-testid="phone-drawer-nav-schedules" onclick={() => openPage('schedules')}>
          <UiIcon name="clock" size={17} />
          <div class="ph-drawer-item-meta">
            <span>{scheduleCount > 0 ? t('定时任务 ({count})', { count: scheduleCount }) : t('定时任务')}</span>
          </div>
          <UiIcon name="chevron-right" size={15} />
        </button>
        <button type="button" class="ph-drawer-item" data-testid="phone-drawer-nav-plugins" onclick={() => openPage('plugins')}>
          <UiIcon name="layers" size={17} />
          <div class="ph-drawer-item-meta"><span>{t('工具与插件')}</span></div>
          <UiIcon name="chevron-right" size={15} />
        </button>
        <button type="button" class="ph-drawer-item" data-testid="phone-drawer-nav-usage" onclick={() => openPage('usage')}>
          <UiIcon name="bar-chart" size={17} />
          <div class="ph-drawer-item-meta"><span>{t('用量统计')}</span></div>
          <UiIcon name="chevron-right" size={15} />
        </button>
        {#each enabledPlugins as pl (pl.id)}
          {@const iconName = resolvePluginIcon(pl.icon?.trim() ? pl.icon : pl.id)}
          <button
            type="button"
            class="ph-drawer-item"
            data-testid="phone-drawer-nav-plugin-{pl.id}"
            onclick={() => openPage(`plugin:${pl.id}`)}
          >
            {#if iconName === 'dao'}
              <span class="ph-drawer-plugin-wm" aria-hidden="true">dao</span>
            {:else}
              <UiIcon name={iconName} size={17} />
            {/if}
            <div class="ph-drawer-item-meta"><span>{t(pl.name)}</span></div>
            <UiIcon name="chevron-right" size={15} />
          </button>
        {/each}
      </div>

      <div class="ph-drawer-group-lbl" data-testid="phone-drawer-group-settings">{t('设置')}</div>
      <div class="ph-card ph-drawer-list" data-testid="phone-drawer-section-settings">
        <button type="button" class="ph-drawer-item" data-testid="phone-drawer-nav-prefs" onclick={() => openPage('prefs')}>
          <UiIcon name="sliders" size={17} />
          <div class="ph-drawer-item-meta">
            <span>{t('通用')}</span>
            <small>{t('语音输入 (ASR)')} · {nativeAsrSupported && prefsStore.voiceNativeAsrEnabled ? t('系统原生已开启') : voiceAsrConfigStore.enabled ? t('已开启') : t('未开启')}</small>
          </div>
          <UiIcon name="chevron-right" size={15} />
        </button>
        <button type="button" class="ph-drawer-item" data-testid="phone-drawer-nav-permissions" onclick={() => openPage('permissions')}>
          <UiIcon name="bot" size={17} />
          <div class="ph-drawer-item-meta"><span>{t('模型与权限')}</span></div>
          <UiIcon name="chevron-right" size={15} />
        </button>
        <button type="button" class="ph-drawer-item" data-testid="phone-drawer-nav-security" onclick={() => openPage('security')}>
          <UiIcon name="shield" size={17} />
          <div class="ph-drawer-item-meta"><span>{t('安全')}</span></div>
          <UiIcon name="chevron-right" size={15} />
        </button>
        <button type="button" class="ph-drawer-item" data-testid="phone-drawer-nav-vault" onclick={() => openPage('vault')}>
          <UiIcon name="lock" size={17} />
          <div class="ph-drawer-item-meta"><span>{t('密码保险箱')}</span></div>
          <UiIcon name="chevron-right" size={15} />
        </button>
        <button type="button" class="ph-drawer-item" data-testid="phone-drawer-nav-storage" onclick={() => openPage('storage')}>
          <UiIcon name="database" size={17} />
          <div class="ph-drawer-item-meta"><span>{t('数据与备份')}</span></div>
          <UiIcon name="chevron-right" size={15} />
        </button>
      </div>

      <div class="ph-card ph-drawer-ver" data-testid="phone-drawer-version-card">
        <div class="ph-drawer-item-meta"><span>BotFlow v{uiPkg.version || '3.1.0'}</span>{#if showSelfUpdater}<small>{t('GitHub Releases 开源更新通道')}</small>{/if}</div>
        {#if showSelfUpdater}
          <button type="button" class="ph-circle-btn ph-ver-btn" aria-label={t('检查更新')} onclick={() => openPage('prefs')}>
            <UiIcon name="refresh" size={15} />
          </button>
        {/if}
      </div>
    </div>

    <div class="ph-drawer-footer">
      <div class="ph-theme-pill" role="radiogroup" aria-label={t('主题切换')} data-testid="phone-drawer-theme-pill">
        <button type="button" class="ph-theme-opt" class:is-active={prefsStore.themeMode === 'light'} onclick={() => setTheme('light')}>
          <UiIcon name="sun" size={14} /><span>{t('浅色')}</span>
        </button>
        <button type="button" class="ph-theme-opt" class:is-active={prefsStore.themeMode === 'dark'} onclick={() => setTheme('dark')}>
          <UiIcon name="moon" size={14} /><span>{t('深色')}</span>
        </button>
        <button type="button" class="ph-theme-opt" class:is-active={prefsStore.themeMode === 'system'} onclick={() => setTheme('system')}>
          <UiIcon name="sparkles" size={14} /><span>{t('自动')}</span>
        </button>
      </div>
    </div>
  </div>
{/if}

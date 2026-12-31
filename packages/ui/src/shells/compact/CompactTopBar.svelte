<script lang="ts">
  import { t } from '../../lib/i18n/index.svelte';
  import { connStore } from '../../bindings/conn.svelte';
  import { UiIcon } from '../../components/common';

  interface Props {
    title: string;
    subtitle?: string;
    showBack?: boolean;
    unreadDrawerDot?: boolean;
    pendingBellCount?: number;
    suppressConnBanner?: boolean;
    onOpenDrawer: () => void;
    onBack?: () => void;
    onTapBell?: () => void;
    onTapRightAction?: () => void;
  }

  let {
    title,
    subtitle,
    showBack = false,
    unreadDrawerDot = false,
    pendingBellCount = 0,
    suppressConnBanner = false,
    onOpenDrawer,
    onBack,
    onTapBell,
    onTapRightAction,
  }: Props = $props();

  const isConnected = $derived(connStore.status === 'connected');
  const isReconnecting = $derived(connStore.status === 'reconnecting');
</script>

<header class="ph-topbar" data-testid="phone-topbar">
  {#if showBack}
    <button
      type="button"
      class="ph-circle-btn"
      aria-label={t('返回')}
      data-testid="phone-topbar-back"
      onclick={() => onBack?.()}
    >
      <UiIcon name="chevron-left" size={18} />
    </button>
    <div class="ph-topbar-center">
      <span class="ph-topbar-title">{title}</span>
      {#if subtitle}
        <span class="ph-topbar-sub">{subtitle}</span>
      {/if}
    </div>
    <div class="ph-topbar-actions">
      {#if onTapRightAction}
        <button
          type="button"
          class="ph-circle-btn"
          aria-label={t('更多操作')}
          data-testid="phone-topbar-right-action"
          onclick={onTapRightAction}
        >
          <UiIcon name="plus" size={18} />
        </button>
      {:else}
        <span class="ph-topbar-spacer" aria-hidden="true"></span>
      {/if}
    </div>
  {:else}
    <div class="ph-topbar-lead" data-testid="phone-topbar-lead">
      <button
        type="button"
        class="ph-circle-btn"
        aria-label={t('打开侧边菜单')}
        data-testid="phone-drawer-open-btn"
        onclick={onOpenDrawer}
      >
        <UiIcon name="menu" size={17} />
        {#if unreadDrawerDot}
          <span class="ph-badge-dot" aria-hidden="true"></span>
        {/if}
      </button>
      <span class="ph-topbar-page-title" data-testid="phone-topbar-title">{title}</span>
    </div>

    <div class="ph-topbar-actions">
      {#if onTapBell}
        <button
          type="button"
          class="ph-circle-btn"
          aria-label={t('提醒与通知')}
          data-testid="phone-topbar-bell-btn"
          onclick={onTapBell}
        >
          <UiIcon name="bell" size={17} />
          {#if pendingBellCount > 0}
            <span class="ph-badge-dot" data-testid="phone-topbar-bell-dot" aria-hidden="true"></span>
          {/if}
        </button>
      {/if}
      {#if onTapRightAction}
        <button
          type="button"
          class="ph-circle-btn"
          aria-label={t('快捷新建')}
          data-testid="phone-topbar-add-btn"
          onclick={onTapRightAction}
        >
          <UiIcon name="plus" size={18} />
        </button>
      {/if}
    </div>
  {/if}
</header>

{#if !isConnected && !suppressConnBanner}
  <div class="ph-conn-banner" role="status" data-testid="phone-conn-banner">
    <UiIcon name="wifi" size={13} />
    <span>{isReconnecting ? t('正在重新连接主控节点…') : t('已断开连接，等待恢复')}</span>
  </div>
{/if}

<style>
  .ph-topbar-center {
    flex: 1 1 auto;
    min-width: 0;
    display: flex;
    flex-direction: column;
    align-items: center;
    text-align: center;
  }
  .ph-topbar-title {
    font-size: 15px;
    font-weight: 600;
    color: var(--ph-text);
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
    max-width: 100%;
  }
  .ph-topbar-sub {
    font-size: 11px;
    color: var(--ph-text-muted);
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
    max-width: 100%;
  }
  .ph-topbar-spacer {
    width: 40px;
    height: 40px;
    display: inline-block;
  }
</style>

<script lang="ts">
  import { t } from '../../lib/i18n/index.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import type { PluginViewItem } from './plugin-actions';

  interface Props {
    plugin: PluginViewItem;
    isOnline: boolean;
    isOffline: boolean;
    cspReloadBanner?: boolean;
    onRefresh: () => void;
    onOpenExternal?: (url: string) => void;
  }

  let {
    plugin,
    isOnline,
    isOffline,
    cspReloadBanner = false,
    onRefresh,
    onOpenExternal,
  }: Props = $props();
</script>

<header class="bf-pf-head">
  <div class="bf-pf-meta">
    <UiIcon name={plugin.icon} size={16} strokeWidth={1.6} />
    <h2 class="bf-pf-title">{t(plugin.label)}</h2>
    <span class="bf-pf-dot" class:is-online={isOnline} class:is-offline={isOffline}></span>
    <span class="bf-pf-url">{plugin.url}</span>
  </div>
  <div class="bf-pf-actions">
    <button type="button" class="bf-pf-btn" data-testid="plugin-refresh-btn" onclick={onRefresh}>
      <UiIcon name="refresh" size={14} /><span>{t('刷新')}</span>
    </button>
    {#if onOpenExternal && plugin.mode === 'loopback' && plugin.url}
      <button
        type="button"
        class="bf-pf-btn is-primary"
        data-testid="plugin-open-external-btn"
        onclick={() => onOpenExternal(plugin.url)}
      >
        <UiIcon name="arrow-up-right" size={14} /><span>{t('在外部浏览器打开')}</span>
      </button>
    {/if}
  </div>
</header>

{#if cspReloadBanner}
  <div class="bf-pf-csp-bar" role="status" data-testid="plugin-frame-csp-reload-bar">
    <span>{t('新增的远端服务器地址已写入白名单，需要重载窗口后方可加载远端页面。')}</span>
    <button
      type="button"
      class="bf-pf-btn is-primary"
      data-testid="plugin-frame-csp-reload-btn"
      onclick={() => window.location.reload()}
    >
      <UiIcon name="refresh" size={14} /><span>{t('重载窗口以连接远端')}</span>
    </button>
  </div>
{/if}

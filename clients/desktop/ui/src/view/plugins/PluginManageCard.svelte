<script lang="ts">
  import './plugin-manage.css';
  import { t } from '../../lib/i18n/index.svelte';
  import { hostBridge, isControlOnlyHost } from '../../rpc/host_bridge';
  import { pluginsStore } from '../../stores/plugins.svelte';
  import { routerStore } from '../../stores/router.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import {
    formatPluginModeLabel,
    formatPluginStartLabel,
    pluginStatusBadgeClass,
    togglePluginFromHost,
    toPluginViewItem,
    type PluginViewItem,
  } from './plugin-actions';

  let busyId = $state<string | null>(null);
  let refreshing = $state(false);
  let notice = $state<string | null>(null);
  let errorMsg = $state<string | null>(null);

  const plugins = $derived(pluginsStore.plugins.map(toPluginViewItem));

  function pluginStatusLabel(status: string): string {
    switch (status.toLowerCase()) {
      case 'running':
      case 'active':
        return t('运行中');
      case 'ready':
      case 'enabled':
        return t('已就绪');
      case 'stopped':
      case 'disabled':
        return t('已停用');
      case 'error':
      case 'failed':
        return t('异常');
      default:
        return status;
    }
  }

  $effect(() => {
    if (!pluginsStore.loaded) {
      void pluginsStore.refresh();
    }
  });

  async function handleRefresh(): Promise<void> {
    if (refreshing) return;
    refreshing = true;
    errorMsg = null;
    try {
      await pluginsStore.refresh();
    } catch (err) {
      errorMsg = err instanceof Error ? err.message : t('刷新插件列表失败');
    } finally {
      refreshing = false;
    }
  }

  async function handleToggle(plugin: PluginViewItem, nextEnabled: boolean): Promise<void> {
    if (busyId) return;
    busyId = plugin.id;
    notice = null;
    errorMsg = null;
    try {
      const res = await togglePluginFromHost(plugin.id, nextEnabled);
      if (!res.ok) {
        errorMsg = res.error ?? (nextEnabled ? t('启用插件失败') : t('停用插件失败'));
        return;
      }
      notice = nextEnabled
        ? t('已启用插件「{name}」', { name: plugin.name })
        : t('已停用插件「{name}」', { name: plugin.name });
    } finally {
      busyId = null;
    }
  }

  async function handleOpenExternal(plugin: PluginViewItem): Promise<void> {
    if (!plugin.url) return;
    await hostBridge.openPathSafe(plugin.url).catch(() => undefined);
  }
</script>

<section class="bf-st-card" data-testid="plugin-manage-card" aria-label={t('动态插件管理')}>
  <div class="bf-st-row">
    <div>
      <strong class="bf-st-lbl">{t('已安装插件管理')}</strong>
      <span class="bf-st-sub">
        {isControlOnlyHost()
          ? t('管理主电脑已安装插件的授信状态、启用与停用')
          : t('管理本机托管与外置工作台插件的授信状态、启用与停用')}
      </span>
    </div>
    <div class="bf-pp-acts">
      <button
        type="button"
        class="bf-st-sec bf-plg-btn"
        data-testid="plugin-list-refresh-btn"
        disabled={refreshing}
        onclick={() => void handleRefresh()}
      >
        <UiIcon name="refresh" size={14} /><span>{refreshing ? t('刷新中…') : t('刷新列表')}</span>
      </button>
    </div>
  </div>

  {#if errorMsg}
    <p class="bf-st-err" role="alert" data-testid="plugin-manage-error">{errorMsg}</p>
  {/if}
  {#if notice}
    <p class="bf-st-fb" role="status" data-testid="plugin-manage-notice">{notice}</p>
  {/if}

  {#if plugins.length === 0}
    <p class="bf-pp-empty" data-testid="plugin-manage-empty">
      {isControlOnlyHost()
        ? t('主电脑暂无已安装插件，请在主电脑配置后点击刷新列表')
        : t('暂无已安装插件，将本机托管或外置工作台插件包放入应用插件目录后点击「刷新列表」。')}
    </p>
  {:else}
    <div class="bf-pp-list" data-testid="plugin-manage-list">
      {#each plugins as plugin (plugin.id)}
        <div class="bf-pp-item" data-testid="plugin-row-{plugin.id}">
          <div class="bf-pp-item-top">
            <div class="bf-pp-meta">
              <strong>{plugin.name}</strong>
              <code class="bf-st-mono">{plugin.id}@{plugin.version}</code>
              <span class="bf-pp-badge">{formatPluginModeLabel(plugin)}</span>
              <span
                class="bf-pp-badge {pluginStatusBadgeClass(plugin.status)}"
                data-testid="plugin-status-{plugin.id}"
              >
                {pluginStatusLabel(plugin.status)}
              </span>
              <span
                class="bf-pp-badge"
                class:is-ok={plugin.trusted}
                class:is-warn={!plugin.trusted}
              >
                {plugin.trusted ? t('已授信') : t('未授信')}
              </span>
            </div>
            <div class="bf-pp-acts">
              {#if !plugin.enabled}
                <button
                  type="button"
                  class="bf-st-pri bf-plg-btn"
                  data-testid="plugin-start-{plugin.id}"
                  disabled={busyId === plugin.id || !plugin.trusted}
                  onclick={() => void handleToggle(plugin, true)}
                >
                  <UiIcon name="zap" size={14} /><span>{formatPluginStartLabel(plugin)}</span>
                </button>
              {:else}
                <button
                  type="button"
                  class="bf-st-pri bf-plg-btn"
                  data-testid="plugin-open-{plugin.id}"
                  onclick={() => {
                    routerStore.activePluginId = plugin.id;
                    routerStore.navigate('plugin');
                    routerStore.settingsOpen = false;
                  }}
                >
                  <UiIcon name="arrow-up-right" size={14} /><span>{t('打开')}</span>
                </button>
                {#if plugin.mode === 'loopback'}
                  <button
                    type="button"
                    class="bf-st-sec bf-plg-btn"
                    data-testid="plugin-ext-open-{plugin.id}"
                    onclick={() => void handleOpenExternal(plugin)}
                  >
                    <UiIcon name="globe" size={14} /><span>{t('在外部浏览器打开')}</span>
                  </button>
                {/if}
                <button
                  type="button"
                  class="bf-st-sec bf-plg-btn"
                  data-testid="plugin-stop-{plugin.id}"
                  disabled={busyId === plugin.id}
                  onclick={() => void handleToggle(plugin, false)}
                >
                  <UiIcon name="stop" size={14} /><span>{t('停用')}</span>
                </button>
              {/if}
            </div>
          </div>

          <div class="bf-pp-meta">
            <span class="bf-st-mono">{plugin.origin || plugin.url}</span>
            <span>
              {t('权限：')}{plugin.permissions.length > 0
                ? plugin.permissions.join(', ')
                : t('无（隔离沙盒）')}
            </span>
          </div>

          {#if !plugin.trusted}
            <p class="bf-st-sub" data-testid="plugin-untrusted-hint-{plugin.id}">
              {t('该插件尚未通过本地指纹授信，未授信前不会加载或下发项目上下文。')}
            </p>
          {/if}
        </div>
      {/each}
    </div>
  {/if}
</section>

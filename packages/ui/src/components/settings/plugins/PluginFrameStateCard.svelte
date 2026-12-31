<script lang="ts">
  import { t } from '../../../lib/i18n/index.svelte';
  import { UiIcon } from '../../common';
  import type { PluginViewItem } from './plugin_actions';

  interface Props {
    kind: 'not-found' | 'origin-blocked' | 'csp-reload' | 'starting' | 'blocked' | 'offline';
    pluginId: string;
    plugin: PluginViewItem | null;
    originReason?: string;
    ctrlErr?: string | null;
    ctrlBusy?: boolean;
    onStart?: () => void;
    onRefresh?: () => void;
    onReloadWindow?: () => void;
    onReloadList?: () => void;
  }

  let {
    kind,
    pluginId,
    plugin,
    originReason = '',
    ctrlErr = null,
    ctrlBusy = false,
    onStart,
    onRefresh,
    onReloadWindow,
    onReloadList,
  }: Props = $props();

  const hostErrorText = $derived.by(() => {
    if (!plugin) return null;
    if (!plugin.error && !plugin.errorCode) return null;
    return `${plugin.errorCode ? `[${plugin.errorCode}] ` : ''}${plugin.error ?? ''}`.trim();
  });

  const activeErrorText = $derived.by(() => {
    const primary = ctrlErr?.trim() || null;
    const host = hostErrorText;
    if (primary && host && primary === host) return primary;
    return primary ?? host;
  });

  const isRemoteMode = $derived(plugin !== null && plugin.connectionMode === 'remote');
  const isExternalLoopback = $derived(
    plugin !== null && plugin.mode === 'loopback' && !plugin.hasCommand && !isRemoteMode,
  );

  const blockedHeading = $derived.by(() => {
    if (!plugin) return '';
    if (plugin.status === 'invalid') return t('{name} 配置有误', { name: plugin.label });
    if (plugin.status === 'untrusted') return t('{name} 等待授信', { name: plugin.label });
    if (isRemoteMode) return t('{name} 远端服务未连接', { name: plugin.label });
    if (isExternalLoopback) return t('{name} 外部服务未连接', { name: plugin.label });
    if (plugin.status === 'failed') return t('{name} 启动失败', { name: plugin.label });
    return t('{name} 尚未启用', { name: plugin.label });
  });

  const primaryBtnLabel = $derived.by(() => {
    if (!plugin) return t('启用插件');
    if (ctrlBusy) return t('处理中…');
    if (plugin.status === 'untrusted') return t('授信并启用');
    return t('立即启用');
  });
</script>

<div class="bf-pf-empty-wrap">
  {#if kind === 'not-found' || !plugin}
    <div class="bf-pf-empty">
      <h3>{t('未找到插件')}</h3>
      <p>{t('插件「{id}」暂未安装或已移除，请刷新列表后重试。', { id: pluginId })}</p>
    </div>
  {:else if kind === 'origin-blocked'}
    <div class="bf-pf-empty" role="alert" data-testid="plugin-origin-blocked">
      <h3>{t('插件源被安全策略拦截')}</h3>
      <p>{originReason}</p>
    </div>
  {:else if kind === 'csp-reload'}
    <div class="bf-pf-empty" role="status" data-testid="plugin-csp-reload-card">
      <h3>{t('需要重新加载窗口以生效')}</h3>
      <p>
        {plugin.url?.trim()
          ? t('已信任该远端插件（{url}），重新加载窗口后即可打开使用。', { url: plugin.url })
          : t('已信任该远端插件，重新加载窗口后即可打开使用。')}
      </p>
      <div class="bf-pf-card-actions">
        <button
          type="button"
          class="bf-pf-btn is-primary"
          data-testid="plugin-csp-reload-card-btn"
          onclick={() => (onReloadWindow ? onReloadWindow() : window.location.reload())}
        >
          <UiIcon name="refresh" size={14} /><span>{t('重载窗口以连接远端')}</span>
        </button>
      </div>
    </div>
  {:else if kind === 'starting'}
    <div class="bf-pf-empty" role="status" aria-live="polite" data-testid="plugin-starting-card">
      <div class="bf-pf-starting-row">
        <span class="bf-pf-spinner" aria-hidden="true"></span>
        <h3>{t('正在加载 {name}…', { name: plugin.label })}</h3>
      </div>
      <p>
        {plugin.url?.trim()
          ? t('正在检测插件入口（{url}）并等待就绪，请稍候。', { url: plugin.url })
          : t('正在检测插件入口并等待就绪，请稍候。')}
      </p>
    </div>
  {:else if kind === 'blocked'}
    <div class="bf-pf-empty" data-testid="plugin-state-blocked">
      <h3>{blockedHeading}</h3>
      {#if activeErrorText}
        <p class="bf-pf-err-box" role="alert" data-testid="plugin-state-error">{activeErrorText}</p>
      {/if}
      {#if plugin.status === 'untrusted'}
        <p>{t('为保障安全，未信任的插件不会自动加载。')}</p>
      {:else if plugin.status === 'invalid'}
        <p>{t('插件配置不完整，请检查插件文件后刷新列表。')}</p>
      {:else}
        <p>{t('该插件当前已停用，点击下方按钮即可重新启用。')}</p>
      {/if}
      <div class="bf-pf-card-actions">
        {#if plugin.status !== 'invalid' && plugin.status !== 'untrusted' && onStart}
          <button
            type="button"
            class="bf-pf-btn is-primary"
            data-testid="plugin-frame-start-btn"
            disabled={ctrlBusy}
            onclick={onStart}
          >
            <UiIcon name="zap" size={14} /><span>{primaryBtnLabel}</span>
          </button>
        {/if}
        {#if onReloadList}
          <button type="button" class="bf-pf-btn" onclick={onReloadList}>
            <UiIcon name="refresh" size={14} /><span>{t('刷新列表')}</span>
          </button>
        {/if}
      </div>
    </div>
  {:else}
    <div class="bf-pf-empty" data-testid="plugin-offline-card">
      <h3>
        {isRemoteMode
          ? t('{name} 远端服务不可达', { name: plugin.label })
          : t('{name} 服务尚未启动', { name: plugin.label })}
      </h3>
      <p data-testid="plugin-offline-desc">
        {plugin.url?.trim()
          ? t('当前无法连接到 {url}。', { url: plugin.url })
          : t('当前无法连接到插件服务，请检查主电脑插件状态后重试。')}
      </p>
      {#if activeErrorText}
        <p class="bf-pf-err-box" role="alert" data-testid="plugin-state-error">{activeErrorText}</p>
      {/if}
      <div class="bf-pf-card-actions">
        {#if onRefresh}
          <button
            type="button"
            class="bf-pf-btn is-primary"
            data-testid="plugin-offline-refresh-btn"
            onclick={onRefresh}
          >
            <UiIcon name="refresh" size={14} /><span>{t('重新检测')}</span>
          </button>
        {/if}
      </div>
    </div>
  {/if}
</div>

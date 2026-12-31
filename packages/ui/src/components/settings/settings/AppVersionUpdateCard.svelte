<script lang="ts">
  import uiPkg from '../../../../package.json';
  import {
    checkLatestRelease,
    formatAppUpdateErrorLabel,
    type UpdateCheckResult,
  } from '../../../lib/app_updater';
  import { isEn, t } from '../../../lib/i18n/index.svelte';
  import { hostBridge, isControlOnlyHost } from '../../../app/host_platform_adapter';
  import { UiIcon } from '../../common';

  interface Props {
    compact?: boolean;
  }

  let { compact = false }: Props = $props();

  const APP_VERSION = uiPkg.version || '3.1.0';
  const controlOnly = $derived(isControlOnlyHost());

  let checking = $state(false);
  let result = $state<UpdateCheckResult | null>(null);

  async function handleCheckUpdate(): Promise<void> {
    if (checking) return;
    checking = true;
    try {
      result = await checkLatestRelease(APP_VERSION, {
        hostCheckFn: (repo) => hostBridge.checkAppUpdate(repo),
      });
    } finally {
      checking = false;
    }
  }

  async function handleOpenReleaseUrl(): Promise<void> {
    const url = result?.releaseUrl;
    if (!url) return;
    await hostBridge.openExternalPath(url).catch(() => undefined);
  }
</script>

<section
  class="bf-st-card bf-upd-card"
  class:is-compact={compact}
  data-testid="app-version-update-card"
>
  <div class="bf-st-row">
    <div class="bf-st-meta">
      <span class="bf-st-lbl" data-testid="app-version-label">BotFlow v{APP_VERSION}</span>
      <span class="bf-st-sub">
        {controlOnly
          ? isEn()
            ? 'Control-only Client'
            : '纯控制端'
          : isEn()
            ? 'Local Desktop Edition'
            : '本地桌面版'}
      </span>
    </div>
    <button
      type="button"
      class="bf-st-sec bf-upd-btn"
      disabled={checking}
      data-testid="app-version-check-btn"
      onclick={() => void handleCheckUpdate()}
    >
      <UiIcon name="refresh" size={13} />
      <span>{checking ? t('检查中…') : t('检查更新')}</span>
    </button>
  </div>

  {#if result}
    <div class="bf-upd-res" role="status" data-testid="app-version-update-status">
      {#if result.status === 'up-to-date'}
        <span class="bf-upd-ok">{t('已是最新版本')}</span>
      {:else if result.status === 'update-available'}
        <span class="bf-upd-new">
          {t('发现新版本 v{version}', { version: result.latestVersion ?? '' })}
        </span>
        {#if result.releaseUrl}
          <button
            type="button"
            class="bf-upd-link"
            data-testid="app-version-download-btn"
            onclick={() => void handleOpenReleaseUrl()}
          >
            {t('前往下载')}
          </button>
        {/if}
      {:else}
        <span class="bf-upd-err">
          {formatAppUpdateErrorLabel(result.errorCode, isEn(), { unsupportedHost: true, networkFallback: t('网络不可达') })}
        </span>
        <button
          type="button"
          class="bf-upd-link"
          data-testid="app-version-retry-btn"
          onclick={() => void handleCheckUpdate()}
        >
          {t('重试')}
        </button>
      {/if}
    </div>
  {/if}
</section>

<style>
  .bf-upd-card.is-compact {
    padding: 10px 12px;
  }
  .bf-upd-btn {
    display: inline-flex;
    align-items: center;
    gap: 5px;
  }
  .bf-upd-res {
    display: flex;
    align-items: center;
    justify-content: space-between;
    gap: 8px;
    margin-top: 8px;
    padding-top: 8px;
    border-top: 1px solid var(--color-border-subtle);
    font-size: var(--bf-st-fs-caption, 0.75rem);
  }
  .bf-upd-ok {
    color: var(--color-success);
  }
  .bf-upd-new {
    color: var(--color-accent);
    font-weight: 600;
  }
  .bf-upd-err {
    color: var(--color-text-muted);
  }
  .bf-upd-link {
    border: none;
    background: transparent;
    color: var(--color-accent);
    font-size: var(--bf-st-fs-caption, 0.75rem);
    cursor: pointer;
    padding: 0;
  }
</style>

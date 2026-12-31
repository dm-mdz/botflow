<script lang="ts">
  import { t } from '../../../lib/i18n/index.svelte';
  import type { BrowserLoadError } from './browser_tab_helpers';

  interface Props {
    anchorEl?: HTMLDivElement | null;
    isLocked: boolean;
    humanTakeover: boolean;
    aclBlockedMsg: string | null;
    shouldMaskStage: boolean;
    isOverlayActive: boolean;
    snapshotDataUrl: string | null;
    snapFailed: boolean;
    loadError: BrowserLoadError | null;
    pageLoading: boolean;
    hasNavigated: boolean;
    pageTitle: string;
    onSnapError: () => void;
    onRetry: () => void;
  }

  let {
    anchorEl = $bindable<HTMLDivElement | null>(null),
    isLocked,
    humanTakeover,
    aclBlockedMsg,
    shouldMaskStage,
    isOverlayActive,
    snapshotDataUrl,
    snapFailed,
    loadError,
    pageLoading,
    hasNavigated,
    pageTitle,
    onSnapError,
    onRetry,
  }: Props = $props();
</script>

<div
  bind:this={anchorEl}
  class="bf-browser-stage"
  data-locked={isLocked ? 'true' : 'false'}
  data-takeover={humanTakeover ? 'true' : 'false'}
>
  {#if aclBlockedMsg}
    <div class="bf-acl-blocked-stage" role="status" data-testid="browser-acl-blocked-stage">
      <div class="bf-mask-title">访问已被 URL 访问控制拦截</div>
      <p class="bf-mask-desc">{aclBlockedMsg}</p>
    </div>
  {:else if shouldMaskStage}
    <div class="bf-safe-mask" role="status" data-testid="browser-safe-mask">
      <div class="bf-mask-title">代填安全锁已激活</div>
      <p class="bf-mask-desc">已禁用截图与读取接口，保护凭据不外泄。</p>
    </div>
  {:else if isOverlayActive}
    {#if snapshotDataUrl && !snapFailed}
      <img
        class="bf-overlay-snap"
        src={snapshotDataUrl}
        alt="浏览器静态占位快照"
        onerror={onSnapError}
      />
    {:else}
      <div class="bf-overlay-paused" role="status" data-testid="browser-overlay-paused">
        <div class="bf-mask-title">{t('弹窗打开中，浏览画面已暂停')}</div>
      </div>
    {/if}
  {:else if loadError}
    <div class="bf-load-err-card" role="alert" data-testid="browser-load-error-card">
      <div class="bf-mask-title">{t('网页加载失败')}</div>
      <p class="bf-mask-desc">
        {loadError.description}
        {#if loadError.code !== undefined} ({loadError.code}){/if}
      </p>
      {#if loadError.url}
        <div class="bf-load-err-url">{loadError.url}</div>
      {/if}
      <button
        type="button"
        class="bf-go-btn"
        data-testid="browser-retry-btn"
        onclick={onRetry}
      >
        {t('重试')}
      </button>
    </div>
  {:else}
    <div class="bf-browser-placeholder" data-testid="browser-native-active">
      <div class="bf-mask-title">
        {pageLoading ? t('正在加载网页…') : hasNavigated ? (pageTitle || t('内置浏览器已就绪')) : t('内置浏览器')}
      </div>
      <p class="bf-mask-desc">{t('在上方输入网址并按回车访问网页')}</p>
    </div>
  {/if}
</div>

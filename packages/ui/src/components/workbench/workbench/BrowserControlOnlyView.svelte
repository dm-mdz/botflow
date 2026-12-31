<script lang="ts">
  import { untrack } from 'svelte';
  import { copyTextToClipboard } from '../../../lib/clipboard';
  import { t } from '../../../lib/i18n/index.svelte';
  import { hostBridge } from '../../../app/host_platform_adapter';
  import type { ClusterNode } from '../../../bindings/cluster.svelte';
  import { remoteDeskStore } from '../../../bindings/remote_desk.svelte';
  import { routerStore } from '../../../bindings/router.svelte';
  import { isLoopbackHttpUrl, isTailscalePlainHttpUrl, UiIcon } from '../../common';
  import { normalizeBrowserAddressInput } from './browser_tab_helpers';
  import TakeoverSurface from './TakeoverSurface.svelte';

  interface Props {
    projId: number;
    remoteTargetNode: ClusterNode | null;
    initialUrl?: string | null;
    onInitialUrlConsumed?: () => void;
  }

  let { projId, remoteTargetNode, initialUrl = null, onInitialUrlConsumed }: Props = $props();

  let urlInput = $state('');
  let activeUrl = $state('');
  let reloadSeq = $state(0);
  let blockedLoopbackUrl = $state('');
  let urlError = $state<string | null>(null);
  let showRemoteTakeover = $state(false);
  let copiedLoopback = $state(false);

  const atsHint = $derived(Boolean(activeUrl && isTailscalePlainHttpUrl(activeUrl)));

  function navigateToRaw(raw: string): void {
    const trimmed = raw.trim();
    urlError = null;
    blockedLoopbackUrl = '';
    copiedLoopback = false;
    if (!trimmed) return;
    const normalized = normalizeBrowserAddressInput(trimmed);
    urlInput = normalized;
    if (!/^https?:\/\//i.test(normalized)) {
      urlError = t('仅支持 http/https 链接');
      activeUrl = '';
      return;
    }
    if (isLoopbackHttpUrl(normalized)) {
      blockedLoopbackUrl = normalized;
      activeUrl = '';
      showRemoteTakeover = false;
      return;
    }
    activeUrl = normalized;
    reloadSeq += 1;
    showRemoteTakeover = false;
  }

  function handleReload(): void {
    if (!activeUrl) return;
    urlError = null;
    blockedLoopbackUrl = '';
    copiedLoopback = false;
    showRemoteTakeover = false;
    reloadSeq += 1;
  }

  $effect(() => {
    const incoming = initialUrl?.trim();
    if (!incoming) return;
    untrack(() => navigateToRaw(incoming));
    onInitialUrlConsumed?.();
  });

  function handleSubmit(ev: SubmitEvent): void {
    ev.preventDefault();
    navigateToRaw(urlInput);
  }

  async function handleOpenZ2(): Promise<void> {
    if (!activeUrl) return;
    if (hostBridge.nativePreviewWebView) {
      await remoteDeskStore.openPreviewUrl({ url: activeUrl, title: activeUrl, presentation: 'sheet' }).catch(() => undefined);
    } else {
      await hostBridge.openPathSafe(activeUrl).catch(() => undefined);
    }
  }
</script>

<div class="bf-ctrl-browser">
  <form class="bf-nav-status bf-ctrl-bar" data-testid="browser-control-only-banner" onsubmit={handleSubmit}>
    <input
      type="text"
      class="bf-ctrl-url"
      bind:value={urlInput}
      placeholder={t('输入 http(s) 链接或报告预览地址…')}
      aria-label={t('右侧报告与网页预览')}
      data-testid="browser-control-url-input"
    />
    <button type="submit" class="bf-nav-act" data-testid="browser-control-go-btn">{t('打开')}</button>
    {#if activeUrl}
      <button
        type="button"
        class="bf-nav-act"
        aria-label={t('刷新')}
        data-testid="browser-control-reload-btn"
        onclick={handleReload}
      >
        <UiIcon name="refresh" size={13} />
        <span>{t('刷新')}</span>
      </button>
      <button type="button" class="bf-nav-act" data-testid="browser-control-z2-btn" onclick={() => void handleOpenZ2()}>
        <UiIcon name="maximize" size={13} />
        <span>{t('独立全屏预览')}</span>
      </button>
    {/if}
    <button
      type="button"
      class="bf-nav-act"
      data-testid="browser-open-remote-takeover-btn"
      onclick={() => {
        if (remoteTargetNode) showRemoteTakeover = !showRemoteTakeover;
        else routerStore.openWorkbenchTab('remote');
      }}
    >
      {t('打开远端接管')}
    </button>
  </form>

  {#if atsHint}
    <div class="bf-ctrl-hint" role="status" data-testid="browser-control-ats-hint">
      {t('当前为 Tailscale 明文 HTTP 地址，iOS 全屏预览受系统 ATS 限制时请优先在右侧工作台内嵌查看。')}
    </div>
  {/if}
  {#if urlError}
    <div class="bf-ctrl-hint" role="alert" data-testid="browser-control-error">{urlError}</div>
  {/if}

  <div class="bf-ctrl-stage">
    {#if blockedLoopbackUrl}
      <div class="bf-ctrl-card" role="status" data-testid="browser-control-loopback-card">
        <strong>{t('远端本地回环地址已拦截')}</strong>
        <code class="bf-ctrl-code">{blockedLoopbackUrl}</code>
        <p>{t('该链接指向远端电脑本机回环地址，为防止越权代理，控制端不会跳转外部浏览器。请在目标电脑本机查看，或通过远端接管打开。')}</p>
        <div class="bf-ctrl-card-acts">
          <button type="button" class="bf-nav-act" data-testid="browser-control-copy-loopback-btn" onclick={() => void copyTextToClipboard(blockedLoopbackUrl).then((ok) => { copiedLoopback = ok; })}>
            {copiedLoopback ? t('已复制') : t('复制链接')}
          </button>
          <button type="button" class="bf-nav-act" onclick={() => routerStore.openWorkbenchTab('remote')}>
            {t('打开远端接管')}
          </button>
        </div>
      </div>
    {:else if showRemoteTakeover && remoteTargetNode}
      <TakeoverSurface {projId} targetDeviceId={remoteTargetNode.deviceId} />
    {:else if activeUrl}
      {#key `${activeUrl}#${reloadSeq}`}
        <iframe
          class="bf-ctrl-frame"
          sandbox="allow-scripts allow-forms"
          referrerpolicy="no-referrer"
          src={activeUrl}
          title={t('右侧报告与网页预览')}
          data-reload-seq={reloadSeq}
          data-testid="browser-control-iframe"
        ></iframe>
      {/key}
    {:else}
      <div class="bf-browser-origin bf-ctrl-empty" data-testid="browser-control-only-empty">
        {t('输入或点击报告链接即可在右侧沙箱内直接浏览，不跳转到外部浏览器。')}
      </div>
    {/if}
  </div>
</div>

<style>
  .bf-ctrl-browser { display: flex; flex-direction: column; flex: 1; min-height: 0; }
  .bf-ctrl-bar { display: flex; align-items: center; gap: 6px; padding: 6px 8px; border-bottom: 1px solid var(--color-border-subtle); }
  .bf-ctrl-url { flex: 1; min-width: 0; padding: 5px 8px; border-radius: var(--radius-sm); border: 1px solid var(--color-border-subtle); background: var(--color-surface-card); color: var(--color-text-primary); font-size: 0.78rem; }
  .bf-ctrl-hint { padding: 6px 10px; font-size: 0.74rem; color: var(--color-warning); background: var(--color-surface-elevated); border-bottom: 1px solid var(--color-border-subtle); }
  .bf-ctrl-stage { flex: 1; min-height: 0; display: flex; flex-direction: column; overflow: auto; background: var(--color-bg-canvas); }
  .bf-ctrl-frame { flex: 1; width: 100%; height: 100%; border: none; background: var(--color-bg-canvas); }
  .bf-ctrl-card { margin: auto; max-width: 440px; padding: var(--space-4); border-radius: var(--radius-md); border: 1px solid var(--color-border-strong); background: var(--color-surface-card); display: flex; flex-direction: column; align-items: center; gap: 8px; text-align: center; font-size: 0.82rem; }
  .bf-ctrl-card p { margin: 0; color: var(--color-text-secondary); line-height: 1.5; }
  .bf-ctrl-code { font-family: var(--font-mono); font-size: 0.74rem; word-break: break-all; color: var(--color-text-muted); }
  .bf-ctrl-card-acts { display: flex; gap: 8px; }
  .bf-ctrl-empty { margin: auto; padding: var(--space-4); text-align: center; }
</style>

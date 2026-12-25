<script lang="ts">
  import { t } from '../../lib/i18n/index.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import type { BrowserNavAction } from '../../rpc/host_bridge';

  interface Props {
    urlInput?: string;
    autofillRefInputEl?: HTMLInputElement | null;
    canGoBack: boolean;
    canGoForward: boolean;
    pageLoading: boolean;
    enabledAclCount: number;
    humanTakeover: boolean;
    isLocked: boolean;
    onUrlFocusChange: (focused: boolean) => void;
    onNavigate: (ev: SubmitEvent) => void;
    onNavAction: (action: Exclude<BrowserNavAction, 'navigate'>) => void;
    onToggleAclPanel: () => void;
    onInspectCdp: () => void;
    onToggleHumanTakeover: () => void;
    onTriggerAutofill: () => void;
  }

  let {
    urlInput = $bindable(''),
    autofillRefInputEl = $bindable<HTMLInputElement | null>(null),
    canGoBack,
    canGoForward,
    pageLoading,
    enabledAclCount,
    humanTakeover,
    isLocked,
    onUrlFocusChange,
    onNavigate,
    onNavAction,
    onToggleAclPanel,
    onInspectCdp,
    onToggleHumanTakeover,
    onTriggerAutofill,
  }: Props = $props();
</script>

<form class="bf-nav-bar" onsubmit={onNavigate} data-testid="browser-nav-form">
  <button
    type="button"
    class="bf-nav-btn"
    aria-label={t('后退')}
    disabled={!canGoBack}
    onclick={() => onNavAction('back')}
    data-testid="browser-back-btn"
  >
    <UiIcon name="arrow-left" size={13} />
  </button>
  <button
    type="button"
    class="bf-nav-btn"
    aria-label={t('前进')}
    disabled={!canGoForward}
    onclick={() => onNavAction('forward')}
    data-testid="browser-fwd-btn"
  >
    <UiIcon name="arrow-right" size={13} />
  </button>
  <button
    type="button"
    class="bf-nav-btn"
    aria-label={pageLoading ? t('停止加载') : t('刷新')}
    onclick={() => onNavAction(pageLoading ? 'stop' : 'reload')}
    data-testid="browser-reload-btn"
  >
    <UiIcon name={pageLoading ? 'x' : 'refresh'} size={13} />
  </button>
  <input
    type="text"
    class="bf-url-in"
    placeholder={t('输入网址，例如 https://example.com')}
    aria-label="浏览器地址栏"
    bind:value={urlInput}
    onfocus={() => onUrlFocusChange(true)}
    onblur={() => onUrlFocusChange(false)}
    data-testid="browser-url-input"
  />
  <button type="submit" class="bf-go-btn" data-testid="browser-go-btn">{t('前往')}</button>
</form>

<header class="bf-browser-bar">
  <button
    type="button"
    class="bf-acl-badge"
    data-testid="browser-acl-badge"
    onclick={onToggleAclPanel}
  >
    {enabledAclCount > 0 ? `访问控制 (${enabledAclCount})` : '访问控制'}
  </button>
  <button
    type="button"
    class="bf-nav-act"
    data-testid="browser-cdp-inspect-btn"
    onclick={onInspectCdp}
  >
    <span>页面信息</span>
  </button>
  <button
    type="button"
    class="bf-nav-act"
    class:is-on={humanTakeover}
    data-testid="toggle-human-takeover"
    onclick={onToggleHumanTakeover}
  >
    {humanTakeover ? t('交还控制权') : t('人工接管')}
  </button>
  <div class="bf-autofill-row">
    <input
      bind:this={autofillRefInputEl}
      class="bf-ref-in"
      type="text"
      autocomplete="off"
      placeholder="保险箱凭据名"
      aria-label="代填凭据名称"
    />
    <button
      type="button"
      class="bf-nav-act"
      data-testid="trigger-autofill-lock"
      onclick={onTriggerAutofill}
    >
      <UiIcon name="key" size={12} />
      <span>代填</span>
    </button>
  </div>
  {#if humanTakeover}
    <span class="bf-takeover-pill" role="status" data-testid="browser-takeover-lock-bar">
      <UiIcon name="shield" size={12} />
      <span>{isLocked ? t('自动化读取已锁定 · 人工操作中') : t('人工接管中')}</span>
    </span>
  {/if}
</header>

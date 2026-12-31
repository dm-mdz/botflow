<script lang="ts">
  import { isEn, t } from '../../../lib/i18n/index.svelte';
  import { UiIcon } from '../../common';

  interface Props {
    humanTakeover: boolean;
    takeoverReason: string;
    resolvingHandback: boolean;
    takeoverIdleReminder: boolean;
    pageTitle: string;
    cdpPageInfo: string | null;
    navStatus: string | null;
    navError: boolean;
    aclBlockedMsg: string | null;
    onAtomicHandback: () => void;
  }

  let {
    humanTakeover,
    takeoverReason,
    resolvingHandback,
    takeoverIdleReminder,
    pageTitle,
    cdpPageInfo,
    navStatus,
    navError,
    aclBlockedMsg,
    onAtomicHandback,
  }: Props = $props();
</script>

{#if humanTakeover}
  <div class="bf-takeover-banner" role="status" data-testid="browser-ai-takeover-banner">
    <span class="bf-takeover-banner-txt">
      <UiIcon name="shield" size={13} />
      <span>{takeoverReason || (isEn() ? 'AI paused for human verification/login. Complete action and hand back.' : 'AI 已暂停等待人工操作（登录/验证码/确认），完成后请一键交回 AI。')}</span>
    </span>
    <button
      type="button"
      class="bf-go-btn"
      disabled={resolvingHandback}
      data-testid="browser-takeover-handback-btn"
      onclick={onAtomicHandback}
    >
      {resolvingHandback ? (isEn() ? 'Handing back…' : '正在交回…') : (isEn() ? 'Done & Hand Back to AI' : '完成并交回 AI')}
    </button>
  </div>
{/if}

{#if humanTakeover && takeoverIdleReminder}
  <div class="bf-takeover-reminder" role="status" data-testid="browser-takeover-reminder">
    <span>{t('已人工接管超过 15 分钟，完成后请点击交还控制权')}</span>
    <button type="button" class="bf-nav-act" onclick={onAtomicHandback}>
      {isEn() ? 'Done & Hand Back to AI' : '完成并交回 AI'}
    </button>
  </div>
{/if}

{#if pageTitle || cdpPageInfo}
  <div class="bf-browser-origin" role="status" data-testid="browser-cdp-info">
    {cdpPageInfo || pageTitle}
  </div>
{/if}

{#if navStatus}
  <div
    class="bf-nav-status bf-nav-err"
    class:is-err={navError}
    role="alert"
    data-testid={aclBlockedMsg ? 'browser-acl-blocked-alert' : 'browser-nav-alert'}
  >
    {navStatus}
  </div>
{/if}

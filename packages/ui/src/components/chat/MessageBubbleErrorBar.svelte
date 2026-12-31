<script lang="ts">
  import { t } from '../../lib/i18n/index.svelte';
  import { UiIcon } from '../common';

  interface Props {
    msgId: number;
    streaming: boolean;
    errorMessage?: string;
    canContinue: boolean;
    stopChipLabel?: string;
    effectiveBotId?: number;
    continuing: boolean;
    continueErr: string | null;
    needsAuthAction: boolean;
    onContinue: () => void;
    onOpenAccountSettings?: () => void;
  }

  let {
    msgId,
    streaming,
    errorMessage,
    canContinue,
    stopChipLabel = '',
    effectiveBotId,
    continuing,
    continueErr,
    needsAuthAction,
    onContinue,
    onOpenAccountSettings,
  }: Props = $props();
</script>

{#if errorMessage && !streaming}
  <div class="bf-err-card" role="alert" data-testid="msg-error-card-{msgId}">
    <div class="bf-err-card-head">
      <UiIcon name="alert-circle" size={14} />
      <span>{errorMessage}</span>
    </div>
    <div class="bf-err-card-actions">
      <button
        type="button"
        class="bf-cont-btn"
        data-testid="msg-error-retry-btn-{msgId}"
        disabled={!effectiveBotId || continuing}
        onclick={onContinue}
      >
        {continuing ? t('重试中…') : t('重试')}
      </button>
      {#if needsAuthAction && onOpenAccountSettings}
        <button
          type="button"
          class="bf-err-login-btn"
          data-testid="msg-error-login-btn-{msgId}"
          onclick={onOpenAccountSettings}
        >
          {t('前往登录 / 账号设置')}
        </button>
      {/if}
    </div>
    {#if continueErr}
      <span class="bf-cont-err" role="alert" data-testid="msg-continue-err-{msgId}">
        {continueErr}
      </span>
    {/if}
  </div>
{:else if canContinue}
  <div class="bf-cont-bar">
    <button
      type="button"
      class="bf-cont-btn"
      data-testid="msg-continue-btn-{msgId}"
      disabled={!effectiveBotId || continuing}
      aria-label={effectiveBotId ? t('续跑当前 Bot 生成') : t('缺少目标 Bot，无法续跑')}
      onclick={onContinue}
    >
      {continuing ? t('续跑中…') : t('继续')}
    </button>
    {#if continueErr}
      <span class="bf-cont-err" role="alert" data-testid="msg-continue-err-{msgId}">
        {continueErr}
      </span>
    {/if}
  </div>
{:else if stopChipLabel && !streaming}
  <div class="bf-stop-chip" data-testid="msg-stop-chip-{msgId}">{stopChipLabel}</div>
{/if}

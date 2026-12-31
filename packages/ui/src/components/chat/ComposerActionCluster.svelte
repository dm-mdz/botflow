<script lang="ts">
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { UiIcon } from '../common';
  import ComposerStopButton from './ComposerStopButton.svelte';

  interface Props {
    convId: number;
    botId?: number;
    showQueueBtn: boolean;
    showSendBtn: boolean;
    showStopBtn: boolean;
    isStreamingConv: boolean;
    isBotBusyOtherConv: boolean;
    hasDraftInput: boolean;
    supportsSteer: boolean;
    canSubmit: boolean;
    onQueue: () => void;
    onSend: () => void;
    onStopTurn?: () => void | Promise<void>;
  }

  let {
    convId,
    botId,
    showQueueBtn,
    showSendBtn,
    showStopBtn,
    isStreamingConv,
    isBotBusyOtherConv,
    hasDraftInput,
    supportsSteer,
    canSubmit,
    onQueue,
    onSend,
    onStopTurn,
  }: Props = $props();
</script>

{#if showQueueBtn}
  <button
    type="button"
    class="bf-cp-queue"
    aria-label={isBotBusyOtherConv ? (isEn() ? 'Queue message' : '排队等待执行') : t('本轮后排队')}
    data-testid="composer-queue-btn"
    disabled={!canSubmit}
    onclick={onQueue}
  >
    <UiIcon name="corner-down-left" size={16} />
  </button>
{/if}
{#if showSendBtn}
  <button
    type="button"
    class="bf-cp-send"
    class:is-steer={(isStreamingConv || isBotBusyOtherConv) && hasDraftInput}
    aria-label={isBotBusyOtherConv
      ? (isEn() ? 'Send and interrupt other conversation' : '直接发送并打断其他会话')
      : isStreamingConv
        ? (supportsSteer ? t('立即插队发送') : t('直接发送'))
        : t('发送消息')}
    data-testid="composer-send-btn"
    disabled={!canSubmit}
    onclick={onSend}
  >
    <UiIcon name="arrow-up" size={16} />
  </button>
{/if}
{#if showStopBtn}
  <ComposerStopButton {convId} {botId} {onStopTurn} />
{/if}

<script lang="ts">
  import type { VendorId } from '../../gen/vendors.gen';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { formatExactTimestamp } from '../../stores/minute_clock.svelte';
  import AccountAvatar from '../common/AccountAvatar.svelte';
  import BotAvatar from '../common/BotAvatar.svelte';
  import type { ChatTimelineMsg } from './chat-timeline-merge';

  interface Props {
    msg: ChatTimelineMsg;
    isUser: boolean;
    effectiveBotId?: number;
    botVendor?: VendorId;
    senderName: string;
    timeLabel: string;
    sourceConvTitle?: string;
    sourceConvCrossProj?: string;
    pendingReview: boolean;
    completedAtMs: number;
    completedRelLabel: string;
    onSelectSourceConv?: (convId: number) => void;
  }

  let {
    msg,
    isUser,
    effectiveBotId,
    botVendor,
    senderName,
    timeLabel,
    sourceConvTitle,
    sourceConvCrossProj,
    pendingReview,
    completedAtMs,
    completedRelLabel,
    onSelectSourceConv,
  }: Props = $props();
</script>

<div class="bf-bubble-meta">
  {#if !isUser}
    <BotAvatar
      botId={effectiveBotId}
      name={senderName}
      vendor={botVendor}
      size={20}
      animated={false}
      showStatus={false}
    />
  {:else}
    <AccountAvatar size={20} animated={false} />
  {/if}
  <span class="bf-sender">{senderName}</span>
  <span class="bf-time">{timeLabel}</span>
  {#if isUser && msg.steered}
    <span class="bf-steered-tag" data-testid="msg-steered-tag">{t('已插队')}</span>
  {/if}
  {#if sourceConvTitle}
    <button
      type="button"
      class="bf-source-conv"
      data-testid="msg-source-conv-{msg.id}"
      aria-label={isEn()
        ? `Open thread: ${sourceConvTitle}${sourceConvCrossProj ? ` (${sourceConvCrossProj})` : ''}`
        : `查看会话：${sourceConvTitle}${sourceConvCrossProj ? `（${sourceConvCrossProj}）` : ''}`}
      onclick={() => onSelectSourceConv?.(msg.convId)}
    >
      {sourceConvTitle}{#if sourceConvCrossProj} · {sourceConvCrossProj}{/if} ›
    </button>
  {/if}
  {#if !msg.streaming}
    {#if msg.cancelled}
      <span class="bf-aborted-tag" data-testid="msg-cancelled-tag">{isEn() ? 'Cancelled' : '已取消'}</span>
    {:else if msg.errorMessage}
      <span class="bf-error-tag" data-testid="msg-error-tag">{isEn() ? 'Error' : '执行出错'}</span>
    {:else if msg.aborted || msg.status === 'FAILED'}
      <span class="bf-aborted-tag">{isEn() ? 'Aborted' : '已中断'}</span>
    {:else if completedRelLabel}
      <span
        class="bf-completed-rel"
        class:is-pending={pendingReview}
        data-testid="msg-completed-rel-{msg.id}"
        title={formatExactTimestamp(completedAtMs)}
      >
        {completedRelLabel}
      </span>
    {/if}
  {/if}
</div>

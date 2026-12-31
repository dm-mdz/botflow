<script lang="ts">
  import { t } from '../../lib/i18n/index.svelte';
  import { formatExactTimestamp } from '../../bindings/minute_clock.svelte';
  import { UiIcon } from '../common';
  import { resolveReactionDef } from '../common';

  interface Props {
    msgId: number;
    compact?: boolean;
    rowKeyId?: number | string;
    isUser: boolean;
    isRightAligned: boolean;
    streaming: boolean;
    isSystemNotice: boolean;
    effectiveBotId?: number;
    continuing: boolean;
    copiedJustNow: boolean;
    pendingReview: boolean;
    completedAtMs: number;
    completedRelLabel: string;
    reactionEntries: Array<[string, number]>;
    onQuickCopy: () => void;
    onReply: () => void;
    onContinue: () => void;
    onToggleReaction: (reactionKey: string) => void;
  }

  let {
    msgId,
    compact = false,
    rowKeyId,
    isUser,
    isRightAligned,
    streaming,
    isSystemNotice,
    effectiveBotId,
    continuing,
    copiedJustNow,
    pendingReview,
    completedAtMs,
    completedRelLabel,
    reactionEntries,
    onQuickCopy,
    onReply,
    onContinue,
    onToggleReaction,
  }: Props = $props();
  const actionKey = $derived(rowKeyId ?? msgId);
</script>

{#if !streaming && !isSystemNotice}
  <div class="bf-bubble-footer" class:is-user={isRightAligned}>
    {#if !isUser && completedRelLabel}
      <span
        class="bf-completed-rel bf-completed-rel-bottom"
        class:is-pending={pendingReview}
        data-testid="msg-completed-rel-bottom-{msgId}"
        title={formatExactTimestamp(completedAtMs)}
      >
        {completedRelLabel}
      </span>
    {/if}
    <div class="bf-bubble-actions" data-testid={compact ? `phone-msg-actions-${actionKey}` : `msg-quick-actions-${msgId}`}>
      <button
        type="button"
        class="bf-qa-btn"
        class:is-copied={copiedJustNow}
        data-testid={compact ? `phone-msg-copy-${actionKey}` : `msg-quick-copy-${msgId}`}
        title={t('复制')}
        aria-label={copiedJustNow ? t('已复制') : t('复制')}
        onclick={onQuickCopy}
      >
        <UiIcon name={copiedJustNow ? 'check' : 'copy'} size={14} />
        <span>{copiedJustNow ? t('已复制') : t('复制')}</span>
      </button>
      <button
        type="button"
        class="bf-qa-btn"
        data-testid={compact ? `phone-msg-quote-${actionKey}` : `msg-quick-reply-${msgId}`}
        title={t('引用')}
        aria-label={t('引用')}
        onclick={onReply}
      >
        <UiIcon name="quote" size={14} />
        <span>{t('引用')}</span>
      </button>
      {#if !isUser && effectiveBotId}
        <button
          type="button"
          class="bf-qa-btn"
          data-testid={compact ? `phone-msg-retry-${actionKey}` : `msg-quick-regen-${msgId}`}
          disabled={continuing}
          title={t('重试')}
          aria-label={t('重试')}
          onclick={onContinue}
        >
          <UiIcon name="refresh" size={14} />
          <span>{continuing ? t('生成中…') : t('重试')}</span>
        </button>
      {/if}
    </div>
  </div>
{/if}

{#if reactionEntries.length > 0}
  <div class="bf-reactions" data-testid="msg-reactions-{msgId}">
    {#each reactionEntries as [reactionKey, count] (reactionKey)}
      {@const reactionDef = resolveReactionDef(reactionKey)}
      <button
        type="button"
        class="bf-react-pill"
        data-reaction={reactionKey}
        aria-label={reactionDef ? `${t(reactionDef.label)} ${count}` : `${reactionKey} ${count}`}
        title={reactionDef ? t(reactionDef.label) : reactionKey}
        onclick={() => onToggleReaction(reactionKey)}
      >
        {#if reactionDef}
          <UiIcon name={reactionDef.icon} size={13} />
        {:else}
          <UiIcon name="sparkles" size={13} />
        {/if}
        <span>{count}</span>
      </button>
    {/each}
  </div>
{/if}

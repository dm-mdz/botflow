<script lang="ts">
  import { t } from '../../lib/i18n/index.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import { scrollToAndHighlightMessage } from './MessageQuoteCard.svelte';
  import type { ResolvedMultiQuoteItem } from './message-quote-helpers';

  interface Props {
    quotes: readonly ResolvedMultiQuoteItem[];
    testId?: string;
    onJumpToMessage?: (msgId: number, unloaded?: boolean) => void;
  }

  let { quotes, testId, onJumpToMessage }: Props = $props();
  let expanded = $state(false);
  const firstQuote = $derived(quotes[0]);
  const extraCount = $derived(Math.max(0, quotes.length - 1));

  function handleJump(item: ResolvedMultiQuoteItem): void {
    if (onJumpToMessage) onJumpToMessage(item.msgId, item.unloaded);
    else scrollToAndHighlightMessage(item.msgId);
  }
</script>

<div class="bf-mmq" data-testid={testId}>
  <button
    type="button"
    class="bf-mmq-head"
    aria-expanded={expanded}
    data-testid={testId ? `${testId}-toggle` : undefined}
    onclick={() => (expanded = !expanded)}
  >
    <span class="bf-mmq-top">
      <span class="bf-mmq-title">{t('回复 {count} 条消息', { count: quotes.length })}</span>
      {#if !expanded && extraCount > 0}
        <span class="bf-mmq-more">+{extraCount}</span>
      {/if}
      <span class="bf-mmq-chev" aria-hidden="true">
        <UiIcon name={expanded ? 'chevron-down' : 'chevron-right'} size={12} />
      </span>
    </span>
    {#if !expanded && firstQuote}
      <span class="bf-mmq-preview">{firstQuote.snippet || firstQuote.sender}</span>
    {/if}
  </button>

  {#if expanded}
    <div class="bf-mmq-list" data-testid={testId ? `${testId}-list` : undefined}>
      {#each quotes as item (item.msgId)}
        <button
          type="button"
          class="bf-mmq-item"
          data-testid="msg-multi-quote-item-{item.msgId}"
          title={t('跳转到原消息')}
          onclick={() => handleJump(item)}
        >
          {#if item.sender}<span class="bf-mmq-sender">{item.sender}</span>{/if}
          <span class="bf-mmq-snip" class:is-unloaded={item.unloaded}>{item.snippet}</span>
        </button>
      {/each}
    </div>
  {/if}
</div>

<style>
  .bf-mmq { width: 100%; max-width: min(560px, 100%); margin-bottom: 6px; border-left: 2.5px solid var(--color-accent); border-radius: 0 var(--radius-sm) var(--radius-sm) 0; background: color-mix(in srgb, var(--color-surface-elevated) 84%, transparent); overflow: hidden; }
  .bf-mmq-head { width: 100%; display: flex; flex-direction: column; gap: 2px; padding: 5px 10px; border: none; background: transparent; color: var(--color-text-secondary); text-align: left; cursor: pointer; font-size: 0.74rem; line-height: 1.4; }
  .bf-mmq-head:hover { background: var(--color-surface-hover); }
  .bf-mmq-top { display: flex; align-items: center; gap: 6px; }
  .bf-mmq-title { font-weight: 600; font-size: 0.72rem; }
  .bf-mmq-more { padding: 0 5px; border-radius: var(--radius-pill); background: var(--color-surface-card); border: 1px solid var(--color-border-subtle); font-size: 0.66rem; color: var(--color-text-muted); }
  .bf-mmq-chev { margin-left: auto; display: inline-flex; color: var(--color-text-muted); }
  .bf-mmq-preview { color: var(--color-text-muted); overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
  .bf-mmq-list { display: flex; flex-direction: column; border-top: 1px solid var(--color-border-subtle); }
  .bf-mmq-item { display: flex; align-items: baseline; gap: 6px; padding: 5px 10px; border: none; border-bottom: 1px solid color-mix(in srgb, var(--color-border-subtle) 55%, transparent); background: transparent; color: var(--color-text-secondary); text-align: left; font-size: 0.74rem; cursor: pointer; }
  .bf-mmq-item:last-child { border-bottom: none; }
  .bf-mmq-item:hover { background: var(--color-surface-hover); }
  .bf-mmq-sender { font-weight: 600; font-size: 0.7rem; flex-shrink: 0; }
  .bf-mmq-snip { color: var(--color-text-muted); overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
  .bf-mmq-snip.is-unloaded { font-family: var(--font-mono); color: var(--color-accent); }
</style>

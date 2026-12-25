<script lang="ts">
  import { t } from '../../lib/i18n/index.svelte';
  import type { DraftReplyTo } from '../../stores/drafts.svelte';
  import UiIcon from '../common/UiIcon.svelte';

  interface Props {
    replyTo?: DraftReplyTo | null;
    quotes?: readonly DraftReplyTo[];
    onClear: () => void;
    onRemove?: (index: number) => void;
    onJump?: (msgId: number) => void;
  }

  let { replyTo, quotes, onClear, onRemove, onJump }: Props = $props();

  const items = $derived<readonly DraftReplyTo[]>(
    quotes && quotes.length > 0 ? quotes : replyTo ? [replyTo] : [],
  );
  const singleItem = $derived(items.length === 1 ? items[0] : null);

  function handleJump(item: DraftReplyTo): void {
    if (item.msgId > 0 && onJump) onJump(item.msgId);
  }
</script>

{#if singleItem}
  <div
    class="bf-cp-quote"
    role="region"
    aria-label={t('回复 {sender}', { sender: singleItem.sender || 'Bot' })}
    data-testid="composer-quote-bar"
    data-reply-msg-id={singleItem.msgId}
    data-quote-count="1"
  >
    {#if singleItem.msgId > 0 && onJump}
      <button
        type="button"
        class="bf-cp-quote-main is-clickable"
        title={t('跳转到原消息')}
        onclick={() => handleJump(singleItem)}
      >
        <span class="bf-cp-quote-ico" aria-hidden="true">
          <UiIcon name={singleItem.isPartial ? 'quote' : 'reply'} size={13} />
        </span>
        <span class="bf-cp-quote-sender">{singleItem.sender}</span>
        {#if singleItem.snippet}
          <span class="bf-cp-quote-snippet" title={singleItem.snippet}>{singleItem.snippet}</span>
        {/if}
      </button>
    {:else}
      <span class="bf-cp-quote-ico" aria-hidden="true">
        <UiIcon name={singleItem.isPartial ? 'quote' : 'reply'} size={13} />
      </span>
      <span class="bf-cp-quote-sender">{singleItem.sender}</span>
      {#if singleItem.snippet}
        <span class="bf-cp-quote-snippet" title={singleItem.snippet}>{singleItem.snippet}</span>
      {/if}
    {/if}
    <button
      type="button"
      class="bf-cp-quote-close"
      title={t('取消引用')}
      aria-label={t('取消引用')}
      data-testid="composer-quote-clear"
      onclick={onClear}
    >
      <UiIcon name="x" size={13} />
    </button>
  </div>
{:else if items.length >= 2}
  <div
    class="bf-cp-quote-stack"
    role="region"
    aria-label={t('引用 {count} 处片段', { count: items.length })}
    data-testid="composer-quote-bar"
    data-reply-msg-id={items[0]?.msgId}
    data-quote-count={items.length}
  >
    <div class="bf-cp-quote-stack-head">
      <span class="bf-cp-quote-ico" aria-hidden="true">
        <UiIcon name="quote" size={12} />
      </span>
      <span class="bf-cp-quote-stack-title">
        {t('引用 {count} 处片段', { count: items.length })}
      </span>
      <button
        type="button"
        class="bf-cp-quote-close"
        title={t('取消引用')}
        aria-label={t('取消引用')}
        data-testid="composer-quote-clear"
        onclick={onClear}
      >
        <UiIcon name="x" size={13} />
      </button>
    </div>
    <div class="bf-cp-quote-stack-list">
      {#each items as item, idx (`${item.msgId}:${idx}:${item.snippet.slice(0, 24)}`)}
        <div
          class="bf-cp-quote-item"
          data-testid="composer-quote-item-{idx}"
          data-reply-msg-id={item.msgId}
        >
          {#if item.msgId > 0 && onJump}
            <button
              type="button"
              class="bf-cp-quote-main is-clickable"
              title={t('跳转到原消息')}
              onclick={() => handleJump(item)}
            >
              <span class="bf-cp-quote-sender">{item.sender}</span>
              {#if item.snippet}
                <span class="bf-cp-quote-snippet" title={item.snippet}>{item.snippet}</span>
              {/if}
            </button>
          {:else}
            <div class="bf-cp-quote-main">
              <span class="bf-cp-quote-sender">{item.sender}</span>
              {#if item.snippet}
                <span class="bf-cp-quote-snippet" title={item.snippet}>{item.snippet}</span>
              {/if}
            </div>
          {/if}
          {#if onRemove}
            <button
              type="button"
              class="bf-cp-quote-close"
              title={t('移除此引用')}
              aria-label={t('移除此引用')}
              data-testid="composer-quote-remove-{idx}"
              onclick={() => onRemove(idx)}
            >
              <UiIcon name="x" size={12} />
            </button>
          {/if}
        </div>
      {/each}
    </div>
  </div>
{/if}

<style>
  .bf-cp-quote {
    display: flex;
    align-items: center;
    gap: 6px;
    min-width: 0;
    padding: 5px 8px 5px 10px;
    border-left: 3px solid var(--color-accent);
    border-radius: 0 var(--radius-sm) var(--radius-sm) 0;
    background: var(--color-surface-elevated);
    font-size: 0.76rem;
    line-height: 1.35;
  }

  .bf-cp-quote-stack {
    display: flex;
    flex-direction: column;
    gap: 3px;
    min-width: 0;
    padding: 5px 8px 5px 10px;
    border-left: 3px solid var(--color-accent);
    border-radius: 0 var(--radius-sm) var(--radius-sm) 0;
    background: var(--color-surface-elevated);
    font-size: 0.75rem;
    line-height: 1.35;
  }

  .bf-cp-quote-stack-head {
    display: flex;
    align-items: center;
    gap: 6px;
  }

  .bf-cp-quote-stack-title {
    flex: 1;
    font-size: 0.72rem;
    font-weight: 600;
    color: var(--color-text-secondary);
  }

  .bf-cp-quote-stack-list {
    display: flex;
    flex-direction: column;
    gap: 3px;
    max-height: 108px;
    overflow-y: auto;
  }

  .bf-cp-quote-item {
    display: flex;
    align-items: center;
    gap: 6px;
    min-width: 0;
    padding-top: 2px;
    border-top: 1px solid color-mix(in srgb, var(--color-border-subtle) 65%, transparent);
  }

  .bf-cp-quote-main {
    display: flex;
    align-items: center;
    gap: 6px;
    flex: 1;
    min-width: 0;
    padding: 0;
    border: none;
    background: transparent;
    color: inherit;
    font: inherit;
    text-align: left;
  }

  .bf-cp-quote-main.is-clickable {
    cursor: pointer;
  }

  .bf-cp-quote-main.is-clickable:hover .bf-cp-quote-snippet {
    color: var(--color-text-primary);
  }

  .bf-cp-quote-ico {
    display: inline-flex;
    align-items: center;
    color: var(--color-accent);
    flex-shrink: 0;
  }

  .bf-cp-quote-sender {
    font-weight: 600;
    color: var(--color-text-primary);
    white-space: nowrap;
    flex-shrink: 0;
    max-width: 140px;
    overflow: hidden;
    text-overflow: ellipsis;
  }

  .bf-cp-quote-snippet {
    flex: 1;
    min-width: 0;
    color: var(--color-text-muted);
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
  }

  .bf-cp-quote-close {
    width: 22px;
    height: 22px;
    padding: 0;
    border: none;
    border-radius: var(--radius-sm);
    background: transparent;
    color: var(--color-text-muted);
    display: inline-flex;
    align-items: center;
    justify-content: center;
    cursor: pointer;
    flex-shrink: 0;
    transition:
      background 0.12s ease,
      color 0.12s ease;
  }

  .bf-cp-quote-close:hover {
    background: var(--color-surface-hover);
    color: var(--color-text-primary);
  }
</style>

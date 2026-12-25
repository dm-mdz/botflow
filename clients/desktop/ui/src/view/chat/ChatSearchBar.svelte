<script lang="ts">
  import { t } from '../../lib/i18n/index.svelte';
  import { chatStore, type ChatMessage } from '../../stores/chat.svelte';
  import { workspaceStore } from '../../stores/workspace.svelte';
  import UiIcon from '../common/UiIcon.svelte';

  interface Props {
    open: boolean;
    convId: number;
    onClose: () => void;
    onJumpMessage: (msg: ChatMessage) => void;
  }

  let { open, convId, onClose, onJumpMessage }: Props = $props();

  let query = $state('');
  let searching = $state(false);
  let searchedOnce = $state(false);
  let searchErr = $state<string | null>(null);
  let activeHitIdx = $state(0);
  let inputEl: HTMLInputElement | undefined = $state();
  let lastConvId = 0;

  const results = $derived(chatStore.searchResults);

  $effect(() => {
    if (convId !== lastConvId) {
      lastConvId = convId;
      query = '';
      searchedOnce = false;
      searchErr = null;
      activeHitIdx = 0;
      chatStore.clearSearch();
    }
  });

  $effect(() => {
    if (open) {
      queueMicrotask(() => {
        inputEl?.focus();
        inputEl?.select();
      });
    } else {
      searchErr = null;
      searchedOnce = false;
      activeHitIdx = 0;
    }
  });

  async function runSearch(ev?: SubmitEvent): Promise<void> {
    ev?.preventDefault();
    const trimmed = query.trim();
    searchErr = null;
    if (!trimmed) {
      searchedOnce = false;
      activeHitIdx = 0;
      chatStore.clearSearch();
      return;
    }
    if (!convId || convId <= 0) return;
    searching = true;
    try {
      const hits = await chatStore.searchHistory(convId, trimmed);
      searchedOnce = true;
      activeHitIdx = 0;
      if (hits.length > 0) {
        onJumpMessage(hits[0]!);
      }
    } catch (err) {
      searchErr = err instanceof Error ? err.message : t('搜索历史消息失败');
    } finally {
      searching = false;
    }
  }

  function stepHit(delta: -1 | 1): void {
    if (results.length === 0) return;
    activeHitIdx = (activeHitIdx + delta + results.length) % results.length;
    onJumpMessage(results[activeHitIdx]!);
  }

  function handleSelectHit(msg: ChatMessage, idx: number): void {
    activeHitIdx = idx;
    onJumpMessage(msg);
  }

  function handleClose(): void {
    query = '';
    searchedOnce = false;
    searchErr = null;
    activeHitIdx = 0;
    chatStore.clearSearch();
    onClose();
  }

  function handleKeydown(ev: KeyboardEvent): void {
    if (ev.key === 'Escape') {
      ev.preventDefault();
      handleClose();
    }
  }

  function senderLabel(msg: ChatMessage): string {
    if (msg.senderRole === 'user') return t('我');
    if (msg.senderBotId) return workspaceStore.getBot(msg.senderBotId)?.name ?? `Bot #${msg.senderBotId}`;
    return msg.senderRole === 'system' ? t('系统') : 'Bot';
  }

  function formatSnippet(content: string): string {
    const flat = content.replace(/\s+/g, ' ').trim();
    return flat.length > 110 ? `${flat.slice(0, 110)}…` : flat;
  }
</script>

{#if open}
  <div class="bf-csb" role="search" aria-label={t('搜索当前会话消息')} data-testid="chat-search-bar">
    <form class="bf-csb-row" onsubmit={runSearch}>
      <span class="bf-csb-ico" aria-hidden="true"><UiIcon name="search" size={14} /></span>
      <input
        bind:this={inputEl}
        type="text"
        class="bf-csb-in"
        placeholder={t('搜索当前会话历史消息（Enter 搜索 · Esc 关闭）')}
        bind:value={query}
        onkeydown={handleKeydown}
        data-testid="chat-search-input"
      />
      {#if searchedOnce && !searching}
        <span class="bf-csb-cnt" data-testid="chat-search-count">
          {results.length > 0 ? `${activeHitIdx + 1}/${results.length}` : t('0 条')}
        </span>
      {/if}
      <button
        type="submit"
        class="bf-csb-btn"
        disabled={searching || !query.trim()}
        data-testid="chat-search-submit"
      >
        {searching ? t('搜索中…') : t('搜索')}
      </button>
      {#if results.length > 1}
        <button
          type="button"
          class="bf-csb-ib"
          title={t('上一条匹配')}
          aria-label={t('上一条匹配')}
          data-testid="chat-search-prev"
          onclick={() => stepHit(-1)}
        >
          <UiIcon name="arrow-left" size={13} />
        </button>
        <button
          type="button"
          class="bf-csb-ib"
          title={t('下一条匹配')}
          aria-label={t('下一条匹配')}
          data-testid="chat-search-next"
          onclick={() => stepHit(1)}
        >
          <UiIcon name="arrow-right" size={13} />
        </button>
      {/if}
      <button
        type="button"
        class="bf-csb-ib"
        title={t('关闭搜索 (Esc)')}
        aria-label={t('关闭搜索')}
        data-testid="chat-search-close"
        onclick={handleClose}
      >
        <UiIcon name="x" size={14} />
      </button>
    </form>

    {#if searchErr}
      <div class="bf-csb-msg is-err" role="alert" data-testid="chat-search-error">{searchErr}</div>
    {:else if searchedOnce && results.length === 0}
      <div class="bf-csb-msg" data-testid="chat-search-empty">{t('当前会话中未找到匹配消息')}</div>
    {:else if results.length > 0}
      <ul class="bf-csb-list" data-testid="chat-search-results">
        {#each results as hit, idx (hit.id || `${hit.convSeq}-${idx}`)}
          <li>
            <button
              type="button"
              class="bf-csb-hit"
              class:is-active={idx === activeHitIdx}
              data-testid="chat-search-result-{hit.id}"
              onclick={() => handleSelectHit(hit, idx)}
            >
              <span class="bf-csb-who">{senderLabel(hit)}</span>
              <span class="bf-csb-txt">{formatSnippet(hit.content)}</span>
            </button>
          </li>
        {/each}
      </ul>
    {/if}
  </div>
{/if}

<style>
  .bf-csb {
    display: flex;
    flex-direction: column;
    gap: 6px;
    padding: 8px 16px;
    border-bottom: 1px solid var(--color-border-subtle);
    background: var(--color-surface-elevated);
  }
  .bf-csb-row {
    display: flex;
    align-items: center;
    gap: 6px;
  }
  .bf-csb-ico {
    display: inline-flex;
    color: var(--color-text-muted);
    flex-shrink: 0;
  }
  .bf-csb-in {
    flex: 1;
    min-width: 0;
    height: 28px;
    padding: 0 8px;
    border-radius: var(--radius-sm);
    border: 1px solid var(--color-border-subtle);
    background: var(--color-surface-card);
    color: var(--color-text-primary);
    font-size: 0.8rem;
  }
  .bf-csb-in:focus {
    outline: none;
    border-color: var(--color-accent);
  }
  .bf-csb-cnt {
    font-size: 0.74rem;
    color: var(--color-text-muted);
    font-family: var(--font-mono);
    white-space: nowrap;
  }
  .bf-csb-btn {
    height: 28px;
    padding: 0 10px;
    border-radius: var(--radius-sm);
    border: 1px solid var(--color-border-subtle);
    background: var(--color-surface-card);
    color: var(--color-text-primary);
    font-size: 0.76rem;
    cursor: pointer;
    white-space: nowrap;
  }
  .bf-csb-btn:disabled {
    opacity: 0.55;
    cursor: not-allowed;
  }
  .bf-csb-ib {
    width: 28px;
    height: 28px;
    display: inline-flex;
    align-items: center;
    justify-content: center;
    border-radius: var(--radius-sm);
    border: 1px solid transparent;
    background: transparent;
    color: var(--color-text-secondary);
    cursor: pointer;
    flex-shrink: 0;
  }
  .bf-csb-ib:hover {
    background: var(--color-surface-hover);
    color: var(--color-text-primary);
  }
  .bf-csb-msg {
    font-size: 0.76rem;
    color: var(--color-text-muted);
  }
  .bf-csb-msg.is-err {
    color: var(--color-danger);
  }
  .bf-csb-list {
    list-style: none;
    margin: 0;
    padding: 0;
    max-height: 168px;
    overflow-y: auto;
    display: flex;
    flex-direction: column;
    gap: 2px;
  }
  .bf-csb-hit {
    width: 100%;
    display: flex;
    align-items: baseline;
    gap: 8px;
    padding: 5px 8px;
    border-radius: var(--radius-sm);
    border: 1px solid transparent;
    background: transparent;
    color: var(--color-text-primary);
    font-size: 0.78rem;
    text-align: left;
    cursor: pointer;
  }
  .bf-csb-hit:hover {
    background: var(--color-surface-hover);
  }
  .bf-csb-hit.is-active {
    background: var(--color-surface-active);
    border-color: var(--color-border-subtle);
  }
  .bf-csb-who {
    font-size: 0.72rem;
    font-weight: 600;
    color: var(--color-text-secondary);
    flex-shrink: 0;
  }
  .bf-csb-txt {
    min-width: 0;
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
    color: var(--color-text-muted);
  }
</style>

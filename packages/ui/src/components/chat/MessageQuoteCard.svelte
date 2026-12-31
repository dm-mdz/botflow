<script module lang="ts">
  export interface ResolvedMessageQuote {
    msgId?: number;
    sender: string;
    snippet: string;
  }

  const LEGACY_QUOTE_RE = /^>\s*([^:\n：]{1,40})[:：]\s*([^\n]+)(?:\r?\n\r?\n|\r?\n)([\s\S]*)$/;
  const LEGACY_QUOTE_ONLY_RE = /^>\s*([^:\n：]{1,40})[:：]\s*([^\n]+)\s*$/;

  export function formatQuoteSnippet(content: string, maxLen = 84): string {
    const firstLine = (content || '')
      .split(/\r?\n/)
      .map((s) => s.trim())
      .find((s) => s.length > 0 && !s.startsWith('> '));
    const fallback =
      firstLine ||
      (content || '')
        .split(/\r?\n/)
        .map((s) => s.trim())
        .find((s) => s.length > 0) ||
      '';
    if (!fallback) return '';
    return fallback.length > maxLen ? `${fallback.slice(0, maxLen)}…` : fallback;
  }

  export function parseLegacyQuotedContent(content: string): {
    quote: { sender: string; snippet: string } | null;
    body: string;
  } {
    if (!content || !content.startsWith('>')) {
      return { quote: null, body: content };
    }
    const withBody = LEGACY_QUOTE_RE.exec(content);
    if (withBody && withBody[1] && withBody[2]) {
      return {
        quote: {
          sender: withBody[1].trim(),
          snippet: withBody[2].trim(),
        },
        body: withBody[3] ?? '',
      };
    }
    const onlyQuote = LEGACY_QUOTE_ONLY_RE.exec(content);
    if (onlyQuote && onlyQuote[1] && onlyQuote[2]) {
      return {
        quote: {
          sender: onlyQuote[1].trim(),
          snippet: onlyQuote[2].trim(),
        },
        body: '',
      };
    }
    return { quote: null, body: content };
  }

  const flashTimers = new WeakMap<HTMLElement, ReturnType<typeof setTimeout>>();

  export function scrollToAndHighlightMessage(msgId: number): boolean {
    if (typeof document === 'undefined' || !msgId || msgId <= 0) return false;
    const target =
      document.querySelector<HTMLElement>(`[data-testid="msg-bubble-${msgId}"]`) ??
      document.querySelector<HTMLElement>(`[data-msg-id="${msgId}"]`);
    if (!target) return false;
    if (typeof target.scrollIntoView === 'function') {
      target.scrollIntoView({ behavior: 'smooth', block: 'center' });
    }
    const prevTimer = flashTimers.get(target);
    if (prevTimer) clearTimeout(prevTimer);
    target.classList.remove('bf-quote-jump-flash');
    void target.offsetWidth;
    target.classList.add('bf-quote-jump-flash');
    const timer = setTimeout(() => {
      target.classList.remove('bf-quote-jump-flash');
      flashTimers.delete(target);
    }, 1600);
    flashTimers.set(target, timer);
    return true;
  }
</script>

<script lang="ts">
  import { t } from '../../lib/i18n/index.svelte';

  interface Props {
    quote: ResolvedMessageQuote;
    testId?: string;
    onJump?: (msgId: number) => void;
  }

  let { quote, testId, onJump }: Props = $props();

  const canJump = $derived(typeof quote.msgId === 'number' && quote.msgId > 0);

  function handleJump(): void {
    if (!canJump || !quote.msgId) return;
    if (onJump) {
      onJump(quote.msgId);
      return;
    }
    scrollToAndHighlightMessage(quote.msgId);
  }
</script>

{#if canJump}
  <button
    type="button"
    class="bf-mq-card is-clickable"
    data-testid={testId}
    data-reply-msg-id={quote.msgId}
    title={t('跳转到原消息')}
    onclick={handleJump}
  >
    {#if quote.sender}
      <span class="bf-mq-sender">{quote.sender}</span>
    {/if}
    {#if quote.snippet}
      <span class="bf-mq-snippet">{quote.snippet}</span>
    {/if}
  </button>
{:else}
  <div class="bf-mq-card" data-testid={testId}>
    {#if quote.sender}
      <span class="bf-mq-sender">{quote.sender}</span>
    {/if}
    {#if quote.snippet}
      <span class="bf-mq-snippet">{quote.snippet}</span>
    {/if}
  </div>
{/if}

<style>
  .bf-mq-card {
    display: flex;
    flex-direction: column;
    align-items: flex-start;
    gap: 2px;
    width: 100%;
    max-width: min(560px, 100%);
    margin-bottom: 6px;
    padding: 5px 10px;
    border: none;
    border-left: 2.5px solid var(--color-accent);
    border-radius: 0 var(--radius-sm) var(--radius-sm) 0;
    background: color-mix(in srgb, var(--color-surface-elevated) 82%, transparent);
    color: var(--color-text-secondary);
    text-align: left;
    font-size: 0.75rem;
    line-height: 1.4;
  }

  .bf-mq-card.is-clickable {
    cursor: pointer;
    transition:
      background 0.14s ease,
      border-color 0.14s ease;
  }

  .bf-mq-card.is-clickable:hover {
    background: var(--color-surface-hover);
  }

  .bf-mq-sender {
    font-weight: 600;
    font-size: 0.72rem;
    color: var(--color-text-secondary);
    max-width: 100%;
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
  }

  .bf-mq-snippet {
    width: 100%;
    color: var(--color-text-muted);
    overflow: hidden;
    text-overflow: ellipsis;
    display: -webkit-box;
    -webkit-line-clamp: 2;
    line-clamp: 2;
    -webkit-box-orient: vertical;
    word-break: break-word;
  }

  :global(.bf-quote-jump-flash) {
    animation: bf-quote-flash-anim 1.5s ease-out;
    border-radius: var(--radius-md);
  }

  @keyframes bf-quote-flash-anim {
    0% {
      background: color-mix(in srgb, var(--color-accent) 20%, transparent);
    }
    30% {
      background: color-mix(in srgb, var(--color-accent) 16%, transparent);
    }
    100% {
      background: transparent;
    }
  }
</style>

<script lang="ts">
  import { copyTextToClipboard } from '../../lib/clipboard';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { isTouchTabletHost } from '../../rpc/host_bridge';
  import { draftsStore } from '../../stores/drafts.svelte';
  import { routerStore } from '../../stores/router.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import {
    attachSelectionQuoteController,
    formatPartialQuoteSnippet,
    getSelectionQuoteShortcutHint,
    type SelectionQuoteTarget,
  } from './selection-quote';
  import { portalNodeToBody } from './voice-wave-meter';

  interface Props {
    containerEl?: HTMLElement | null;
    convId: number;
    disabled?: boolean;
    fallbackSender?: string;
    onQuoted?: (target: SelectionQuoteTarget, snippet: string) => void;
  }

  let {
    containerEl = null,
    convId,
    disabled = false,
    fallbackSender = 'Bot',
    onQuoted,
  }: Props = $props();

  const COPY_CONFIRM_MS = 900;

  let target = $state<SelectionQuoteTarget | null>(null);
  let copyState = $state<'idle' | 'copied' | 'error'>('idle');
  let copyConfirmTimer: ReturnType<typeof setTimeout> | null = null;
  const shortcutHint = getSelectionQuoteShortcutHint();
  const isTouch = $derived(isTouchTabletHost());

  function clearCopyTimer(): void {
    if (copyConfirmTimer !== null) {
      clearTimeout(copyConfirmTimer);
      copyConfirmTimer = null;
    }
  }

  function dismiss(clearDomSelection = false): void {
    clearCopyTimer();
    copyState = 'idle';
    target = null;
    if (clearDomSelection && typeof window !== 'undefined') {
      window.getSelection?.()?.removeAllRanges();
    }
  }

  function preventSelectionCollapse(ev: Event): void {
    ev.preventDefault();
    ev.stopPropagation();
  }

  function commitQuote(hit: SelectionQuoteTarget | null): void {
    if (!hit || disabled) return;
    const snippet = formatPartialQuoteSnippet(hit.selectedText);
    if (!snippet) return;
    draftsStore.addQuote(convId, {
      msgId: hit.msgId,
      sender: hit.senderName || fallbackSender || 'Bot',
      snippet,
      isPartial: true,
    });
    dismiss(true);
    onQuoted?.(hit, snippet);
    if (!isTouchTabletHost() && typeof document !== 'undefined') {
      document.querySelector<HTMLTextAreaElement>('[data-testid="composer-textarea"]')?.focus();
    }
  }

  async function handleCopySelection(hit: SelectionQuoteTarget | null): Promise<void> {
    if (!hit || disabled) return;
    const text = hit.selectedText;
    if (!text) return;
    clearCopyTimer();
    const ok = await copyTextToClipboard(text);
    if (!target || target.selectedText !== text) return;
    if (ok) {
      copyState = 'copied';
      copyConfirmTimer = setTimeout(() => {
        copyConfirmTimer = null;
        dismiss(true);
      }, COPY_CONFIRM_MS);
    } else {
      copyState = 'error';
    }
  }

  $effect(() => {
    void convId;
    clearCopyTimer();
    copyState = 'idle';
    target = null;
  });

  $effect(() => {
    const el = containerEl;
    if (!el || disabled || typeof document === 'undefined' || typeof window === 'undefined') {
      clearCopyTimer();
      copyState = 'idle';
      target = null;
      return;
    }
    const detach = attachSelectionQuoteController({
      containerEl: el,
      isActive: () => !disabled && routerStore.activePane === 'chat',
      getCurrentTarget: () => target,
      onChange: (next) => {
        if (next?.selectedText !== target?.selectedText) {
          clearCopyTimer();
          copyState = 'idle';
        }
        target = next;
      },
      onTriggerShortcut: (hit) => commitQuote(hit),
      onDismiss: () => dismiss(false),
    });
    return () => {
      clearCopyTimer();
      detach();
    };
  });
</script>

{#if target && !disabled}
  <div
    use:portalNodeToBody
    class="bf-sel-quote-pill"
    class:is-above={target.placement === 'above'}
    class:is-touch={isTouch}
    role="toolbar"
    tabindex="-1"
    aria-label={t('局部引用')}
    data-testid="selection-quote-pill"
    style="left: {target.x}px; top: {target.y}px;"
    onmousedown={(ev) => ev.preventDefault()}
    onpointerdown={preventSelectionCollapse}
  >
    <button
      type="button"
      class="bf-sel-quote-btn"
      data-testid="selection-quote-btn"
      title={isTouch ? undefined : `${t('引用')} (${shortcutHint})`}
      aria-label={t('引用')}
      onmousedown={(ev) => ev.preventDefault()}
      onpointerdown={preventSelectionCollapse}
      onclick={(ev) => {
        ev.stopPropagation();
        commitQuote(target);
      }}
    >
      <span class="bf-sel-quote-ico" aria-hidden="true">
        <UiIcon name="quote" size={13} />
      </span>
      <span class="bf-sel-quote-label">{t('引用')}</span>
      {#if !isTouch}
        <kbd class="bf-sel-quote-kbd" data-testid="selection-quote-kbd">{shortcutHint}</kbd>
      {/if}
    </button>
    <span class="bf-sel-quote-sep" aria-hidden="true"></span>
    <button
      type="button"
      class="bf-sel-quote-btn"
      class:is-copied={copyState === 'copied'}
      class:is-error={copyState === 'error'}
      data-testid="selection-copy-btn"
      aria-label={copyState === 'copied' ? t('已复制') : copyState === 'error' ? (isEn() ? 'Copy failed · Retry' : '复制失败 · 重试') : (isEn() ? 'Copy selection' : '复制选中')}
      onmousedown={(ev) => ev.preventDefault()}
      onpointerdown={preventSelectionCollapse}
      onclick={(ev) => {
        ev.stopPropagation();
        void handleCopySelection(target);
      }}
    >
      <span class="bf-sel-quote-ico" aria-hidden="true">
        <UiIcon name={copyState === 'copied' ? 'check' : 'copy'} size={13} />
      </span>
      <span
        class="bf-sel-quote-label"
        data-testid={copyState === 'error' ? 'selection-copy-error' : undefined}
      >
        {copyState === 'copied' ? t('已复制') : copyState === 'error' ? (isEn() ? 'Copy failed · Retry' : '复制失败 · 重试') : (isEn() ? 'Copy selection' : '复制选中')}
      </span>
    </button>
  </div>
{/if}

<style>
  .bf-sel-quote-pill {
    position: fixed;
    z-index: var(--z-popover);
    display: inline-flex;
    align-items: center;
    gap: 2px;
    padding: 3px;
    border-radius: 10px;
    background: var(--color-surface-card);
    border: 1px solid var(--color-border-strong);
    box-shadow: var(--shadow-float, 0 8px 24px rgba(0, 0, 0, 0.14));
    user-select: none;
    -webkit-user-select: none;
    -webkit-touch-callout: none;
    touch-action: manipulation;
    animation: bf-sel-pill-in 0.11s ease-out;
  }

  .bf-sel-quote-sep {
    width: 1px;
    height: 16px;
    background: var(--color-border-subtle);
    flex-shrink: 0;
  }

  .bf-sel-quote-btn {
    display: inline-flex;
    align-items: center;
    gap: 6px;
    padding: 5px 9px;
    border: none;
    border-radius: 7px;
    background: transparent;
    color: var(--color-text-primary);
    font-size: 0.78rem;
    font-weight: 500;
    line-height: 1;
    white-space: nowrap;
    cursor: pointer;
    touch-action: manipulation;
    transition:
      background-color 0.12s ease,
      color 0.12s ease;
  }

  .bf-sel-quote-pill.is-touch .bf-sel-quote-btn {
    min-height: 36px;
    padding: 6px 12px;
  }

  .bf-sel-quote-btn:hover {
    background: var(--color-surface-hover);
  }

  .bf-sel-quote-btn.is-copied {
    color: var(--color-success);
  }

  .bf-sel-quote-btn.is-error {
    color: var(--color-danger);
  }

  .bf-sel-quote-ico {
    display: inline-flex;
    align-items: center;
    color: var(--color-accent);
  }

  .bf-sel-quote-btn.is-copied .bf-sel-quote-ico {
    color: var(--color-success);
  }

  .bf-sel-quote-btn.is-error .bf-sel-quote-ico {
    color: var(--color-danger);
  }

  .bf-sel-quote-kbd {
    font-family: var(--font-mono, ui-monospace, SFMono-Regular, Menlo, monospace);
    font-size: 0.68rem;
    font-weight: 500;
    color: var(--color-text-muted);
    padding: 2px 5px;
    border-radius: 5px;
    background: var(--color-surface-elevated);
    border: 1px solid var(--color-border-subtle);
    line-height: 1.1;
  }

  @keyframes bf-sel-pill-in {
    from {
      opacity: 0;
      transform: translateY(3px) scale(0.98);
    }
    to {
      opacity: 1;
      transform: translateY(0) scale(1);
    }
  }
</style>

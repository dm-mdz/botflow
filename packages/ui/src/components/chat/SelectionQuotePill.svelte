<script lang="ts">
  import { copyTextToClipboard } from '../../lib/clipboard';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { isTouchTabletHost } from '../../app/host_platform_adapter';
  import { draftsStore } from '../../bindings/drafts.svelte';
  import { routerStore } from '../../bindings/router.svelte';
  import { UiIcon } from '../common';
  import {
    attachSelectionQuoteController,
    formatPartialQuoteSnippet,
    getSelectionQuoteShortcutHint,
    type SelectionQuoteTarget,
  } from './selection_quote';
  import { portalNodeToBody } from './voice_wave_meter';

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

  let targetEntry = $state<{ convId: number; value: SelectionQuoteTarget | null }>({ convId: 0, value: null });
  let copyEntry = $state<{ convId: number; value: 'idle' | 'copied' | 'error' }>({ convId: 0, value: 'idle' });
  let copyConfirmTimer: ReturnType<typeof setTimeout> | null = null;
  const shortcutHint = getSelectionQuoteShortcutHint();
  const isTouch = $derived(isTouchTabletHost());
  const target = $derived(!disabled && containerEl && targetEntry.convId === convId ? targetEntry.value : null);
  const copyState = $derived(target && copyEntry.convId === convId ? copyEntry.value : 'idle');

  function resolveClampedTop(rawY: number): number {
    if (typeof document === 'undefined' || typeof getComputedStyle !== 'function') return rawY;
    const safeTop = Number.parseFloat(getComputedStyle(document.documentElement).getPropertyValue('--bf-safe-top')) || 0;
    return safeTop > 0 ? Math.max(rawY, Math.round(safeTop + 8)) : rawY;
  }

  function clearCopyTimer(): void {
    if (copyConfirmTimer !== null) {
      clearTimeout(copyConfirmTimer);
      copyConfirmTimer = null;
    }
  }

  function dismiss(clearDomSelection = false): void {
    clearCopyTimer();
    copyEntry = { convId, value: 'idle' };
    targetEntry = { convId, value: null };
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
      document.querySelector<HTMLTextAreaElement>('[data-testid="composer-textarea"], [data-testid="phone-composer-input"]')?.focus();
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
      copyEntry = { convId, value: 'copied' };
      copyConfirmTimer = setTimeout(() => {
        copyConfirmTimer = null;
        dismiss(true);
      }, COPY_CONFIRM_MS);
    } else {
      copyEntry = { convId, value: 'error' };
    }
  }

  $effect(() => {
    const cid = convId;
    const el = containerEl;
    if (!el || disabled || typeof document === 'undefined' || typeof window === 'undefined') {
      clearCopyTimer();
      return;
    }
    const detach = attachSelectionQuoteController({
      containerEl: el,
      isActive: () => !disabled && routerStore.activePane === 'chat',
      getCurrentTarget: () => (targetEntry.convId === cid ? targetEntry.value : null),
      onChange: (next) => {
        const cur = targetEntry.convId === cid ? targetEntry.value : null;
        if (next?.selectedText !== cur?.selectedText) {
          clearCopyTimer();
          copyEntry = { convId: cid, value: 'idle' };
        }
        targetEntry = { convId: cid, value: next };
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
    style="left: {target.x}px; top: {resolveClampedTop(target.y)}px;"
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
    max-width: calc(100vw - 16px);
    box-sizing: border-box;
    display: inline-flex;
    align-items: center;
    gap: 2px;
    padding: 3px;
    border-radius: 10px;
    background: var(--color-surface-card);
    border: 1px solid var(--color-border-strong);
    box-shadow: var(--shadow-float);
    user-select: none;
    -webkit-user-select: none;
    -webkit-touch-callout: none;
    touch-action: manipulation;
    animation: bf-sel-pill-in 0.11s ease-out;
  }

  :global(html[data-host-platform='ios']) .bf-sel-quote-pill {
    animation: none;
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

  @media (pointer: coarse), (max-width: 760px) {
    .bf-sel-quote-pill .bf-sel-quote-btn {
      min-height: 38px;
      padding: 6px 12px;
    }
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

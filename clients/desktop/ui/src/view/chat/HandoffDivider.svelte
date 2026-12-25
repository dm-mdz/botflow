<script lang="ts">
  import { t } from '../../lib/i18n/index.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import type { ChatTimelineMsg } from './chat-timeline-merge';

  interface Props {
    msg: ChatTimelineMsg;
  }

  let { msg }: Props = $props();
  let expanded = $state(false);

  const meta = $derived(msg.cardMeta?.kind === 'handoff' ? msg.cardMeta : undefined);
  const summaryText = $derived((meta?.summary || msg.content || '').trim());
  const oldSess = $derived((meta?.oldSess || '').trim());
  const newSess = $derived((meta?.newSess || '').trim());

  const reasonLabel = $derived.by(() => {
    const raw = (meta?.reason || '').trim().toLowerCase();
    if (!raw || raw === 'auto') return t('自动交接');
    if (raw.includes('watermark') || raw.includes('context') || raw.includes('pct')) {
      return t('上下文水位达限');
    }
    if (raw.includes('compact')) return t('压缩达上限');
    if (raw.includes('manual') || raw.includes('slash')) return t('手动交接');
    return meta?.reason || t('上下文交接');
  });

  function shortenSess(id: string): string {
    if (id.length <= 14) return id;
    return `${id.slice(0, 6)}…${id.slice(-4)}`;
  }
</script>

<div class="bf-hf-wrap" data-testid="msg-handoff-divider-{msg.id}">
  <div class="bf-hf-line-row">
    <span class="bf-hf-rule" aria-hidden="true"></span>
    <button
      type="button"
      class="bf-hf-pill"
      aria-expanded={expanded}
      data-testid="msg-handoff-toggle-{msg.id}"
      onclick={() => (expanded = !expanded)}
    >
      <span class="bf-hf-label">
        {t('已交接新会话（{reason}）', { reason: reasonLabel })}
      </span>
      <span class="bf-hf-sep" aria-hidden="true">·</span>
      <span class="bf-hf-act">{expanded ? t('收起摘要') : t('查看摘要')}</span>
      <UiIcon name={expanded ? 'chevron-down' : 'chevron-right'} size={12} />
    </button>
    <span class="bf-hf-rule" aria-hidden="true"></span>
  </div>

  {#if expanded}
    <div class="bf-hf-card" data-testid="msg-handoff-summary-{msg.id}">
      {#if oldSess || newSess}
        <div class="bf-hf-sess">
          <span class="bf-hf-sess-lbl">{t('会话切换')}</span>
          <code class="bf-hf-code" title={oldSess}>{shortenSess(oldSess || '—')}</code>
          <span aria-hidden="true">→</span>
          <code class="bf-hf-code" title={newSess}>{shortenSess(newSess || '—')}</code>
        </div>
      {/if}
      <p class="bf-hf-summary">{summaryText || t('暂无交接摘要')}</p>
    </div>
  {/if}
</div>

<style>
  .bf-hf-wrap {
    max-width: 860px;
    width: 100%;
    margin: 6px auto;
    padding: 4px var(--space-6);
    display: flex;
    flex-direction: column;
    gap: 8px;
  }
  .bf-hf-line-row {
    display: flex;
    align-items: center;
    gap: 10px;
  }
  .bf-hf-rule {
    flex: 1;
    height: 1px;
    background: var(--color-border-subtle);
  }
  .bf-hf-pill {
    display: inline-flex;
    align-items: center;
    gap: 5px;
    padding: 3px 10px;
    border-radius: var(--radius-pill);
    border: 1px solid var(--color-border-subtle);
    background: var(--color-surface-elevated);
    color: var(--color-text-muted);
    font-size: 0.72rem;
    cursor: pointer;
    white-space: nowrap;
    transition: border-color 0.14s ease, color 0.14s ease, background 0.14s ease;
  }
  .bf-hf-pill:hover {
    border-color: var(--color-border-strong);
    color: var(--color-text-secondary);
    background: var(--color-surface-hover);
  }
  .bf-hf-sep {
    opacity: 0.55;
  }
  .bf-hf-act {
    color: var(--color-accent);
    font-weight: 500;
  }
  .bf-hf-card {
    padding: 10px 14px;
    border-radius: var(--radius-md);
    border: 1px solid var(--color-border-subtle);
    background: var(--color-surface-elevated);
    color: var(--color-text-secondary);
    font-size: 0.78rem;
    line-height: 1.55;
    display: flex;
    flex-direction: column;
    gap: 6px;
  }
  .bf-hf-sess {
    display: inline-flex;
    align-items: center;
    gap: 6px;
    font-size: 0.7rem;
    color: var(--color-text-muted);
  }
  .bf-hf-code {
    padding: 1px 5px;
    border-radius: var(--radius-sm);
    background: var(--color-surface-card);
    border: 1px solid var(--color-border-subtle);
    font-family: var(--font-mono);
    color: var(--color-text-secondary);
  }
  .bf-hf-summary {
    margin: 0;
    white-space: pre-wrap;
    word-break: break-word;
  }
</style>

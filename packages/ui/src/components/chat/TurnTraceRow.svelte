<script lang="ts">
  import { t } from '../../lib/i18n/index.svelte';
  import { UiIcon } from '../common';
  import MessageTimelineBlocks from './MessageTimelineBlocks.svelte';
  import TurnProcessPanel from './TurnProcessPanel.svelte';
  import type { ChatTimelineMsg } from './chat_timeline_merge';

  interface Props {
    msg: ChatTimelineMsg;
    compact?: boolean;
    workspacePath?: string;
    onOpenExternal?: (url: string) => void;
  }

  let { msg, compact = false, workspacePath = '', onOpenExternal }: Props = $props();
  let expanded = $state(false);

  const stepCount = $derived.by(() => {
    if (msg.traceStepCount && msg.traceStepCount > 0) return msg.traceStepCount;
    const blockTools = (msg.blocks ?? []).filter((b) => b.kind === 'tool').length;
    const rawTools = msg.normalizedTools?.length ?? msg.toolSteps?.length ?? 0;
    return Math.max(blockTools, rawTools);
  });

  const thinkMs = $derived(msg.traceThinkingMs ?? msg.thinkingMs ?? msg.elapsedMs ?? 0);

  const summaryLabel = $derived.by(() => {
    const parts: string[] = [t('阶段过程')];
    if (stepCount > 0) {
      parts.push(t('已完成 {count} 个步骤', { count: stepCount }));
    }
    if (thinkMs > 0) {
      const sec = thinkMs >= 1000 ? `${(thinkMs / 1000).toFixed(thinkMs >= 10000 ? 0 : 1)}s` : `${thinkMs}ms`;
      parts.push(t('思考 {dur}', { dur: sec }));
    }
    if (parts.length === 1) {
      parts.push(t('思考过程'));
    }
    return parts.join(' · ');
  });

  const hasDetail = $derived(
    Boolean(
      (msg.blocks && msg.blocks.length > 0) ||
        (msg.thinking && msg.thinking.trim().length > 0) ||
        (msg.normalizedTools && msg.normalizedTools.length > 0),
    ),
  );
</script>

<div class="bf-tt-wrap" class:is-compact={compact} data-testid="msg-turn-trace-{msg.id}" data-msg-id={msg.id}>
  <button
    type="button"
    class="bf-tt-row"
    aria-expanded={expanded}
    data-testid="msg-turn-trace-toggle-{msg.id}"
    onclick={() => (expanded = !expanded)}
  >
    <span class="bf-tt-dot" aria-hidden="true"></span>
    <span class="bf-tt-label">{summaryLabel}</span>
    <span class="bf-tt-chev" aria-hidden="true">
      <UiIcon name={expanded ? 'chevron-down' : 'chevron-right'} size={12} />
    </span>
  </button>

  {#if expanded}
    <div class="bf-tt-detail" data-testid="msg-turn-trace-detail-{msg.id}">
      {#if msg.blocks && msg.blocks.length > 0}
        <MessageTimelineBlocks
          blocks={msg.blocks}
          status="done"
          updatedAt={msg.createdAtMs}
          elapsedMs={thinkMs || undefined}
          convId={msg.convId}
          {workspacePath}
          {onOpenExternal}
        />
      {:else if hasDetail}
        <TurnProcessPanel
          status="done"
          reasoning={msg.thinking ?? ''}
          toolSteps={msg.normalizedTools ?? []}
          hasContent={false}
          updatedAt={msg.createdAtMs}
          elapsedMs={thinkMs || undefined}
          convId={msg.convId}
          {workspacePath}
        />
      {:else}
        <span class="bf-tt-empty">{t('暂无展开步骤明细')}</span>
      {/if}
    </div>
  {/if}
</div>

<style>
  .bf-tt-wrap {
    max-width: min(860px, 100%);
    width: 100%;
    margin: 2px auto;
    padding: 2px var(--space-6);
    box-sizing: border-box;
    display: flex;
    flex-direction: column;
    gap: 6px;
  }
  .bf-tt-wrap.is-compact {
    max-width: 100%;
    margin: 2px 0;
    padding: 2px 0;
  }
  .bf-tt-row {
    align-self: flex-start;
    display: inline-flex;
    align-items: center;
    gap: 6px;
    padding: 3px 8px 3px 0;
    border-radius: var(--radius-pill);
    border: 1px solid transparent;
    background: transparent;
    color: var(--color-text-muted);
    font-size: 0.72rem;
    line-height: 1.35;
    cursor: pointer;
    transition: background 0.14s ease, color 0.14s ease, border-color 0.14s ease;
  }
  .bf-tt-row:hover {
    background: var(--color-surface-elevated);
    border-color: var(--color-border-subtle);
    color: var(--color-text-secondary);
  }
  .bf-tt-dot {
    width: 6px;
    height: 6px;
    border-radius: 50%;
    background: var(--color-text-muted);
    opacity: 0.65;
    flex-shrink: 0;
  }
  .bf-tt-label {
    white-space: nowrap;
  }
  .bf-tt-chev {
    display: inline-flex;
    align-items: center;
    opacity: 0.75;
  }
  .bf-tt-detail {
    padding: 8px 12px;
    border-left: 2px solid var(--color-border-subtle);
    margin-left: 3px;
    display: flex;
    flex-direction: column;
    gap: 6px;
  }
  .bf-tt-empty {
    font-size: 0.74rem;
    color: var(--color-text-muted);
  }
</style>

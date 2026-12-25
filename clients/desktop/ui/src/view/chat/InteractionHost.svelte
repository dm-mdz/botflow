<script lang="ts">
  import { t } from '../../lib/i18n/index.svelte';
  import {
    interactionRegistry,
    type InteractionHostContext,
    type InteractionReceipt,
    type InteractionRegistry,
    type InteractionRequest,
  } from '../../lib/interaction-registry';
  import { filterConversationPendingItems } from '../../lib/pending-items';
  import type { WorkbenchTab } from '../../stores/router.svelte';
  import { tasksStore } from '../../stores/tasks.svelte';
  import { todosStore } from '../../stores/todos.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import { ensureBuiltinInteractions } from './register-builtin-interactions';

  interface Props {
    projId: number;
    convId: number;
    botId?: number;
    onOpenWorkbenchTab: (tab: WorkbenchTab) => void;
    registry?: InteractionRegistry;
    extraRequests?: InteractionRequest[];
  }

  let {
    projId,
    convId,
    botId,
    onOpenWorkbenchTab,
    registry = interactionRegistry,
    extraRequests = [],
  }: Props = $props();

  let registryTick = $state(0);
  let activeIndex = $state(0);

  $effect(() => {
    ensureBuiltinInteractions(registry);
    return registry.subscribe(() => {
      registryTick += 1;
    });
  });

  const hostContext = $derived<InteractionHostContext>({
    projId,
    convId,
    ...(botId !== undefined ? { botId } : {}),
    onOpenWorkbenchTab,
  });

  const resolvedEntries = $derived.by(() => {
    void registryTick;
    ensureBuiltinInteractions(registry);
    const deduped = filterConversationPendingItems(todosStore.items, tasksStore.decisions, {
      projId,
      convId,
      botId,
    });
    const todoReqs = deduped.todos.map((todo) => registry.normalizeTodo(todo));
    const decisionReqs = deduped.decisions.map((d) => {
      const req = registry.normalizeDecision(d, convId);
      const twinTodo = deduped.twinTodoByDecisionId.get(d.id);
      if (twinTodo?.botName) {
        return { ...req, meta: { ...req.meta, botName: twinTodo.botName } };
      }
      return req;
    });

    const allReqs = [...todoReqs, ...decisionReqs, ...extraRequests];
    return allReqs
      .map((request) => {
        const reg = registry.resolveOrFallback(request.kind);
        return reg ? { request, reg } : null;
      })
      .filter((entry): entry is NonNullable<typeof entry> => entry !== null)
      .sort((a, b) => (a.reg.order ?? 50) - (b.reg.order ?? 50));
  });

  const totalCount = $derived(resolvedEntries.length);
  const safeIndex = $derived(
    totalCount === 0 ? 0 : Math.min(Math.max(activeIndex, 0), totalCount - 1),
  );
  const activeEntry = $derived(resolvedEntries[safeIndex] ?? null);

  $effect(() => {
    if (totalCount === 0) {
      if (activeIndex !== 0) activeIndex = 0;
    } else if (activeIndex >= totalCount) {
      activeIndex = totalCount - 1;
    } else if (activeIndex < 0) {
      activeIndex = 0;
    }
  });

  function goPrev(): void {
    if (totalCount < 2) return;
    activeIndex = (safeIndex - 1 + totalCount) % totalCount;
  }

  function goNext(): void {
    if (totalCount < 2) return;
    activeIndex = (safeIndex + 1) % totalCount;
  }

  async function handleReceipt(
    request: InteractionRequest,
    receipt: InteractionReceipt,
  ): Promise<void> {
    await registry.dispatchReceipt(request, receipt, hostContext);
  }
</script>

{#if activeEntry}
  <div
    class="bf-cards"
    data-testid="chat-approval-dock"
    data-interaction-host="registry"
    data-pending-count={totalCount}
  >
    {#if totalCount >= 2}
      <div class="bf-ic-stepper" data-testid="interaction-stepper">
        <div class="bf-ic-stepper-meta">
          <span class="bf-ic-stepper-badge" data-testid="interaction-stepper-total">
            {t('待处理 {count} 项', { count: totalCount })}
          </span>
          <span class="bf-ic-stepper-kind" data-testid="interaction-stepper-kind">
            {t(activeEntry.reg.label)}
          </span>
        </div>
        <div class="bf-ic-stepper-nav">
          <button
            type="button"
            class="bf-ic-step-btn"
            aria-label={t('上一张')}
            title={t('上一张')}
            data-testid="interaction-stepper-prev"
            onclick={goPrev}
          >
            <UiIcon name="chevron-left" size={12} />
          </button>
          <span class="bf-ic-step-pos" data-testid="interaction-stepper-counter">
            {safeIndex + 1} / {totalCount}
          </span>
          <button
            type="button"
            class="bf-ic-step-btn"
            aria-label={t('下一张')}
            title={t('下一张')}
            data-testid="interaction-stepper-next"
            onclick={goNext}
          >
            <UiIcon name="chevron-right" size={12} />
          </button>
        </div>
      </div>
    {/if}

    {#key activeEntry.request.id}
      {@const CardComponent = activeEntry.reg.component}
      <CardComponent
        request={activeEntry.request}
        context={hostContext}
        onReceipt={(receipt) => handleReceipt(activeEntry.request, receipt)}
      />
    {/key}
  </div>
{/if}

<style>
  .bf-ic-stepper {
    display: flex;
    align-items: center;
    justify-content: space-between;
    gap: 8px;
    padding: 4px 10px;
    border-radius: var(--radius-md);
    background: var(--color-surface-elevated);
    border: 1px solid var(--color-border-subtle);
    font-size: 0.72rem;
    line-height: 1.2;
  }
  .bf-ic-stepper-meta {
    display: inline-flex;
    align-items: center;
    gap: 6px;
    min-width: 0;
  }
  .bf-ic-stepper-badge {
    padding: 1px 7px;
    border-radius: var(--radius-pill);
    background: var(--color-accent-subtle);
    color: var(--color-accent);
    font-weight: 600;
    font-size: 0.68rem;
    white-space: nowrap;
  }
  .bf-ic-stepper-kind {
    color: var(--color-text-secondary);
    font-weight: 500;
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
  }
  .bf-ic-stepper-nav {
    display: inline-flex;
    align-items: center;
    gap: 4px;
    flex-shrink: 0;
  }
  .bf-ic-step-pos {
    min-width: 34px;
    text-align: center;
    font-family: var(--font-mono);
    font-size: 0.7rem;
    font-weight: 600;
    color: var(--color-text-secondary);
  }
  .bf-ic-step-btn {
    width: 22px;
    height: 22px;
    padding: 0;
    border-radius: var(--radius-pill);
    border: 1px solid var(--color-border-subtle);
    background: var(--color-surface-card);
    color: var(--color-text-secondary);
    display: inline-flex;
    align-items: center;
    justify-content: center;
    cursor: pointer;
    transition:
      background-color 0.14s ease,
      border-color 0.14s ease,
      color 0.14s ease;
  }
  .bf-ic-step-btn:hover {
    background: var(--color-surface-hover);
    border-color: var(--color-border-strong);
    color: var(--color-text-primary);
  }
</style>

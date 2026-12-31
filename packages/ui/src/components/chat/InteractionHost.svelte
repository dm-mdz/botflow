<script lang="ts">
  import { resolveInteractionExpiryState } from '../../bindings/actions/chat_rpc_actions';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { getHostClockOffsetMs } from '../../lib/server_clock';
  import {
    interactionRegistry,
    type InteractionHostContext,
    type InteractionReceipt,
    type InteractionRegistry,
    type InteractionRequest,
  } from '../../lib/interaction_registry';
  import { dedupePendingItems, filterConversationPendingItems } from '../../lib/pending_items';
  import type { WorkbenchTab } from '../../bindings/router.svelte';
  import { secondClock } from '../../bindings/second_clock.svelte';
  import { tasksStore } from '../../bindings/tasks.svelte';
  import { todosStore } from '../../bindings/todos.svelte';
  import { UiIcon } from '../common';
  import { VaultAutofillApprovalCard } from '../common';
  import { ensureBuiltinInteractions } from './register_builtin_interactions';

  interface Props {
    projId: number;
    convId: number;
    botId?: number;
    onOpenWorkbenchTab: (tab: WorkbenchTab) => void;
    registry?: InteractionRegistry;
    extraRequests?: InteractionRequest[];
    excludeTodoIds?: ReadonlySet<string>;
    includeAllProjectPending?: boolean;
  }

  let {
    projId,
    convId,
    botId,
    onOpenWorkbenchTab,
    registry = interactionRegistry,
    extraRequests = [],
    excludeTodoIds,
    includeAllProjectPending = false,
  }: Props = $props();

  let registryTick = $state(0);
  let activeIndex = $state(0);
  let userStepSeq = $state(0);
  let lastAppliedStepSeq = -1;
  let clampedIndex = 0;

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
    const liveTodos = todosStore.items.filter((item) => {
      const key = String(item.id);
      if (todosStore.isSettled(key)) return false;
      if (excludeTodoIds && excludeTodoIds.has(key)) return false;
      return true;
    });
    const liveDecisions = tasksStore.decisions.filter((d) => {
      if (d.decisionUid && todosStore.isSettled(d.decisionUid)) return false;
      if (d.m4TodoId && todosStore.isSettled(d.m4TodoId)) return false;
      if (todosStore.isSettled(String(d.id))) return false;
      return true;
    });
    const deduped = includeAllProjectPending
      ? dedupePendingItems(
          liveTodos.filter((t) => projId <= 0 || t.projId === 0 || t.projId === projId),
          liveDecisions.filter((d) => projId <= 0 || d.projId === 0 || d.projId === projId),
        )
      : filterConversationPendingItems(liveTodos, liveDecisions, {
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
  const safeIndex = $derived.by(() => {
    if (totalCount === 0) {
      clampedIndex = 0;
      return 0;
    }
    if (userStepSeq !== lastAppliedStepSeq) {
      lastAppliedStepSeq = userStepSeq;
      clampedIndex = Math.min(Math.max(activeIndex, 0), totalCount - 1);
      return clampedIndex;
    }
    clampedIndex = Math.min(Math.max(clampedIndex, 0), totalCount - 1);
    return clampedIndex;
  });
  const activeEntry = $derived(resolvedEntries[safeIndex] ?? null);
  const activeTodo = $derived(activeEntry?.request.todo);
  const hasActiveExpiry = $derived(Boolean(activeTodo?.expiresMs && activeTodo.expiresMs > 0));

  $effect(() => {
    if (!hasActiveExpiry) return;
    return secondClock.subscribe();
  });

  const serverNowMs = $derived(secondClock.nowMs + getHostClockOffsetMs());
  const activeExpiry = $derived(
    activeTodo?.expiresMs
      ? resolveInteractionExpiryState(
          { id: String(activeTodo.id), expiresMs: activeTodo.expiresMs },
          serverNowMs,
          todosStore.inFlightIds,
        )
      : null,
  );
  const activeContextRows = $derived(activeTodo?.contextRows ?? []);

  function goPrev(): void {
    if (totalCount < 2) return;
    activeIndex = (safeIndex - 1 + totalCount) % totalCount;
    userStepSeq += 1;
  }

  function goNext(): void {
    if (totalCount < 2) return;
    activeIndex = (safeIndex + 1) % totalCount;
    userStepSeq += 1;
  }

  async function handleReceipt(
    request: InteractionRequest,
    receipt: InteractionReceipt,
  ): Promise<void> {
    if (activeExpiry && activeExpiry.status === 'expired') return;
    const lockId = String(request.todo?.id ?? request.id);
    todosStore.markSubmitStart(lockId);
    try {
      await registry.dispatchReceipt(request, receipt, hostContext);
    } finally {
      todosStore.markSubmitEnd(lockId);
    }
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
      {#if activeEntry.request.todo?.vaultGrantCard}
        <VaultAutofillApprovalCard card={activeEntry.request.todo.vaultGrantCard} />
      {:else}
        {@const CardComponent = activeEntry.reg.component}
        {#if activeContextRows.length > 0}
          <dl class="bf-ic-ctx" data-testid="interaction-context-rows">
            {#each activeContextRows as row (row.key)}
              <dt>{row.label}</dt>
              <dd class:is-mono={row.monospace}>{row.value}</dd>
            {/each}
          </dl>
        {/if}
        {#if activeExpiry && activeExpiry.status === 'expired'}
          <div class="bf-ic-expired" data-testid="interaction-expired-banner">
            {isEn() ? 'Interaction request expired' : '该交互请求已超时'}
          </div>
        {/if}
        <CardComponent
          request={activeEntry.request}
          context={hostContext}
          onReceipt={(receipt) => handleReceipt(activeEntry.request, receipt)}
        />
      {/if}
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
  .bf-ic-ctx {
    display: grid;
    grid-template-columns: auto 1fr;
    gap: 3px 10px;
    margin: 0 0 6px;
    padding: 6px 10px;
    border-radius: var(--radius-md);
    background: var(--color-surface-elevated);
    border: 1px solid var(--color-border-subtle);
    font-size: 0.72rem;
  }
  .bf-ic-ctx dt { color: var(--color-text-muted); }
  .bf-ic-ctx dd { margin: 0; color: var(--color-text-primary); word-break: break-all; }
  .bf-ic-ctx dd.is-mono { font-family: var(--font-mono); }
  .bf-ic-expired {
    padding: 5px 10px;
    border-radius: var(--radius-md);
    background: var(--color-surface-elevated);
    color: var(--color-text-muted);
    font-size: 0.74rem;
  }
</style>

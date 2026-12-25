<script lang="ts">
  import { untrack } from 'svelte';
  import { t } from '../../lib/i18n/index.svelte';
  import { dedupePendingItems } from '../../lib/pending-items';
  import { overlayGate } from '../../stores/overlay_gate.svelte';
  import { routerStore } from '../../stores/router.svelte';
  import { tasksStore, type TaskDecision } from '../../stores/tasks.svelte';
  import { todosStore, type TodoId, type TodoItem, type TodoKind } from '../../stores/todos.svelte';
  import { workspaceStore } from '../../stores/workspace.svelte';
  import { dismissAllPopovers } from '../common/popover-dismiss';

  interface Props {
    open?: boolean;
    onClose?: () => void;
    onJumpTodo?: (todo: TodoItem) => void;
    onAnswerTodo?: (todoId: TodoId, answer: string) => void | Promise<void>;
  }

  let { open, onClose, onJumpTodo, onAnswerTodo }: Props = $props();
  let drawerEl: HTMLDivElement | undefined = $state();
  let previousFocus: HTMLElement | null = null;
  let lastReconcileAtMs = 0;

  const DRAWER_RECONCILE_THROTTLE_MS = 1_000;

  const isOpen = $derived(open !== undefined ? open : routerStore.notificationsOpen);
  const deduped = $derived(dedupePendingItems(todosStore.items, tasksStore.decisions));
  const pending = $derived(deduped.todos);
  const extraDecisions = $derived(deduped.decisions);
  const totalCount = $derived(deduped.totalCount);

  function close(): void {
    if (onClose) onClose();
    else routerStore.notificationsOpen = false;
  }

  function kindLabel(kind: TodoKind): string {
    switch (kind) {
      case 'approval':
        return t('审批');
      case 'question':
        return t('询问');
      case 'takeover':
        return t('人工接管');
      case 'secure_store':
        return t('凭据请求');
      case 'decision':
        return t('决策');
    }
  }

  $effect(() => {
    if (!isOpen) return;
    dismissAllPopovers('notification-drawer');
    const release = overlayGate.acquire('drawer:notifications');
    untrack(() => {
      const now = Date.now();
      if (now - lastReconcileAtMs >= DRAWER_RECONCILE_THROTTLE_MS) {
        lastReconcileAtMs = now;
        const targetProjIds = Array.from(
          new Set([
            ...workspaceStore.projects.filter((p) => !p.archived).map((p) => p.id).filter((id) => id > 0),
            ...tasksStore.decisions.filter((d) => d.status === 'OPEN').map((d) => d.projId).filter((id) => id > 0),
          ]),
        );
        void todosStore.refresh().catch(() => undefined);
        if (targetProjIds.length > 0) {
          void tasksStore.refreshDecisions(targetProjIds).catch(() => undefined);
        }
      }
      const cur = typeof document !== 'undefined' ? document.activeElement : null;
      previousFocus = cur instanceof HTMLElement ? cur : null;
      if (cur instanceof HTMLElement && cur !== drawerEl) {
        cur.blur();
      }
      queueMicrotask(() => {
        drawerEl?.focus({ preventScroll: true });
      });
    });
    const onKey = (ev: KeyboardEvent): void => {
      if (ev.key === 'Escape') {
        ev.preventDefault();
        close();
      }
    };
    if (typeof window !== 'undefined') {
      window.addEventListener('keydown', onKey);
    }
    return () => {
      if (typeof window !== 'undefined') {
        window.removeEventListener('keydown', onKey);
      }
      release();
      untrack(() => {
        if (previousFocus && previousFocus.isConnected) {
          previousFocus.focus();
        }
        previousFocus = null;
      });
    };
  });

  function handleBackdropClick(ev: MouseEvent): void {
    if (ev.target === ev.currentTarget) close();
  }

  async function handleAnswer(todo: TodoItem, action: 'allow_once' | 'deny' | 'hand_back'): Promise<void> {
    if (onAnswerTodo) {
      await onAnswerTodo(todo.id, action);
      return;
    }
    await todosStore.answer(todo.id, action).catch(() => undefined);
  }

  function handleJump(todo: TodoItem): void {
    if (onJumpTodo) {
      onJumpTodo(todo);
    } else if (todo.convId > 0) {
      if (todo.projId > 0) routerStore.projId = todo.projId;
      routerStore.convId = todo.convId;
      routerStore.navigate('chat');
    } else if (todo.projId > 0) {
      routerStore.projId = todo.projId;
      routerStore.navigate('tasks');
    }
    close();
  }

  async function handleAnswerDecision(dec: TaskDecision, optValue: string): Promise<void> {
    try {
      await tasksStore.answerDecision(dec.decisionUid || String(dec.id), optValue, '');
      todosStore.removeByDecision({
        decisionId: dec.id,
        decisionUid: dec.decisionUid,
        m4TodoId: dec.m4TodoId,
      });
    } catch {
      // ignore transient error
    }
  }

  function handleJumpDecision(dec: TaskDecision): void {
    if (dec.projId > 0) routerStore.projId = dec.projId;
    if (dec.convId && dec.convId > 0) {
      routerStore.convId = dec.convId;
      routerStore.navigate('chat');
    } else {
      routerStore.navigate('tasks');
    }
    close();
  }
</script>

{#if isOpen}
  <div
    class="bf-nd-backdrop"
    role="presentation"
    onclick={handleBackdropClick}
    data-testid="notification-drawer-backdrop"
  >
    <div
      bind:this={drawerEl}
      class="bf-nd-drawer"
      role="dialog"
      aria-modal="true"
      aria-label={t('未读通知与待办')}
      data-overlay-surface="true"
      data-testid="notification-drawer"
      tabindex="-1"
    >
      <header class="bf-nd-head">
        <div class="bf-nd-title-wrap">
          <h2 class="bf-nd-title">{t('通知中心')}</h2>
          <span class="bf-nd-badge" data-testid="notification-count">{totalCount}</span>
        </div>
        <button type="button" class="bf-nd-close" aria-label={t('关闭通知抽屉')} onclick={close}>
          ×
        </button>
      </header>

      <div class="bf-nd-body">
        {#if totalCount === 0}
          <div class="bf-nd-empty" data-testid="notification-empty">{t('暂无待处理通知')}</div>
        {:else}
          <ul class="bf-nd-list">
            {#each pending as todo (todo.id)}
              <li class="bf-nd-item" data-testid="notification-item-{todo.id}">
                <div class="bf-nd-item-top">
                  <span class="bf-nd-kind bf-kind-{todo.kind}">{kindLabel(todo.kind)}</span>
                  {#if todo.convId === 0}
                    <span class="bf-nd-bg-tag" data-testid="notification-bg-tag-{todo.id}">
                      {t('后台任务')}
                    </span>
                  {/if}
                  {#if todo.botName}
                    <span class="bf-nd-origin">{todo.botName}</span>
                  {/if}
                  {#if todo.vaultKey}
                    <span class="bf-nd-origin">{todo.vaultKey}</span>
                  {/if}
                </div>
                <div class="bf-nd-item-title">{todo.title}</div>
                {#if todo.detail}
                  <div class="bf-nd-item-detail">{todo.detail}</div>
                {/if}
                <div class="bf-nd-ops">
                  {#if todo.kind === 'secure_store'}
                    <button
                      type="button"
                      class="bf-nd-btn bf-nd-primary"
                      data-testid="notification-secure-store-{todo.id}"
                      onclick={() => routerStore.openSecureStoreModal(todo.id)}
                    >
                      {t('前往安全录入凭据')}
                    </button>
                  {:else if todo.structuredOptions && todo.structuredOptions.length > 0 && !todo.multiSelect}
                    {#each todo.structuredOptions.slice(0, 3) as opt (opt.id)}
                      <button
                        type="button"
                        class="bf-nd-btn"
                        class:bf-nd-primary={opt.recommended === true}
                        data-testid="notification-opt-{todo.id}-{opt.id}"
                        onclick={() =>
                          void todosStore
                            .answer(todo.id, 'allow_once', {
                              answerJson: JSON.stringify({
                                selected_ids: [opt.id],
                                free_text: '',
                                action: 'submit',
                              }),
                            })
                            .catch(() => undefined)}
                      >
                        {opt.label}
                      </button>
                    {/each}
                  {:else}
                    <button
                      type="button"
                      class="bf-nd-btn bf-nd-primary"
                      onclick={() =>
                        void handleAnswer(
                          todo,
                          todo.kind === 'takeover' ? 'hand_back' : 'allow_once',
                        )}
                      data-testid="notification-allow-{todo.id}"
                    >
                      {todo.kind === 'takeover' ? t('归还控制权') : t('允许')}
                    </button>
                    <button
                      type="button"
                      class="bf-nd-btn"
                      onclick={() => void handleAnswer(todo, 'deny')}
                      data-testid="notification-deny-{todo.id}"
                    >
                      {todo.kind === 'takeover' ? t('取消') : t('拒绝')}
                    </button>
                  {/if}
                  <button
                    type="button"
                    class="bf-nd-btn"
                    onclick={() => handleJump(todo)}
                    data-testid="notification-jump-{todo.id}"
                  >
                    {todo.convId > 0 ? t('跳转对话') : t('去处理')}
                  </button>
                </div>
              </li>
            {/each}
            {#each extraDecisions as dec (dec.id)}
              <li class="bf-nd-item" data-testid="notification-decision-{dec.id}">
                <div class="bf-nd-item-top">
                  <span class="bf-nd-kind bf-kind-decision">{t('待拍板')}</span>
                  {#if dec.convId === 0}
                    <span class="bf-nd-bg-tag">{t('后台任务')}</span>
                  {/if}
                </div>
                <div class="bf-nd-item-title">{dec.question}</div>
                {#if dec.contextText}
                  <div class="bf-nd-item-detail">{dec.contextText}</div>
                {/if}
                <div class="bf-nd-ops">
                  {#each (dec.structuredOptions ?? []).slice(0, 3) as opt (opt.id)}
                    <button
                      type="button"
                      class="bf-nd-btn"
                      class:bf-nd-primary={opt.recommended === true}
                      data-testid="notification-decision-opt-{dec.id}-{opt.id}"
                      onclick={() => void handleAnswerDecision(dec, opt.id)}
                    >
                      {opt.label}
                    </button>
                  {/each}
                  <button
                    type="button"
                    class="bf-nd-btn"
                    data-testid="notification-decision-jump-{dec.id}"
                    onclick={() => handleJumpDecision(dec)}
                  >
                    {t('去处理')}
                  </button>
                </div>
              </li>
            {/each}
          </ul>
        {/if}
      </div>
    </div>
  </div>
{/if}

<style>
  .bf-nd-backdrop {
    position: fixed;
    inset: 0;
    z-index: var(--z-drawer);
    display: flex;
    justify-content: flex-end;
    background: var(--color-backdrop);
  }
  .bf-nd-drawer {
    width: min(360px, 92vw);
    height: 100%;
    display: flex;
    flex-direction: column;
    background: var(--color-surface-card);
    border-left: 1px solid var(--color-border-subtle);
    box-shadow: var(--shadow-float);
  }
  .bf-nd-head {
    display: flex;
    align-items: center;
    justify-content: space-between;
    padding: var(--space-3) var(--space-4);
    border-bottom: 1px solid var(--color-border-subtle);
  }
  .bf-nd-title-wrap {
    display: flex;
    align-items: center;
    gap: var(--space-2);
  }
  .bf-nd-title {
    margin: 0;
    font-size: 0.94rem;
    font-weight: 600;
  }
  .bf-nd-badge {
    min-width: 20px;
    padding: 1px 6px;
    border-radius: var(--radius-pill);
    background: var(--notif-badge-bg);
    color: var(--notif-badge-fg);
    font-size: 0.72rem;
    text-align: center;
    font-weight: 600;
  }
  .bf-nd-close {
    border: none;
    background: transparent;
    color: var(--color-text-muted);
    font-size: 1.15rem;
    cursor: pointer;
  }
  .bf-nd-body {
    flex: 1;
    overflow-y: auto;
    padding: var(--space-3);
  }
  .bf-nd-empty {
    padding: var(--space-5);
    text-align: center;
    color: var(--color-text-muted);
    font-size: 0.84rem;
  }
  .bf-nd-list {
    list-style: none;
    margin: 0;
    padding: 0;
    display: flex;
    flex-direction: column;
    gap: var(--space-2);
  }
  .bf-nd-item {
    padding: var(--space-3);
    border-radius: var(--radius-md);
    background: var(--notif-unread-bg);
    border: 1px solid var(--color-border-subtle);
    display: flex;
    flex-direction: column;
    gap: var(--space-2);
  }
  .bf-nd-item-top,
  .bf-nd-ops {
    display: flex;
    align-items: center;
    gap: var(--space-2);
    flex-wrap: wrap;
  }
  .bf-nd-kind {
    padding: 1px 6px;
    border-radius: var(--radius-sm);
    font-size: 0.7rem;
    font-weight: 600;
    background: var(--color-accent-subtle);
    color: var(--color-accent);
  }
  .bf-kind-takeover {
    background: var(--color-warning-subtle);
    color: var(--color-warning);
  }
  .bf-kind-secure_store {
    background: var(--color-danger-subtle);
    color: var(--color-danger);
  }
  .bf-nd-origin {
    font-size: 0.72rem;
    font-family: var(--font-mono);
    color: var(--color-text-muted);
  }
  .bf-nd-bg-tag {
    padding: 1px 6px;
    border-radius: var(--radius-sm);
    font-size: 0.68rem;
    font-weight: 600;
    background: var(--color-surface-elevated);
    color: var(--color-text-secondary);
    border: 1px solid var(--color-border-subtle);
  }
  .bf-nd-item-title {
    font-size: 0.84rem;
    color: var(--color-text-primary);
    line-height: 1.45;
  }
  .bf-nd-item-detail {
    font-size: 0.76rem;
    color: var(--color-text-muted);
    line-height: 1.4;
  }
  .bf-nd-btn {
    padding: 4px 10px;
    border-radius: var(--radius-sm);
    border: 1px solid var(--color-border-subtle);
    background: var(--color-surface-card);
    color: var(--color-text-primary);
    font-size: 0.76rem;
    cursor: pointer;
  }
  .bf-nd-primary {
    border: none;
    background: var(--color-accent);
    color: var(--color-text-inverse);
  }
</style>

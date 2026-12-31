<script lang="ts">
  import './notification_drawer.css';
  import { untrack } from 'svelte';
  import { isEn, t } from '../../../lib/i18n/index.svelte';
  import { dedupePendingItems } from '../../../lib/pending_items';
  import { overlayGate } from '../../../bindings/overlay_gate.svelte';
  import { routerStore } from '../../../bindings/router.svelte';
  import { tasksStore, type TaskDecision } from '../../../bindings/tasks.svelte';
  import { todosStore, type TodoId, type TodoItem, type TodoKind } from '../../../bindings/todos.svelte';
  import { workspaceStore } from '../../../bindings/workspace.svelte';
  import { dismissAllPopovers } from '../../../components/common';

  interface Props {
    open?: boolean;
    onClose?: () => void;
    onJumpTodo?: (todo: TodoItem) => void;
    onAnswerTodo?: (todoId: TodoId, answer: string) => void | Promise<void>;
    onOpenApprovals?: () => void;
  }

  let { open, onClose, onJumpTodo, onAnswerTodo, onOpenApprovals }: Props = $props();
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
    } catch (err) {
      // ignore transient error
      void err;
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
  function handleGoApprovals(): void {
    routerStore.tasksViewMode = 'approvals';
    if (onOpenApprovals) {
      onOpenApprovals();
    } else {
      routerStore.openApprovalsCenter();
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
        <div class="bf-nd-head-acts">
          <button
            type="button"
            class="bf-nd-btn"
            data-testid="notification-go-approvals-btn"
            onclick={handleGoApprovals}
          >
            {isEn() ? 'Approvals Center' : '去审批中心'}
          </button>
          <button type="button" class="bf-nd-close" aria-label={t('关闭通知抽屉')} onclick={close}>
            ×
          </button>
        </div>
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

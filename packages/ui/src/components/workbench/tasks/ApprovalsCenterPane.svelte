<script lang="ts">
  import './approvals_center_pane.css';
  import { SvelteSet } from 'svelte/reactivity';
  import { isEn, t } from '../../../lib/i18n/index.svelte';
  import { dedupePendingItems } from '../../../lib/pending_items';
  import {
    approvalSelection,
    focusSelectedApprovalCard,
    formatNotifFallbackMessage,
    resolveApprovalCenterTab,
  } from '../../../app/approval_selection.svelte';
  import { routerStore } from '../../../bindings/router.svelte';
  import { tasksStore, type TaskDecision } from '../../../bindings/tasks.svelte';
  import { todosStore, type TodoItem } from '../../../bindings/todos.svelte';
  import { workspaceStore } from '../../../bindings/workspace.svelte';
  import { attachTouchPullRefresh, PullRefreshIndicator, UiIcon, VaultAutofillApprovalCard, type PullRefreshPhase } from '../../common';
  import SchedulesTab from './SchedulesTab.svelte';

  export type ApprovalsTabId = 'pending' | 'decisions' | 'schedules';

  interface Props {
    projId?: number | null;
    initialTab?: ApprovalsTabId;
    paneVisible?: boolean;
    enablePtr?: boolean;
    portraitMode?: boolean;
    onOpenTakeover?: (todo: TodoItem) => void;
  }

  let { projId, initialTab = 'pending', paneVisible = true, enablePtr, portraitMode = false, onOpenTakeover }: Props = $props();

  const resolvedProjId = $derived<number>(
    projId !== undefined && projId !== null
      ? projId
      : routerStore.projId > 0
        ? routerStore.projId
        : (workspaceStore.projects.find((p) => !p.archived)?.id ?? workspaceStore.projects[0]?.id ?? 0),
  );

  let userTabChoice = $state<{ tab: ApprovalsTabId; seq: number } | null>(null);
  let refreshSeq = $state(0);
  let formOpen = $state(false);
  let focusFormSeq = $state(0);
  let batchBusy = $state(false);
  let refreshing = $state(false);
  let feedback = $state<string | null>(null);
  let errorMsg = $state<string | null>(null);
  const answeringIds = new SvelteSet<string>();
  let scrollEl: HTMLElement | undefined = $state();
  let ptrPhase = $state<PullRefreshPhase>('idle');
  let ptrPullPx = $state(0);
  let decisionQuestion = $state('');
  let decisionCreating = $state(false);
  let loadedSchedules = $state<{ projId: number; count: number } | null>(null);
  let hydratedProjId = 0;

  const deduped = $derived(dedupePendingItems(todosStore.items, tasksStore.decisions));
  const pendingTodos = $derived(deduped.todos);
  const openDecisions = $derived(deduped.decisions);
  const scopedSchedules = $derived(
    tasksStore.schedules.filter((s) => resolvedProjId <= 0 || s.projId === 0 || s.projId === resolvedProjId),
  );
  const scheduleBadgeCount = $derived(
    loadedSchedules && loadedSchedules.projId === resolvedProjId ? loadedSchedules.count : scopedSchedules.length,
  );
  const batchEligibleTodos = $derived(
    pendingTodos.filter(
      (item) =>
        item.kind === 'approval' &&
        !item.vaultGrantCard &&
        (!item.structuredOptions || item.structuredOptions.length === 0),
    ),
  );

  const selectedApprovalId = $derived(approvalSelection.selectedApprovalId);
  const decisionMatchesSelection = $derived(
    Boolean(selectedApprovalId) &&
      openDecisions.some((d) => String(d.id) === selectedApprovalId || d.decisionUid === selectedApprovalId),
  );
  const activeTab = $derived.by<ApprovalsTabId>(() => {
    const base = resolveApprovalCenterTab({
      initialTab,
      userChoice: userTabChoice,
      selectionSeq: approvalSelection.selectionSeq,
      selectedId: selectedApprovalId,
      decisionMatches: decisionMatchesSelection,
    });
    if ((userTabChoice && userTabChoice.seq === approvalSelection.selectionSeq) || selectedApprovalId) return base;
    if (base === 'pending' && pendingTodos.length === 0 && openDecisions.length > 0) return 'decisions';
    if (base === 'decisions' && openDecisions.length === 0 && pendingTodos.length > 0) return 'pending';
    return base;
  });

  const projectLabel = (pid: number): string => (pid > 0 ? (workspaceStore.getProject(pid)?.name ?? '') : '');
  function jumpToItemProject(pid: number, convId?: number, botId?: number): void {
    if (pid > 0) routerStore.projId = pid;
    if (botId && botId > 0) routerStore.selectedBotId = botId;
    if (convId && convId > 0) {
      routerStore.convId = convId;
      routerStore.navigate('chat');
    } else if (pid > 0) {
      routerStore.homeScopeAll = false;
      routerStore.navigate('home');
    }
  }

  function selectTab(tab: ApprovalsTabId): void {
    userTabChoice = { tab, seq: approvalSelection.selectionSeq };
    errorMsg = null;
    feedback = null;
  }

  $effect(() => {
    const pid = resolvedProjId;
    if (pid <= 0 || pid === hydratedProjId) return;
    hydratedProjId = pid;
    if (tasksStore.schedules.every((s) => s.projId !== pid)) {
      void tasksStore.refresh(pid).catch(() => undefined);
    }
  });

  $effect(() => {
    const targetId = selectedApprovalId;
    void approvalSelection.selectionSeq;
    void pendingTodos;
    void openDecisions;
    focusSelectedApprovalCard(scrollEl, targetId);
  });

  async function refreshAll(): Promise<void> {
    refreshSeq += 1;
    refreshing = true;
    errorMsg = null;
    try {
      const allProjIds = workspaceStore.projects.filter((p) => !p.archived).map((p) => p.id);
      const decProjIds = allProjIds.length > 0 ? allProjIds : (resolvedProjId > 0 ? [resolvedProjId] : []);
      await Promise.all([
        todosStore.refresh(),
        decProjIds.length > 0 ? tasksStore.refreshDecisions(decProjIds) : Promise.resolve(),
        resolvedProjId > 0 ? tasksStore.refresh(resolvedProjId) : Promise.resolve(),
      ]);
    } catch (err) {
      errorMsg = err instanceof Error ? err.message : t('刷新失败');
    } finally {
      refreshing = false;
    }
  }

  $effect(() => {
    const el = scrollEl;
    if (!el) return;
    return attachTouchPullRefresh(el, {
      onRefresh: refreshAll,
      onStateChange: (phase, px) => {
        ptrPhase = phase;
        ptrPullPx = px;
      },
      ...(enablePtr !== undefined ? { enabled: () => enablePtr } : {}),
    });
  });

  async function handleBatchApprove(): Promise<void> {
    if (batchBusy || batchEligibleTodos.length === 0) return;
    batchBusy = true;
    feedback = null;
    errorMsg = null;
    let approved = 0;
    try {
      for (const item of [...batchEligibleTodos]) {
        await todosStore.answer(item.id, 'allow_once');
        approved += 1;
      }
      feedback = isEn()
        ? `Batch approved ${approved} pending request(s)`
        : `已批量批准 ${approved} 项待审批`;
    } catch (err) {
      errorMsg = err instanceof Error ? err.message : (isEn() ? 'Batch approve failed' : '批量批准失败');
    } finally {
      batchBusy = false;
    }
  }

  async function handleAnswerTodo(todo: TodoItem, action: 'allow_once' | 'deny' | 'hand_back'): Promise<void> {
    const lockKey = `todo:${todo.id}`;
    if (answeringIds.has(lockKey)) return;
    answeringIds.add(lockKey);
    errorMsg = null;
    feedback = null;
    try {
      await todosStore.answer(todo.id, action);
      approvalSelection.clearSelection(String(todo.id));
      feedback = action === 'deny'
        ? (isEn() ? 'Approval denied' : '已拒绝该审批')
        : (isEn() ? 'Approval submitted' : '已批准该审批');
    } catch (err) {
      errorMsg = err instanceof Error ? err.message : t('操作失败');
    } finally {
      answeringIds.delete(lockKey);
    }
  }

  async function handleAnswerDecision(dec: TaskDecision, optId: string): Promise<void> {
    const lockKey = `dec:${dec.id}`;
    if (answeringIds.has(lockKey)) return;
    answeringIds.add(lockKey);
    errorMsg = null;
    feedback = null;
    try {
      await tasksStore.answerDecision(dec.decisionUid || String(dec.id), optId, '');
      todosStore.removeByDecision({ decisionId: dec.id, decisionUid: dec.decisionUid, m4TodoId: dec.m4TodoId });
      feedback = isEn() ? 'Decision submitted' : '已提交决策结果';
    } catch (err) {
      errorMsg = err instanceof Error ? err.message : t('操作失败');
    } finally {
      answeringIds.delete(lockKey);
    }
  }

  async function handleCreateDecision(ev: SubmitEvent): Promise<void> {
    ev.preventDefault();
    const q = decisionQuestion.trim();
    if (!q || decisionCreating || resolvedProjId <= 0) return;
    decisionCreating = true;
    errorMsg = null;
    try {
      await tasksStore.createDecision(resolvedProjId, q, [isEn() ? 'Approve' : '同意', isEn() ? 'Reject' : '拒绝']);
      decisionQuestion = '';
      await tasksStore.refreshDecisions([resolvedProjId]);
      feedback = isEn() ? 'Decision created' : '已创建待决策项';
    } catch (err) {
      errorMsg = err instanceof Error ? err.message : (isEn() ? 'Failed to create decision' : '创建待决策失败');
    } finally {
      decisionCreating = false;
    }
  }
</script>

<section class="bf-ac" class:is-portrait={portraitMode} aria-label={isEn() ? 'Approvals Center' : '审批中心'} data-testid="approvals-center-pane">
  <header class="bf-ac-head">
    <div class="bf-ac-tabs" role="tablist" aria-label={isEn() ? 'Approvals Tabs' : '审批分类'}>
      {#each [
        { id: 'pending' as const, label: `${isEn() ? 'Pending' : '待审批'} (${pendingTodos.length})` },
        { id: 'decisions' as const, label: `${isEn() ? 'Decisions' : '待决策'} (${openDecisions.length})` },
        { id: 'schedules' as const, label: `${t('定时任务')} (${scheduleBadgeCount})` },
      ] as tab (tab.id)}
        <button
          type="button"
          role="tab"
          class="bf-ac-tab"
          class:is-active={activeTab === tab.id}
          aria-selected={activeTab === tab.id}
          data-testid="approvals-tab-{tab.id}"
          onclick={() => selectTab(tab.id)}
        >
          {tab.label}
        </button>
      {/each}
    </div>

    <div class="bf-ac-tools">
      {#if activeTab === 'pending' && batchEligibleTodos.length > 0}
        <button
          type="button"
          class="bf-ac-btn is-primary"
          disabled={batchBusy}
          data-testid="approvals-batch-approve-btn"
          onclick={() => void handleBatchApprove()}
        >
          {batchBusy
            ? (isEn() ? 'Approving...' : '批审中…')
            : (isEn() ? `Approve All (${batchEligibleTodos.length})` : `批量批准 (${batchEligibleTodos.length})`)}
        </button>
      {/if}
      <button
        type="button"
        class="bf-ac-btn"
        data-testid="approvals-refresh-btn"
        onclick={() => void refreshAll()}
      >
        <UiIcon name="refresh" size={13} />
        <span>{t('刷新')}</span>
      </button>
    </div>
  </header>

  {#if approvalSelection.notifFallbackNotice}
    {@const fb = approvalSelection.notifFallbackNotice}
    <div class="bf-ac-fb-banner" role="status" data-testid="approvals-notif-fallback-banner" data-fallback-reason={fb.reason}>
      <span class="bf-ac-fb-text">{formatNotifFallbackMessage(fb, isEn())}</span>
      <button type="button" class="bf-ac-btn" data-testid="approvals-notif-fallback-focus" onclick={() => approvalSelection.selectApproval(fb.approvalId)}>
        {isEn() ? 'Focus' : '定位'}
      </button>
      <button type="button" class="bf-ac-btn" data-testid="approvals-notif-fallback-dismiss" onclick={() => approvalSelection.clearNotifFallback()}>
        {isEn() ? 'Dismiss' : '关闭'}
      </button>
    </div>
  {/if}

  {#if errorMsg}
    <p class="bf-ac-msg is-err" role="alert" data-testid="approvals-error">{errorMsg}</p>
  {:else if feedback}
    <p class="bf-ac-msg" role="status" data-testid="approvals-batch-feedback">{feedback}</p>
  {/if}

  <div bind:this={scrollEl} class="bf-ac-body" data-testid="approvals-scroll-body">
    <PullRefreshIndicator phase={ptrPhase} pullPx={ptrPullPx} />

    {#if activeTab === 'pending'}
      {#if refreshing && pendingTodos.length === 0}
        <div class="bf-ac-skel" role="status" aria-busy="true" data-testid="approvals-loading-skeleton">
          <div class="bf-ac-skel-row"></div>
          <div class="bf-ac-skel-row"></div>
        </div>
      {:else if pendingTodos.length === 0}
        <p class="bf-ac-empty" data-testid="approvals-pending-empty">
          {isEn() ? 'No pending approvals' : '暂无待审批事项'}
        </p>
      {:else}
        <ul class="bf-ac-list">
          {#each pendingTodos as item (item.id)}
            {@const isSel = selectedApprovalId === String(item.id)}
            {@const todoBusy = answeringIds.has(`todo:${item.id}`)}
            {@const projName = projectLabel(item.projId)}
            <li class="bf-ac-card" class:is-selected={isSel} data-approval-id={String(item.id)} data-selected={isSel ? 'true' : 'false'} aria-current={isSel ? 'true' : undefined} tabindex="-1" data-testid="approvals-pending-item-{item.id}">
              {#if item.vaultGrantCard}
                {#if projName}<button type="button" class="bf-ac-proj-pill" class:is-other={item.projId !== resolvedProjId} style={item.projId !== resolvedProjId ? 'align-self:flex-start;padding:2px 7px;border-radius:var(--radius-pill);border:1px solid var(--color-accent);background:var(--color-accent-subtle);color:var(--color-accent);font-size:0.7rem;font-weight:600;cursor:pointer;' : 'align-self:flex-start;padding:2px 7px;border-radius:var(--radius-pill);border:1px solid var(--color-border-subtle);background:var(--color-surface-elevated);color:var(--color-text-secondary);font-size:0.7rem;font-weight:600;cursor:pointer;'} data-testid="approvals-item-proj-{item.id}" onclick={() => jumpToItemProject(item.projId, item.convId, item.botId)}>{projName}</button>{/if}
                <VaultAutofillApprovalCard card={item.vaultGrantCard} />
              {:else}
                <div role="button" tabindex="0" class="bf-ac-card-jump" style="display:flex;align-items:center;justify-content:space-between;gap:8px;width:100%;color:inherit;text-align:left;cursor:pointer;" data-testid="approvals-item-jump-{item.id}" onclick={() => jumpToItemProject(item.projId, item.convId, item.botId)} onkeydown={(ev) => { if (ev.key === 'Enter' || ev.key === ' ') { ev.preventDefault(); jumpToItemProject(item.projId, item.convId, item.botId); } }}>
                  <span class="bf-ac-card-title">{item.title}</span>
                  {#if projName}<span class="bf-ac-proj-pill" class:is-other={item.projId !== resolvedProjId} style={item.projId !== resolvedProjId ? 'flex-shrink:0;padding:2px 7px;border-radius:var(--radius-pill);border:1px solid var(--color-accent);background:var(--color-accent-subtle);color:var(--color-accent);font-size:0.7rem;font-weight:600;' : 'flex-shrink:0;padding:2px 7px;border-radius:var(--radius-pill);border:1px solid var(--color-border-subtle);background:var(--color-surface-elevated);color:var(--color-text-secondary);font-size:0.7rem;font-weight:600;'} data-testid="approvals-item-proj-{item.id}">{projName}</span>{/if}
                </div>
                {#if item.detail}<p class="bf-ac-card-sub">{item.detail}</p>{/if}
                <div class="bf-ac-acts">
                  {#if item.kind === 'takeover' && onOpenTakeover}
                    <button type="button" class="bf-ac-btn is-primary" onclick={() => onOpenTakeover(item)}>{isEn() ? 'Take Over' : '立即接管'}</button>
                  {:else if item.kind === 'secure_store'}
                    <button type="button" class="bf-ac-btn is-primary" onclick={() => routerStore.openSecureStoreModal(item.id)}>{t('前往安全录入凭据')}</button>
                  {:else}
                    <button type="button" class="bf-ac-btn is-primary" disabled={todoBusy} data-testid="approvals-allow-{item.id}" onclick={() => void handleAnswerTodo(item, item.kind === 'takeover' ? 'hand_back' : 'allow_once')}>
                      {item.kind === 'takeover' ? t('归还控制权') : t('允许')}
                    </button>
                    <button type="button" class="bf-ac-btn" disabled={todoBusy} data-testid="approvals-deny-{item.id}" onclick={() => void handleAnswerTodo(item, 'deny')}>{t('拒绝')}</button>
                  {/if}
                </div>
              {/if}
            </li>
          {/each}
        </ul>
      {/if}
    {:else if activeTab === 'decisions'}
      <form class="bf-ac-dec-form" onsubmit={handleCreateDecision} data-testid="approvals-decision-create-form">
        <input type="text" class="bf-ac-in" placeholder={isEn() ? 'Create a pending decision...' : '新建待决策问题…'} bind:value={decisionQuestion} data-testid="approvals-decision-input" />
        <button type="submit" class="bf-ac-btn is-primary" disabled={decisionCreating || !decisionQuestion.trim()} data-testid="approvals-decision-submit">{isEn() ? 'Add' : '新建'}</button>
      </form>
      {#if refreshing && openDecisions.length === 0}
        <div class="bf-ac-skel" role="status" aria-busy="true" data-testid="approvals-loading-skeleton">
          <div class="bf-ac-skel-row"></div>
          <div class="bf-ac-skel-row"></div>
        </div>
      {:else if openDecisions.length === 0}
        <p class="bf-ac-empty" data-testid="approvals-decisions-empty">
          {isEn() ? 'No open decisions' : '暂无待决策事项'}
        </p>
      {:else}
        <ul class="bf-ac-list">
          {#each openDecisions as dec (dec.id)}
            {@const isDecSel = selectedApprovalId === String(dec.id) || (Boolean(dec.decisionUid) && selectedApprovalId === dec.decisionUid)}
            {@const decBusy = answeringIds.has(`dec:${dec.id}`)}
            {@const decProjName = projectLabel(dec.projId)}
            <li class="bf-ac-card" class:is-selected={isDecSel} data-approval-id={dec.decisionUid || String(dec.id)} data-selected={isDecSel ? 'true' : 'false'} aria-current={isDecSel ? 'true' : undefined} tabindex="-1" data-testid="approvals-decision-item-{dec.id}">
              <div role="button" tabindex="0" class="bf-ac-card-jump" style="display:flex;align-items:center;justify-content:space-between;gap:8px;width:100%;color:inherit;text-align:left;cursor:pointer;" data-testid="approvals-decision-jump-{dec.id}" onclick={() => jumpToItemProject(dec.projId, dec.convId, dec.botId)} onkeydown={(ev) => { if (ev.key === 'Enter' || ev.key === ' ') { ev.preventDefault(); jumpToItemProject(dec.projId, dec.convId, dec.botId); } }}>
                <span class="bf-ac-card-title">{dec.question}</span>
                {#if decProjName}<span class="bf-ac-proj-pill" class:is-other={dec.projId !== resolvedProjId} style={dec.projId !== resolvedProjId ? 'flex-shrink:0;padding:2px 7px;border-radius:var(--radius-pill);border:1px solid var(--color-accent);background:var(--color-accent-subtle);color:var(--color-accent);font-size:0.7rem;font-weight:600;' : 'flex-shrink:0;padding:2px 7px;border-radius:var(--radius-pill);border:1px solid var(--color-border-subtle);background:var(--color-surface-elevated);color:var(--color-text-secondary);font-size:0.7rem;font-weight:600;'} data-testid="approvals-decision-proj-{dec.id}">{decProjName}</span>{/if}
              </div>
              {#if dec.contextText}<p class="bf-ac-card-sub">{dec.contextText}</p>{/if}
              <div class="bf-ac-acts">
                {#each (dec.structuredOptions ?? [{ id: 'approve', label: isEn() ? 'Approve' : '同意' }]).slice(0, 3) as opt (opt.id)}
                  <button type="button" class="bf-ac-btn" class:is-primary={opt.recommended === true} disabled={decBusy} data-testid="approvals-decision-opt-{dec.id}-{opt.id}" onclick={() => void handleAnswerDecision(dec, opt.id)}>
                    {opt.label}
                  </button>
                {/each}
              </div>
            </li>
          {/each}
        </ul>
      {/if}
    {:else}
      <SchedulesTab projId={resolvedProjId} {paneVisible} {refreshSeq} {focusFormSeq} {formOpen} onFormOpenChange={(open) => (formOpen = open)} onCountChange={(count) => (loadedSchedules = { projId: resolvedProjId, count })} />
    {/if}
  </div>
</section>

<script lang="ts">
  import './chat_approval_cards.css';
  import './structured_question_card.css';
  import { t } from '../../../lib/i18n/index.svelte';
  import type {
    InteractionHostContext,
    InteractionReceipt,
    InteractionRequest,
  } from '../../../lib/interaction_registry';
  import { tasksStore, type TaskDecision } from '../../../bindings/tasks.svelte';
  import { UiIcon } from '../../common';
  import { resolveStructuredQuestionViewModel } from './structured_question_model';

  interface Props {
    decision?: TaskDecision;
    request?: InteractionRequest;
    context?: InteractionHostContext;
    onReceipt?: (receipt: InteractionReceipt) => Promise<void>;
  }

  let { decision, request, onReceipt }: Props = $props();

  let selectedIds = $state<string[]>([]);
  let freeText = $state('');
  let busy = $state(false);
  let errorMsg = $state<string | null>(null);

  const effectiveTodo = $derived(request?.todo);
  const effectiveDecision = $derived(decision ?? request?.decision);
  const isDecisionSource = $derived(
    Boolean(effectiveDecision && (!request || request.source === 'decision')),
  );
  const isAnswered = $derived(effectiveDecision?.status === 'ANSWERED');
  const isBackgroundTask = $derived(
    (effectiveTodo?.convId ?? effectiveDecision?.convId ?? request?.convId ?? -1) === 0,
  );
  const botBadgeName = $derived(
    effectiveTodo?.botName ||
      (typeof request?.meta?.botName === 'string' ? request.meta.botName : ''),
  );
  const cardKind = $derived(
    request?.kind ?? (isDecisionSource ? 'task_decision' : 'elicitation'),
  );
  const cardTestId = $derived(
    isDecisionSource && effectiveDecision
      ? `decision-card-${effectiveDecision.id}`
      : `approval-card-${effectiveTodo?.id ?? request?.id ?? 'question'}`,
  );
  const viewModel = $derived(
    resolveStructuredQuestionViewModel({
      decision: effectiveDecision,
      request,
      isDecisionSource,
    }),
  );
  const hasOptions = $derived(viewModel.options.length > 0);
  const canSubmit = $derived(
    !busy &&
      !isAnswered &&
      (selectedIds.length > 0 || freeText.trim().length > 0 || !hasOptions),
  );

  function toggleOption(optId: string): void {
    if (busy || isAnswered) return;
    errorMsg = null;
    if (viewModel.multiSelect) {
      selectedIds = selectedIds.includes(optId)
        ? selectedIds.filter((id) => id !== optId)
        : [...selectedIds, optId];
    } else {
      selectedIds = selectedIds[0] === optId ? [] : [optId];
    }
  }

  async function handleSubmit(): Promise<void> {
    if (busy || isAnswered) return;
    const trimmedNote = freeText.trim();
    if (hasOptions && selectedIds.length === 0 && !trimmedNote) {
      errorMsg = t('请选择至少一项');
      return;
    }
    busy = true;
    errorMsg = null;
    const answerJson = JSON.stringify({
      selected_ids: [...selectedIds],
      free_text: trimmedNote,
      action: 'submit',
    });
    const primaryOption =
      selectedIds.length > 0 ? selectedIds.join(', ') : trimmedNote || 'confirm';
    try {
      if (isDecisionSource && effectiveDecision) {
        if (request && onReceipt) {
          await onReceipt({
            requestId: request.id,
            kind: cardKind,
            action: 'choose',
            option: primaryOption,
            note: trimmedNote,
            answerJson,
          });
        } else {
          await tasksStore.answerDecision(
            effectiveDecision.decisionUid || String(effectiveDecision.id),
            primaryOption,
            trimmedNote,
          );
        }
      } else if (request && onReceipt) {
        await onReceipt({
          requestId: request.id,
          kind: cardKind,
          action: 'allow_once',
          option: primaryOption,
          note: trimmedNote,
          answerJson,
        });
      }
    } catch (err) {
      errorMsg = err instanceof Error ? err.message : t('提交失败');
    } finally {
      busy = false;
    }
  }

  async function handleDeny(): Promise<void> {
    if (busy || isAnswered || !request || !onReceipt) return;
    busy = true;
    errorMsg = null;
    try {
      await onReceipt({
        requestId: request.id,
        kind: cardKind,
        action: 'deny',
        note: freeText.trim(),
      });
    } catch (err) {
      errorMsg = err instanceof Error ? err.message : t('提交失败');
    } finally {
      busy = false;
    }
  }
</script>

<div
  class="bf-ap-card bf-sq-card"
  data-interaction-kind={cardKind}
  data-structured-question="true"
  data-testid={cardTestId}
>
  <div class="bf-ap-head">
    <span class="bf-ap-ico" class:is-warn={isDecisionSource} class:is-accent={!isDecisionSource}>
      <UiIcon name="help" size={12} />
    </span>
    <span class="bf-ap-kind">{isDecisionSource ? t('待拍板') : t('待确认问题')}</span>
    {#if botBadgeName}<span class="bf-ap-bot">{botBadgeName}</span>{/if}
    {#if isBackgroundTask}
      <span class="bf-ap-badge is-accent" data-testid="structured-bg-badge">{t('后台任务')}</span>
    {/if}
    {#if hasOptions}
      <span class="bf-ap-badge" data-testid="structured-mode-badge">
        {viewModel.multiSelect ? t('多选') : t('单选')}
      </span>
    {/if}
  </div>

  <p class="bf-ap-title">{viewModel.titleText}</p>
  {#if viewModel.detailText}
    <p class="bf-ap-sub">{viewModel.detailText}</p>
  {/if}

  {#if hasOptions}
    <div class="bf-sq-opts" role={viewModel.multiSelect ? 'group' : 'radiogroup'}>
      {#each viewModel.options as opt (opt.id)}
        {@const checked = selectedIds.includes(opt.id)}
        <label class="bf-sq-opt" class:is-selected={checked} data-testid="structured-opt-{opt.id}">
          {#if viewModel.multiSelect}
            <input type="checkbox" class="bf-sq-check" {checked} disabled={busy || isAnswered} onchange={() => toggleOption(opt.id)} />
          {:else}
            <input type="radio" class="bf-sq-radio" name="sq-{cardTestId}" {checked} disabled={busy || isAnswered} onclick={() => toggleOption(opt.id)} />
          {/if}
          <span class="bf-sq-opt-body">
            <span class="bf-sq-opt-top">
              <span class="bf-sq-opt-lbl">{opt.label}</span>
              {#if opt.recommended}
                <span class="bf-sq-rec" data-testid="structured-opt-recommended">{t('推荐')}</span>
              {/if}
            </span>
            {#if opt.desc}<span class="bf-sq-opt-desc">{opt.desc}</span>{/if}
          </span>
        </label>
      {/each}
    </div>
  {/if}

  {#if errorMsg}<p class="bf-ap-err" role="alert">{errorMsg}</p>{/if}

  <div class="bf-sq-foot-bar" class:is-actions-only={!viewModel.allowFreeText} data-testid="structured-foot-bar">
    {#if viewModel.allowFreeText}
      <input
        type="text"
        class="bf-sq-note"
        data-testid="structured-free-text"
        aria-label={hasOptions ? t('补充说明（可选）') : t('请输入回答…')}
        placeholder={hasOptions ? t('补充说明（可选）…') : t('请输入回答…')}
        disabled={busy || isAnswered}
        bind:value={freeText}
      />
    {/if}
    <div class="bf-ap-actions bf-sq-foot-acts">
      {#if !isDecisionSource && request && onReceipt}
        <button type="button" class="bf-ap-btn" data-testid="structured-deny-btn" disabled={busy || isAnswered} onclick={() => void handleDeny()}>
          {t('暂不回答')}
        </button>
      {/if}
      <button type="button" class="bf-ap-btn is-accent" data-testid="structured-submit-btn" disabled={!canSubmit} onclick={() => void handleSubmit()}>
        {t('提交回答')}
      </button>
    </div>
  </div>
</div>

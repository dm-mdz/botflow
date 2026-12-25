<script lang="ts">
  import './chat-approval-cards.css';
  import { t } from '../../../lib/i18n/index.svelte';
  import type {
    InteractionHostContext,
    InteractionReceipt,
    InteractionRequest,
  } from '../../../lib/interaction-registry';
  import {
    parseStructuredOptions,
    tasksStore,
    type StructuredOption,
    type TaskDecision,
  } from '../../../stores/tasks.svelte';
  import UiIcon from '../../common/UiIcon.svelte';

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

  function tryParseJsonRecord(raw: unknown): Record<string, unknown> | null {
    if (raw && typeof raw === 'object' && !Array.isArray(raw)) {
      return raw as Record<string, unknown>;
    }
    if (typeof raw !== 'string') return null;
    const trimmed = raw.trim();
    if (!trimmed.startsWith('{') && !trimmed.startsWith('[')) return null;
    try {
      const parsed: unknown = JSON.parse(trimmed);
      if (parsed && typeof parsed === 'object' && !Array.isArray(parsed)) {
        return parsed as Record<string, unknown>;
      }
    } catch {
      return null;
    }
    return null;
  }

  function isRawJsonSnippet(text: string): boolean {
    const trimmed = text.trim();
    if (!trimmed) return false;
    if (
      (trimmed.startsWith('{') && trimmed.endsWith('}')) ||
      (trimmed.startsWith('[') && trimmed.endsWith(']'))
    ) {
      try {
        const parsed: unknown = JSON.parse(trimmed);
        return typeof parsed === 'object' && parsed !== null;
      } catch {
        return false;
      }
    }
    return false;
  }

  function pickText(...vals: unknown[]): string {
    for (const v of vals) {
      if (typeof v === 'string') {
        const trimmed = v.trim();
        if (trimmed && !isRawJsonSnippet(trimmed)) return trimmed;
      }
    }
    return '';
  }

  // QA-W1-04 & W4-S2 P2-2: Safely unwrap nested payload_json / detail JSON & questions[0].
  const nestedTodoPayload = $derived.by<Record<string, unknown> | null>(() => {
    const base =
      tryParseJsonRecord(effectiveTodo?.payloadJson) ??
      tryParseJsonRecord(effectiveTodo?.detail) ??
      tryParseJsonRecord(request?.detail);
    if (!base) return null;
    let merged: Record<string, unknown> = { ...base };
    for (let depth = 0; depth < 2; depth += 1) {
      const inner = tryParseJsonRecord(merged.payload_json ?? merged.payload);
      if (!inner) break;
      merged = { ...merged, ...inner };
    }
    return merged;
  });

  const firstNestedQuestion = $derived.by<Record<string, unknown> | null>(() => {
    const qs = nestedTodoPayload?.questions;
    if (!Array.isArray(qs) || qs.length === 0) return null;
    return tryParseJsonRecord(qs[0]);
  });

  const firstQuestionPrompt = $derived(
    pickText(
      firstNestedQuestion?.question,
      firstNestedQuestion?.prompt,
      firstNestedQuestion?.title,
    ),
  );

  const titleText = $derived.by(() => {
    const rawTodoTitle =
      typeof effectiveTodo?.title === 'string' ? effectiveTodo.title.trim() : '';
    const hasMeaningfulTodoTitle =
      Boolean(rawTodoTitle) && rawTodoTitle !== '待处理请求' && !isRawJsonSnippet(rawTodoTitle);
    return (
      pickText(effectiveDecision?.question) ||
      (hasMeaningfulTodoTitle ? rawTodoTitle : '') ||
      firstQuestionPrompt ||
      pickText(
        nestedTodoPayload?.question,
        nestedTodoPayload?.prompt,
        nestedTodoPayload?.title,
        request?.title,
      ) ||
      t('待确认问题')
    );
  });

  const detailText = $derived.by(() => {
    const baseDetail = pickText(
      effectiveDecision?.contextText,
      effectiveTodo?.detail,
      !isDecisionSource ? request?.detail : '',
    );
    if (baseDetail && baseDetail !== titleText) return baseDetail;
    const qDesc = pickText(
      firstNestedQuestion?.detail,
      firstNestedQuestion?.description,
      firstNestedQuestion?.context,
      firstNestedQuestion?.context_text,
      nestedTodoPayload?.detail,
      nestedTodoPayload?.description,
      nestedTodoPayload?.context,
    );
    const parts: string[] = [];
    if (firstQuestionPrompt && firstQuestionPrompt !== titleText) parts.push(firstQuestionPrompt);
    if (qDesc && qDesc !== titleText && qDesc !== firstQuestionPrompt) parts.push(qDesc);
    return parts.join(' — ');
  });

  const options = $derived.by<StructuredOption[]>(() => {
    if (effectiveTodo?.structuredOptions && effectiveTodo.structuredOptions.length > 0) {
      return effectiveTodo.structuredOptions;
    }
    if (firstNestedQuestion) {
      const fromFirst = parseStructuredOptions(firstNestedQuestion.options ?? firstNestedQuestion);
      if (fromFirst.length > 0) return fromFirst;
    }
    if (nestedTodoPayload) {
      const fromPayload = parseStructuredOptions(nestedTodoPayload.options ?? nestedTodoPayload);
      if (fromPayload.length > 0) return fromPayload;
    }
    if (effectiveDecision?.structuredOptions && effectiveDecision.structuredOptions.length > 0) {
      return effectiveDecision.structuredOptions;
    }
    if (effectiveDecision?.options && effectiveDecision.options.length > 0) {
      return parseStructuredOptions(effectiveDecision.options);
    }
    return [];
  });
  const multiSelect = $derived(
    Boolean(
      effectiveTodo?.multiSelect ??
        firstNestedQuestion?.multiSelect ??
        firstNestedQuestion?.multi_select ??
        firstNestedQuestion?.is_multi_select ??
        nestedTodoPayload?.multiSelect ??
        nestedTodoPayload?.multi_select ??
        nestedTodoPayload?.is_multi_select,
    ),
  );
  const allowFreeText = $derived.by(() => {
    if (effectiveTodo?.allowFreeText !== undefined) return effectiveTodo.allowFreeText !== false;
    const raw =
      firstNestedQuestion?.allowFreeText ??
      firstNestedQuestion?.allow_free_text ??
      nestedTodoPayload?.allowFreeText ??
      nestedTodoPayload?.allow_free_text;
    return raw !== false;
  });
  const hasOptions = $derived(options.length > 0);
  const canSubmit = $derived(
    !busy &&
      !isAnswered &&
      (selectedIds.length > 0 || freeText.trim().length > 0 || !hasOptions),
  );

  function toggleOption(optId: string): void {
    if (busy || isAnswered) return;
    errorMsg = null;
    if (multiSelect) {
      if (selectedIds.includes(optId)) {
        selectedIds = selectedIds.filter((id) => id !== optId);
      } else {
        selectedIds = [...selectedIds, optId];
      }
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
    const answerPayload = {
      selected_ids: [...selectedIds],
      free_text: trimmedNote,
      action: 'submit',
    };
    const answerJson = JSON.stringify(answerPayload);
    const primaryOption =
      selectedIds.length > 0
        ? selectedIds.join(', ')
        : trimmedNote || 'confirm';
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
    <span class="bf-ap-kind">
      {isDecisionSource ? t('待拍板') : t('待确认问题')}
    </span>
    {#if botBadgeName}
      <span class="bf-ap-bot">{botBadgeName}</span>
    {/if}
    {#if isBackgroundTask}
      <span class="bf-ap-badge is-accent" data-testid="structured-bg-badge">
        {t('后台任务')}
      </span>
    {/if}
    {#if hasOptions}
      <span class="bf-ap-badge" data-testid="structured-mode-badge">
        {multiSelect ? t('多选') : t('单选')}
      </span>
    {/if}
  </div>

  <p class="bf-ap-title">{titleText}</p>
  {#if detailText}
    <p class="bf-ap-sub">{detailText}</p>
  {/if}

  {#if hasOptions}
    <div class="bf-sq-opts" role={multiSelect ? 'group' : 'radiogroup'}>
      {#each options as opt (opt.id)}
        {@const checked = selectedIds.includes(opt.id)}
        <label
          class="bf-sq-opt"
          class:is-selected={checked}
          data-testid="structured-opt-{opt.id}"
        >
          {#if multiSelect}
            <input
              type="checkbox"
              class="bf-sq-check"
              {checked}
              disabled={busy || isAnswered}
              onchange={() => toggleOption(opt.id)}
            />
          {:else}
            <input
              type="radio"
              class="bf-sq-radio"
              name="sq-{cardTestId}"
              {checked}
              disabled={busy || isAnswered}
              onclick={() => toggleOption(opt.id)}
            />
          {/if}
          <span class="bf-sq-opt-body">
            <span class="bf-sq-opt-top">
              <span class="bf-sq-opt-lbl">{opt.label}</span>
              {#if opt.recommended}
                <span class="bf-sq-rec" data-testid="structured-opt-recommended">
                  {t('推荐')}
                </span>
              {/if}
            </span>
            {#if opt.desc}
              <span class="bf-sq-opt-desc">{opt.desc}</span>
            {/if}
          </span>
        </label>
      {/each}
    </div>
  {/if}

  {#if errorMsg}
    <p class="bf-ap-err" role="alert">{errorMsg}</p>
  {/if}

  <div
    class="bf-sq-foot-bar"
    class:is-actions-only={!allowFreeText}
    data-testid="structured-foot-bar"
  >
    {#if allowFreeText}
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
        <button
          type="button"
          class="bf-ap-btn"
          data-testid="structured-deny-btn"
          disabled={busy || isAnswered}
          onclick={() => void handleDeny()}
        >
          {t('暂不回答')}
        </button>
      {/if}
      <button
        type="button"
        class="bf-ap-btn is-accent"
        data-testid="structured-submit-btn"
        disabled={!canSubmit}
        onclick={() => void handleSubmit()}
      >
        {t('提交回答')}
      </button>
    </div>
  </div>
</div>

<style>
  .bf-sq-opts {
    display: flex;
    flex-direction: column;
    gap: 4px;
  }
  .bf-sq-opt {
    display: flex;
    align-items: flex-start;
    gap: 6px;
    padding: 5px 8px;
    border-radius: var(--radius-sm);
    border: 1px solid var(--color-border-subtle);
    background: var(--color-surface-elevated);
    cursor: pointer;
    transition: border-color 0.14s ease, background-color 0.14s ease;
  }
  .bf-sq-opt:hover {
    border-color: var(--color-border-strong);
  }
  .bf-sq-opt.is-selected {
    border-color: var(--color-accent);
    background: var(--color-accent-subtle);
  }
  .bf-sq-check,
  .bf-sq-radio {
    margin-top: 2px;
    flex-shrink: 0;
  }
  .bf-sq-opt-body {
    display: flex;
    flex-direction: column;
    gap: 1px;
    min-width: 0;
    flex: 1;
  }
  .bf-sq-opt-top {
    display: flex;
    align-items: center;
    gap: 5px;
    flex-wrap: wrap;
  }
  .bf-sq-opt-lbl {
    font-size: 0.78rem;
    font-weight: 600;
    line-height: 1.3;
    color: var(--color-text-primary);
  }
  .bf-sq-rec {
    padding: 0 5px;
    border-radius: var(--radius-pill);
    background: var(--color-accent);
    color: var(--color-text-inverse);
    font-size: 0.64rem;
    font-weight: 600;
    line-height: 1.4;
  }
  .bf-sq-opt-desc {
    font-size: 0.71rem;
    color: var(--color-text-muted);
    line-height: 1.3;
  }
  .bf-sq-foot-bar {
    display: flex;
    align-items: center;
    gap: 8px;
    min-width: 0;
  }
  .bf-sq-foot-bar.is-actions-only {
    justify-content: flex-end;
  }
  .bf-sq-note {
    flex: 1;
    min-width: 0;
    box-sizing: border-box;
    padding: 5px 9px;
    border-radius: var(--radius-sm);
    border: 1px solid var(--color-border-subtle);
    background: var(--color-bg-canvas);
    color: var(--color-text-primary);
    font-size: 0.76rem;
    line-height: 1.3;
  }
  .bf-sq-foot-acts {
    flex-shrink: 0;
  }
</style>

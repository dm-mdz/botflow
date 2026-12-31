/**
 * Pure payload unwrapping & question normalization for StructuredQuestionCard.
 * Split from StructuredQuestionCard.svelte to keep component <= 400L (BF-ARCH-05).
 */
import { t } from '../../../lib/i18n/index.svelte';
import type { InteractionRequest } from '../../../lib/interaction_registry';
import {
  parseStructuredOptions,
  type StructuredOption,
  type TaskDecision,
} from '../../../bindings/tasks.svelte';

export interface StructuredQuestionViewModel {
  titleText: string;
  detailText: string;
  options: StructuredOption[];
  multiSelect: boolean;
  allowFreeText: boolean;
}

export function tryParseJsonRecord(raw: unknown): Record<string, unknown> | null {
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

export function isRawJsonSnippet(text: string): boolean {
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

export function pickCleanText(...vals: unknown[]): string {
  for (const v of vals) {
    if (typeof v === 'string') {
      const trimmed = v.trim();
      if (trimmed && !isRawJsonSnippet(trimmed)) return trimmed;
    }
  }
  return '';
}

function unwrapNestedTodoPayload(request?: InteractionRequest): Record<string, unknown> | null {
  const todo = request?.todo;
  const base =
    tryParseJsonRecord(todo?.payloadJson) ??
    tryParseJsonRecord(todo?.detail) ??
    tryParseJsonRecord(request?.detail);
  if (!base) return null;
  let merged: Record<string, unknown> = { ...base };
  for (let depth = 0; depth < 2; depth += 1) {
    const inner = tryParseJsonRecord(merged.payload_json ?? merged.payload);
    if (!inner) break;
    merged = { ...merged, ...inner };
  }
  return merged;
}

function resolveQuestionOptions(
  decision: TaskDecision | undefined,
  request: InteractionRequest | undefined,
  nestedPayload: Record<string, unknown> | null,
  firstQuestion: Record<string, unknown> | null,
): StructuredOption[] {
  const todo = request?.todo;
  if (todo?.structuredOptions && todo.structuredOptions.length > 0) return todo.structuredOptions;
  if (firstQuestion) {
    const fromFirst = parseStructuredOptions(firstQuestion.options ?? firstQuestion);
    if (fromFirst.length > 0) return fromFirst;
  }
  if (nestedPayload) {
    const fromPayload = parseStructuredOptions(nestedPayload.options ?? nestedPayload);
    if (fromPayload.length > 0) return fromPayload;
  }
  if (decision?.structuredOptions && decision.structuredOptions.length > 0) {
    return decision.structuredOptions;
  }
  if (decision?.options && decision.options.length > 0) {
    return parseStructuredOptions(decision.options);
  }
  return [];
}

export function resolveStructuredQuestionViewModel(opts: {
  decision?: TaskDecision;
  request?: InteractionRequest;
  isDecisionSource: boolean;
}): StructuredQuestionViewModel {
  const { decision, request, isDecisionSource } = opts;
  const todo = request?.todo;
  const nestedPayload = unwrapNestedTodoPayload(request);
  const qs = nestedPayload?.questions;
  const firstQuestion = Array.isArray(qs) && qs.length > 0 ? tryParseJsonRecord(qs[0]) : null;
  const firstQuestionPrompt = pickCleanText(
    firstQuestion?.question,
    firstQuestion?.prompt,
    firstQuestion?.title,
  );

  const rawTodoTitle = typeof todo?.title === 'string' ? todo.title.trim() : '';
  const hasMeaningfulTodoTitle =
    Boolean(rawTodoTitle) && rawTodoTitle !== '待处理请求' && !isRawJsonSnippet(rawTodoTitle);
  const titleText =
    pickCleanText(decision?.question) ||
    (hasMeaningfulTodoTitle ? rawTodoTitle : '') ||
    firstQuestionPrompt ||
    pickCleanText(nestedPayload?.question, nestedPayload?.prompt, nestedPayload?.title, request?.title) ||
    t('待确认问题');

  const baseDetail = pickCleanText(
    decision?.contextText,
    todo?.detail,
    !isDecisionSource ? request?.detail : '',
  );
  let detailText = '';
  if (baseDetail && baseDetail !== titleText) {
    detailText = baseDetail;
  } else {
    const qDesc = pickCleanText(
      firstQuestion?.detail,
      firstQuestion?.description,
      firstQuestion?.context,
      firstQuestion?.context_text,
      nestedPayload?.detail,
      nestedPayload?.description,
      nestedPayload?.context,
    );
    const parts: string[] = [];
    if (firstQuestionPrompt && firstQuestionPrompt !== titleText) parts.push(firstQuestionPrompt);
    if (qDesc && qDesc !== titleText && qDesc !== firstQuestionPrompt) parts.push(qDesc);
    detailText = parts.join(' — ');
  }

  const multiSelect = Boolean(
    todo?.multiSelect ??
      firstQuestion?.multiSelect ??
      firstQuestion?.multi_select ??
      firstQuestion?.is_multi_select ??
      nestedPayload?.multiSelect ??
      nestedPayload?.multi_select ??
      nestedPayload?.is_multi_select,
  );
  const allowFreeText =
    todo?.allowFreeText !== undefined
      ? todo.allowFreeText !== false
      : (firstQuestion?.allowFreeText ??
          firstQuestion?.allow_free_text ??
          nestedPayload?.allowFreeText ??
          nestedPayload?.allow_free_text) !== false;

  return {
    titleText,
    detailText,
    options: resolveQuestionOptions(decision, request, nestedPayload, firstQuestion),
    multiSelect,
    allowFreeText,
  };
}

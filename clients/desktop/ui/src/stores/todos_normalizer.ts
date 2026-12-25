import { parseStructuredOptions, type StructuredOption } from './tasks_normalizers';

export type TodoKind = 'approval' | 'question' | 'takeover' | 'secure_store' | 'decision';
export type TodoId = string | number;

export interface TodoItem {
  id: TodoId;
  projId: number;
  convId: number;
  botId: number;
  kind: TodoKind;
  /** Original protocol kind string preserved for BF-402 InteractionRegistry routing. */
  rawKind?: string;
  title: string;
  detail: string;
  status?: string;
  commandText?: string;
  dangerous?: boolean;
  allowAlwaysDisabled?: boolean;
  vaultKey?: string;
  ticketId?: string;
  scopePattern?: string;
  username?: string;
  botName?: string;
  decisionUid?: string;
  decisionId?: number;
  structuredOptions?: StructuredOption[];
  multiSelect?: boolean;
  allowFreeText?: boolean;
  payloadJson?: Record<string, unknown>;
  createdAtMs: number;
}

export const CLOSED_TODO_STATUSES = new Set([
  'answered', 'resolved', 'expired', 'cancelled', 'canceled', 'closed', 'done',
]);
export const CLOSED_TODO_ACTIONS = new Set([
  'answered', 'removed', 'expired', 'closed', 'cancel', 'cancelled', 'canceled', 'resolved', 'done',
]);
export const CLOSED_TODO_EVENTS = new Set([
  'todo_answered', 'todo_expired', 'todo_cancelled', 'todo_canceled',
  'todo_closed', 'todo_removed', 'todo_resolved', 'todo_done',
  'decision_todo_answered', 'decision_todo_closed', 'decision_todo_expired',
]);

export function normalizeTodoKind(raw: unknown): TodoKind {
  const s = String(raw ?? '').trim().toLowerCase();
  if (s === 'question' || s === 'elicitation' || s === 'clarify' || s === 'ask_question') {
    return 'question';
  }
  if (
    s === 'takeover' ||
    s === 'browser_takeover' ||
    s === 'cua_takeover' ||
    s === 'computer_takeover' ||
    s === 'desktop_takeover'
  ) {
    return 'takeover';
  }
  if (
    s === 'secure_store' ||
    s === 'secure_input' ||
    s === 'secure-input' ||
    s === 'vault' ||
    s === 'secret'
  ) {
    return 'secure_store';
  }
  if (s === 'decision' || s === 'task_decision') return 'decision';
  return 'approval';
}

interface ParsedJsonContainer {
  obj?: Record<string, unknown>;
  arr?: unknown[];
  parsed: boolean;
}

export function parseJsonContainer(raw: unknown): ParsedJsonContainer {
  if (Array.isArray(raw)) {
    return { arr: raw, parsed: true };
  }
  if (raw && typeof raw === 'object') {
    return { obj: raw as Record<string, unknown>, parsed: true };
  }
  if (typeof raw === 'string') {
    const trimmed = raw.trim();
    if (!trimmed) return { parsed: false };
    try {
      const parsed: unknown = JSON.parse(trimmed);
      if (Array.isArray(parsed)) return { arr: parsed, parsed: true };
      if (parsed && typeof parsed === 'object') {
        return { obj: parsed as Record<string, unknown>, parsed: true };
      }
    } catch {
      // Fall back to raw text when not valid JSON.
    }
  }
  return { parsed: false };
}

export function pickNonEmptyStr(...values: unknown[]): string {
  for (const val of values) {
    if (typeof val === 'string') {
      const trimmed = val.trim();
      if (trimmed) return trimmed;
    }
  }
  return '';
}

export function isValidTodoId(raw: unknown): boolean {
  if (raw === undefined || raw === null) return false;
  const s = String(raw).trim();
  if (!s) return false;
  if (/^-?\d+$/.test(s)) return Number(s) > 0;
  return true;
}

export function normalizeTodoItem(raw: Record<string, unknown>): TodoItem | null {
  const rawId = raw.todo_id ?? raw.id;
  if (!isValidTodoId(rawId)) return null;
  const id = String(rawId).trim();

  const detailParsed = parseJsonContainer(raw.detail_json);
  const optionsParsed = parseJsonContainer(raw.options_json);
  const topPayloadParsed = parseJsonContainer(raw.payload_json);

  const detailObj: Record<string, unknown> = detailParsed.obj ?? {};
  const optionsObj: Record<string, unknown> = optionsParsed.obj ?? {};

  // QA-W1-04: C core packs sec.interaction.request payload_json as a nested JSON string
  // (or object) inside detail_json.payload_json / options_json.payload_json.
  const nestedFromDetail = parseJsonContainer(
    detailObj.payload_json ?? detailObj.payload ?? detailObj.options_json,
  );
  const nestedFromOptions = parseJsonContainer(
    optionsObj.payload_json ?? optionsObj.payload,
  );
  const nestedFromTopPayload = parseJsonContainer(
    topPayloadParsed.obj?.payload_json ?? topPayloadParsed.obj?.payload,
  );

  const mergedPayloadObj: Record<string, unknown> = {
    ...(nestedFromOptions.obj ?? {}),
    ...(nestedFromDetail.obj ?? {}),
    ...(topPayloadParsed.obj ?? {}),
    ...(nestedFromTopPayload.obj ?? {}),
  };
  const payloadObj: Record<string, unknown> | undefined =
    Object.keys(mergedPayloadObj).length > 0
      ? mergedPayloadObj
      : Object.keys(detailObj).length > 0
        ? detailObj
        : undefined;

  const mergedMeta: Record<string, unknown> = {
    ...optionsObj,
    ...detailObj,
    ...mergedPayloadObj,
  };
  const fallbackArr: unknown[] | null =
    nestedFromTopPayload.arr ??
    topPayloadParsed.arr ??
    nestedFromDetail.arr ??
    nestedFromOptions.arr ??
    optionsParsed.arr ??
    detailParsed.arr ??
    null;

  const rawDetailText = typeof raw.detail_json === 'string' ? raw.detail_json.trim() : '';

  const commandRaw =
    raw.commandText ??
    raw.command_text ??
    raw.command ??
    mergedMeta.commandText ??
    mergedMeta.command_text ??
    mergedMeta.command;
  const vaultKeyRaw =
    raw.vaultKey ?? raw.vault_key ?? mergedMeta.vaultKey ?? mergedMeta.vault_key;
  const ticketIdRaw =
    raw.ticketId ?? raw.ticket_id ?? mergedMeta.ticketId ?? mergedMeta.ticket_id;
  const scopeRaw =
    raw.scopePattern ??
    raw.scope_pattern ??
    raw.scope ??
    raw.target_url ??
    mergedMeta.scopePattern ??
    mergedMeta.scope_pattern ??
    mergedMeta.scope ??
    mergedMeta.target_url ??
    mergedMeta.origin;
  const usernameRaw =
    raw.username ?? raw.account ?? mergedMeta.username ?? mergedMeta.account;
  const botNameRaw = raw.botName ?? raw.bot_name ?? mergedMeta.botName ?? mergedMeta.bot_name;
  const statusRaw = typeof raw.status === 'string' ? raw.status.trim() : '';

  const resolvedTitle =
    pickNonEmptyStr(
      raw.title,
      raw.question,
      raw.prompt,
      mergedMeta.question,
      mergedMeta.prompt,
      mergedMeta.title,
    ) || '待处理请求';

  const rawDetailCandidate = pickNonEmptyStr(
    raw.detail,
    mergedMeta.summary,
    mergedMeta.detail,
    mergedMeta.context,
    mergedMeta.context_text,
    mergedMeta.description,
    mergedMeta.note,
    mergedMeta.reason,
    mergedMeta.prompt,
  );
  const detailText =
    rawDetailCandidate && rawDetailCandidate !== resolvedTitle
      ? rawDetailCandidate
      : !detailParsed.parsed && rawDetailText
        ? rawDetailText
        : '';

  const rawKindText = String(raw.kind ?? mergedMeta.kind ?? '').trim().toLowerCase();
  const kind = normalizeTodoKind(rawKindText);
  const decisionUidRaw =
    raw.decision_uid ??
    raw.decisionUid ??
    mergedMeta.decision_uid ??
    mergedMeta.decisionUid ??
    (kind === 'decision' ? scopeRaw : undefined);
  const decisionIdNum = Number(
    raw.decision_id ?? raw.decisionId ?? mergedMeta.decision_id ?? mergedMeta.decisionId ?? 0,
  );
  const rawStructuredSource =
    raw.structuredOptions ??
    raw.options ??
    mergedMeta.options ??
    fallbackArr ??
    mergedMeta;
  const structuredOptions = parseStructuredOptions(rawStructuredSource);
  const multiSelectRaw =
    raw.multiSelect ??
    raw.multi_select ??
    mergedMeta.multiSelect ??
    mergedMeta.multi_select ??
    mergedMeta.is_multi_select;
  const allowFreeTextRaw =
    raw.allowFreeText ??
    raw.allow_free_text ??
    mergedMeta.allowFreeText ??
    mergedMeta.allow_free_text;
  const recommendedId = String(
    mergedMeta.recommended_id ?? mergedMeta.recommendedId ?? '',
  ).trim();
  const hydratedOptions =
    recommendedId && structuredOptions.length > 0
      ? structuredOptions.map((o) =>
          o.id === recommendedId ? { ...o, recommended: true } : o,
        )
      : structuredOptions;

  const allowAlwaysDisabled = Boolean(
    raw.allow_always_disabled ??
      raw.allowAlwaysDisabled ??
      mergedMeta.allow_always_disabled ??
      mergedMeta.allowAlwaysDisabled,
  );
  const dangerLevelText = String(raw.danger_level ?? mergedMeta.danger_level ?? '')
    .trim()
    .toLowerCase();
  const scopeText = typeof scopeRaw === 'string' ? scopeRaw.trim() : '';
  const isDangerous =
    Boolean(raw.dangerous ?? mergedMeta.dangerous) ||
    allowAlwaysDisabled ||
    dangerLevelText === 'high' ||
    scopeText.startsWith('admin_op:');

  return {
    id,
    projId: Number(raw.projId ?? raw.proj_id ?? mergedMeta.proj_id ?? 0) || 0,
    convId: Number(raw.convId ?? raw.conv_id ?? mergedMeta.conv_id ?? 0) || 0,
    botId: Number(raw.botId ?? raw.bot_id ?? mergedMeta.bot_id ?? 0) || 0,
    kind,
    ...(rawKindText ? { rawKind: rawKindText } : {}),
    title: resolvedTitle,
    detail: detailText,
    ...(statusRaw ? { status: statusRaw } : {}),
    ...(typeof commandRaw === 'string' && commandRaw.trim() ? { commandText: commandRaw.trim() } : {}),
    dangerous: isDangerous,
    ...(allowAlwaysDisabled ? { allowAlwaysDisabled: true } : {}),
    ...(typeof vaultKeyRaw === 'string' && vaultKeyRaw.trim() ? { vaultKey: vaultKeyRaw.trim() } : {}),
    ...(typeof ticketIdRaw === 'string' && ticketIdRaw.trim() ? { ticketId: ticketIdRaw.trim() } : {}),
    ...(scopeText ? { scopePattern: scopeText } : {}),
    ...(typeof usernameRaw === 'string' && usernameRaw.trim() ? { username: usernameRaw.trim() } : {}),
    ...(typeof botNameRaw === 'string' && botNameRaw.trim() ? { botName: botNameRaw.trim() } : {}),
    ...(typeof decisionUidRaw === 'string' && decisionUidRaw.trim()
      ? { decisionUid: decisionUidRaw.trim() }
      : {}),
    ...(decisionIdNum > 0 ? { decisionId: decisionIdNum } : {}),
    ...(hydratedOptions.length > 0 ? { structuredOptions: hydratedOptions } : {}),
    ...(multiSelectRaw !== undefined ? { multiSelect: Boolean(multiSelectRaw) } : {}),
    ...(allowFreeTextRaw !== undefined ? { allowFreeText: allowFreeTextRaw !== false } : {}),
    ...(payloadObj ? { payloadJson: payloadObj } : {}),
    createdAtMs: Number(raw.createdAtMs ?? raw.created_ms ?? raw.created_at_ms ?? Date.now()) || Date.now(),
  };
}

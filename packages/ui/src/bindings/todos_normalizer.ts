import { parseInteractionContextRows, type InteractionContextRow } from '@botflow/core/state/approvals';
import { normalizeVaultGrantCardPayload, type VaultGrantCardPayload } from '@botflow/core/state/vault';
import { parseStructuredOptions, type StructuredOption } from './tasks_normalizers';

export type TodoKind = 'approval' | 'question' | 'takeover' | 'secure_store' | 'decision';
export type TodoId = string | number;
export interface TodoItem {
  id: TodoId; projId: number; convId: number; botId: number; kind: TodoKind; rawKind?: string;
  title: string; detail: string; status?: string; commandText?: string; dangerous?: boolean;
  allowAlwaysDisabled?: boolean; vaultKey?: string; ticketId?: string; scopePattern?: string;
  username?: string; botName?: string; decisionUid?: string; decisionId?: number;
  structuredOptions?: StructuredOption[]; multiSelect?: boolean; allowFreeText?: boolean;
  payloadJson?: Record<string, unknown>; expiresMs?: number; remainingMs?: number; expired?: boolean;
  contextRows?: readonly InteractionContextRow[]; vaultGrantCard?: VaultGrantCardPayload; createdAtMs: number;
}

export const CLOSED_TODO_STATUSES = new Set(['answered', 'resolved', 'expired', 'cancelled', 'canceled', 'closed', 'done']);
export const CLOSED_TODO_ACTIONS = new Set(['answered', 'removed', 'expired', 'closed', 'cancel', 'cancelled', 'canceled', 'resolved', 'done']);
export const CLOSED_TODO_EVENTS = new Set([
  'todo_answered', 'todo_expired', 'todo_cancelled', 'todo_canceled', 'todo_closed', 'todo_removed',
  'todo_resolved', 'todo_done', 'decision_todo_answered', 'decision_todo_closed', 'decision_todo_expired',
]);

const KIND_MAP: Readonly<Record<string, TodoKind>> = {
  question: 'question', elicitation: 'question', clarify: 'question', ask_question: 'question',
  takeover: 'takeover', browser_takeover: 'takeover', cua_takeover: 'takeover', computer_takeover: 'takeover', desktop_takeover: 'takeover',
  secure_store: 'secure_store', secure_input: 'secure_store', 'secure-input': 'secure_store', vault: 'secure_store', secret: 'secure_store',
  decision: 'decision', task_decision: 'decision',
};
export const normalizeTodoKind = (raw: unknown): TodoKind => KIND_MAP[String(raw ?? '').trim().toLowerCase()] ?? 'approval';

export function parseJsonContainer(raw: unknown): { obj?: Record<string, unknown>; arr?: unknown[]; parsed: boolean } {
  if (Array.isArray(raw)) return { arr: raw, parsed: true };
  if (raw && typeof raw === 'object') return { obj: raw as Record<string, unknown>, parsed: true };
  if (typeof raw === 'string' && raw.trim()) {
    try {
      const p: unknown = JSON.parse(raw.trim());
      if (Array.isArray(p)) return { arr: p, parsed: true };
      if (p && typeof p === 'object') return { obj: p as Record<string, unknown>, parsed: true };
    } catch {
      return { parsed: false };
    }
  }
  return { parsed: false };
}

export function pickNonEmptyStr(...values: unknown[]): string {
  for (const v of values) {
    if (typeof v === 'string' && v.trim()) return v.trim();
  }
  return '';
}

export function isValidTodoId(raw: unknown): boolean {
  if (raw === undefined || raw === null) return false;
  const s = String(raw).trim();
  return Boolean(s) && (!/^-?\d+$/.test(s) || Number(s) > 0);
}

export function normalizeTodoItem(raw: Record<string, unknown>): TodoItem | null {
  const rawId = raw.todo_id ?? raw.id;
  if (!isValidTodoId(rawId)) return null;
  const id = String(rawId).trim();
  const detailP = parseJsonContainer(raw.detail_json);
  const optionsP = parseJsonContainer(raw.options_json);
  const topP = parseJsonContainer(raw.payload_json ?? raw.payload);
  const detailObj = detailP.obj ?? {}, optionsObj = optionsP.obj ?? {};
  const nestedD = parseJsonContainer(detailObj.payload_json ?? detailObj.payload ?? detailObj.options_json);
  const nestedO = parseJsonContainer(optionsObj.payload_json ?? optionsObj.payload);
  const nestedT = parseJsonContainer(topP.obj?.payload_json ?? topP.obj?.payload);
  const mergedPayload: Record<string, unknown> = { ...(nestedO.obj ?? {}), ...(nestedD.obj ?? {}), ...(topP.obj ?? {}), ...(nestedT.obj ?? {}) };
  const payloadObj = Object.keys(mergedPayload).length > 0 ? mergedPayload : Object.keys(detailObj).length > 0 ? detailObj : undefined;
  const meta: Record<string, unknown> = { ...optionsObj, ...detailObj, ...mergedPayload };
  const fallbackArr = nestedT.arr ?? topP.arr ?? nestedD.arr ?? nestedO.arr ?? optionsP.arr ?? detailP.arr ?? null;
  const rawKindText = String(raw.kind ?? meta.kind ?? '').trim().toLowerCase();
  const kind = normalizeTodoKind(rawKindText);
  const title = pickNonEmptyStr(raw.title, raw.question, raw.prompt, meta.question, meta.prompt, meta.title) || '待处理请求';
  const detCand = pickNonEmptyStr(raw.detail, meta.summary, meta.detail, meta.context, meta.context_text, meta.description, meta.note, meta.reason, meta.prompt);
  const detail = detCand && detCand !== title ? detCand : !detailP.parsed && typeof raw.detail_json === 'string' ? raw.detail_json.trim() : '';
  const scopeText = pickNonEmptyStr(raw.scopePattern, raw.scope_pattern, raw.scope, raw.target_url, meta.scopePattern, meta.scope_pattern, meta.scope, meta.target_url, meta.origin);
  const decisionUid = pickNonEmptyStr(raw.decision_uid, raw.decisionUid, meta.decision_uid, meta.decisionUid, kind === 'decision' ? scopeText : '');
  const decisionId = Number(raw.decision_id ?? raw.decisionId ?? meta.decision_id ?? meta.decisionId ?? 0);
  const recId = String(meta.recommended_id ?? meta.recommendedId ?? '').trim();
  const opts = parseStructuredOptions(raw.structuredOptions ?? raw.options ?? meta.options ?? fallbackArr ?? meta);
  const structuredOptions = recId && opts.length > 0 ? opts.map((o) => (o.id === recId ? { ...o, recommended: true } : o)) : opts;
  const allowAlwaysDisabled = Boolean(raw.allow_always_disabled ?? raw.allowAlwaysDisabled ?? meta.allow_always_disabled ?? meta.allowAlwaysDisabled);
  const dangerous = Boolean(raw.dangerous ?? meta.dangerous) || allowAlwaysDisabled || String(raw.danger_level ?? meta.danger_level ?? '').trim().toLowerCase() === 'high' || scopeText.startsWith('admin_op:');
  const rawExp = Number(raw.expires_ms ?? raw.expiresMs ?? meta.expires_ms ?? meta.expiresMs ?? 0);
  const expiresMs = Number.isFinite(rawExp) && rawExp > 0 ? rawExp : 0;
  const rawRem = raw.remaining_ms ?? raw.remainingMs;
  const remainingMs = typeof rawRem === 'number' && Number.isFinite(rawRem) ? Math.max(0, rawRem) : undefined;
  const expired = typeof raw.expired === 'boolean' ? raw.expired : undefined;
  const multiSelect = raw.multiSelect ?? raw.multi_select ?? meta.multiSelect ?? meta.multi_select ?? meta.is_multi_select;
  const allowFreeText = raw.allowFreeText ?? raw.allow_free_text ?? meta.allowFreeText ?? meta.allow_free_text;
  const contextRows = parseInteractionContextRows(Object.keys(optionsObj).length > 0 ? optionsObj : meta);
  const vaultGrantCard = rawKindText === 'vault_grant_card' ? normalizeVaultGrantCardPayload({ ...meta, ...raw, todo_id: id, kind: 'vault_grant_card' }) : null;
  const cmd = pickNonEmptyStr(raw.commandText, raw.command_text, raw.command, meta.commandText, meta.command_text, meta.command);
  const vKey = pickNonEmptyStr(raw.vaultKey, raw.vault_key, meta.vaultKey, meta.vault_key);
  const tkt = pickNonEmptyStr(raw.ticketId, raw.ticket_id, meta.ticketId, meta.ticket_id);
  const usr = pickNonEmptyStr(raw.username, raw.account, meta.username, meta.account);
  const bName = pickNonEmptyStr(raw.botName, raw.bot_name, meta.botName, meta.bot_name);
  const status = typeof raw.status === 'string' ? raw.status.trim() : '';
  return {
    id, projId: Number(raw.projId ?? raw.proj_id ?? meta.proj_id ?? 0) || 0,
    convId: Number(raw.convId ?? raw.conv_id ?? meta.conv_id ?? 0) || 0,
    botId: Number(raw.botId ?? raw.bot_id ?? meta.bot_id ?? 0) || 0,
    kind, ...(rawKindText ? { rawKind: rawKindText } : {}), title, detail, ...(status ? { status } : {}),
    ...(cmd ? { commandText: cmd } : {}), dangerous, ...(allowAlwaysDisabled ? { allowAlwaysDisabled: true } : {}),
    ...(vKey ? { vaultKey: vKey } : {}), ...(tkt ? { ticketId: tkt } : {}), ...(scopeText ? { scopePattern: scopeText } : {}),
    ...(usr ? { username: usr } : {}), ...(bName ? { botName: bName } : {}),
    ...(decisionUid ? { decisionUid } : {}), ...(decisionId > 0 ? { decisionId } : {}),
    ...(structuredOptions.length > 0 ? { structuredOptions } : {}),
    ...(multiSelect !== undefined ? { multiSelect: Boolean(multiSelect) } : {}),
    ...(allowFreeText !== undefined ? { allowFreeText: allowFreeText !== false } : {}),
    ...(payloadObj ? { payloadJson: payloadObj } : {}), ...(expiresMs > 0 ? { expiresMs } : {}),
    ...(remainingMs !== undefined ? { remainingMs } : {}), ...(expired !== undefined ? { expired } : {}),
    ...(contextRows.length > 0 ? { contextRows } : {}), ...(vaultGrantCard ? { vaultGrantCard } : {}),
    createdAtMs: Number(raw.createdAtMs ?? raw.created_ms ?? raw.created_at_ms ?? Date.now()) || Date.now(),
  };
}

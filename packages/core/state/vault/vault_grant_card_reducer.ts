export const VAULT_APPROVAL_TIMEOUT_MS = 120_000;

export type VaultUsageKind = '*' | 'browser_autofill' | 'term_secret' | 'vault_run';
export type VaultGrantDecisionAction = 'allow_30m' | 'allow_once' | 'allow_bot' | 'deny';

export const VAULT_GRANT_ACTIONS: readonly VaultGrantDecisionAction[] = [
  'allow_30m',
  'allow_once',
  'deny',
];

/**
 * Frozen BF_TOPIC_SEC_TODO payload for BF-750 / S1226-200321 vault_grant_card
 * (aligned with BE_VAULT_30M_LEASE_CONTRACT.md & backward-compatible w/ fb942e77).
 */
export interface VaultGrantCardPayload {
  readonly todo_id: string;
  readonly kind: 'vault_grant_card';
  readonly proj_id: number;
  readonly bot_id: number;
  readonly bot_name: string;
  readonly ref_id: string;
  readonly scope: string;
  readonly owner_device_id: string;
  readonly target_device_id: string;
  readonly usage_kind: VaultUsageKind;
  readonly target_origin_or_cmd: string;
  readonly pre_request?: boolean;
  readonly reason?: string;
  readonly lease_ttl_sec?: number;
  readonly actions: readonly VaultGrantDecisionAction[];
  readonly expires_ms: number;
}

/** Canonical 4610 sec.todo.answer request body — strictly /todo_id + /action (ZERO answer key). */
export interface VaultGrantAnswerRequest {
  readonly todo_id: string;
  readonly action: VaultGrantDecisionAction;
}

function normalizeUsageKind(raw: unknown): VaultUsageKind {
  const s = String(raw ?? '').trim().toLowerCase();
  if (s === '*') return '*';
  if (s === 'term_secret') return 'term_secret';
  if (s === 'vault_run') return 'vault_run';
  return 'browser_autofill';
}

function normalizeActions(raw: unknown): readonly VaultGrantDecisionAction[] {
  if (!Array.isArray(raw)) return VAULT_GRANT_ACTIONS;
  const out: VaultGrantDecisionAction[] = [];
  for (const item of raw) {
    if (
      item === 'allow_30m' ||
      item === 'allow_once' ||
      item === 'allow_bot' ||
      item === 'deny'
    ) {
      if (!out.includes(item)) out.push(item);
    }
  }
  return out.length > 0 ? out : VAULT_GRANT_ACTIONS;
}

export function normalizeVaultGrantCardPayload(
  raw: Record<string, unknown>,
  fallbackNowMs = 0,
): VaultGrantCardPayload | null {
  const kind = String(raw.kind ?? '').trim().toLowerCase();
  if (kind !== 'vault_grant_card') return null;
  const todoId = String(raw.todo_id ?? raw.id ?? '').trim();
  if (!todoId) return null;

  const rawExpires = Number(raw.expires_ms ?? raw.expiresMs ?? 0);
  const expiresMs =
    Number.isFinite(rawExpires) && rawExpires > 0
      ? rawExpires
      : fallbackNowMs > 0
        ? fallbackNowMs + VAULT_APPROVAL_TIMEOUT_MS
        : 0;

  return {
    todo_id: todoId,
    kind: 'vault_grant_card',
    proj_id: Number(raw.proj_id ?? raw.projId ?? 0) || 0,
    bot_id: Number(raw.bot_id ?? raw.botId ?? 0) || 0,
    bot_name: String(raw.bot_name ?? raw.botName ?? '').trim() || 'Bot',
    ref_id: String(raw.ref_id ?? raw.refId ?? '').trim(),
    scope: String(raw.scope ?? raw.scope_pattern ?? '').trim(),
    owner_device_id: String(raw.owner_device_id ?? raw.ownerDeviceId ?? '').trim(),
    target_device_id: String(raw.target_device_id ?? raw.targetDeviceId ?? '').trim(),
    usage_kind: normalizeUsageKind(raw.usage_kind ?? raw.usageKind),
    target_origin_or_cmd: String(
      raw.target_origin_or_cmd ?? raw.targetOriginOrCmd ?? raw.command_text ?? '',
    ).trim(),
    pre_request: Boolean(raw.pre_request ?? raw.preRequest),
    reason: String(raw.reason ?? '').trim(),
    lease_ttl_sec: Number(raw.lease_ttl_sec ?? raw.leaseTtlSec ?? 1800) || 1800,
    actions: normalizeActions(raw.actions),
    expires_ms: expiresMs,
  };
}

/**
 * Builds canonical 4610 sec.todo.answer body matching live bf_rpc_dispatch_sec_todo.c:455-469 & :553.
 */
export function buildVaultGrantAnswerPayload(
  todoId: string,
  action: VaultGrantDecisionAction,
): VaultGrantAnswerRequest {
  const cleanId = todoId.trim();
  if (!cleanId) {
    throw new Error('VAULT_GRANT_TODO_ID_REQUIRED');
  }
  return {
    todo_id: cleanId,
    action,
  };
}

export type VaultGrantCardReducerEvent =
  | { readonly type: 'upsert'; readonly card: VaultGrantCardPayload }
  | { readonly type: 'cas_settled'; readonly todoId: string }
  | { readonly type: 'prune_expired'; readonly serverNowMs: number; readonly graceMs?: number };

export function reduceVaultGrantCards(
  cards: readonly VaultGrantCardPayload[],
  event: VaultGrantCardReducerEvent,
): readonly VaultGrantCardPayload[] {
  if (event.type === 'cas_settled') {
    const target = event.todoId.trim();
    if (!target) return cards;
    return cards.filter((c) => c.todo_id !== target);
  }
  if (event.type === 'prune_expired') {
    const grace = event.graceMs ?? 2_000;
    return cards.filter((c) => c.expires_ms <= 0 || event.serverNowMs < c.expires_ms + grace);
  }
  const idx = cards.findIndex((c) => c.todo_id === event.card.todo_id);
  const next = idx >= 0 ? cards.map((c, i) => (i === idx ? event.card : c)) : [...cards, event.card];
  return next.sort((a, b) => (a.expires_ms || Number.MAX_SAFE_INTEGER) - (b.expires_ms || Number.MAX_SAFE_INTEGER));
}

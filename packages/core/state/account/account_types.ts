/**
 * L1 state domain types for BF-836 multi-account login, switching & isolation.
 * Mirrors BE 6441..6444 / 6404 / 6421 additive fields cleanly.
 */

import {
  scopeKeyForAccount,
  type AccountScopeKey,
  type AccountVaultV2,
  type AccountVaultV2Entry,
} from '../../transport';

export type { AccountScopeKey, AccountVaultV2, AccountVaultV2Entry };

export type AccountSwitchMode = 'drain' | 'reject' | 'force';

export interface AccountSummary {
  readonly account_id: string;
  readonly label: string;
  readonly email_or_handle?: string;
  readonly role?: string;
  readonly group_tag_prefix: string;
  readonly auth_epoch: number;
  readonly is_active: boolean;
  readonly last_used_at_ms?: number;
}

export interface AccountIdentityState {
  readonly active_account_id: string;
  readonly account_count: number;
  readonly group_tag_prefix: string;
  readonly auth_epoch: number;
  readonly last_switch_error: string;
  readonly pending_cleanup_account_ids: readonly string[];
  readonly scope_key: AccountScopeKey;
  readonly accounts: readonly AccountSummary[];
}

export interface AccountSwitchRequest {
  readonly account_id: string;
  readonly mode?: AccountSwitchMode;
  readonly drain_grace_ms?: number;
}

export interface AccountSwitchResponse {
  readonly ok: boolean;
  readonly active_account_id?: string;
  readonly auth_epoch?: number;
  readonly restart_required?: boolean;
  readonly busy_bot_ids?: readonly number[];
  readonly error_code?: string;
  readonly error_message?: string;
}

export function resolveAccountSwitchMode(raw: unknown): AccountSwitchMode {
  if (raw === 'reject' || raw === 'force' || raw === 'drain') return raw;
  return 'drain';
}

export function createInitialAccountIdentityState(): AccountIdentityState {
  return {
    active_account_id: '',
    account_count: 0,
    group_tag_prefix: '',
    auth_epoch: 0,
    last_switch_error: '',
    pending_cleanup_account_ids: [],
    scope_key: 'default',
    accounts: [],
  };
}

function normalizeAccountSummary(raw: unknown, activeId: string): AccountSummary | null {
  if (!raw || typeof raw !== 'object' || Array.isArray(raw)) return null;
  const r = raw as Record<string, unknown>;
  const accountId = typeof r.account_id === 'string' ? r.account_id.trim() : '';
  if (!accountId) return null;
  const label = typeof r.label === 'string' && r.label.trim() ? r.label.trim() : accountId;
  const authEpoch = typeof r.auth_epoch === 'number' && Number.isFinite(r.auth_epoch) ? r.auth_epoch : 0;
  return {
    account_id: accountId,
    label,
    ...(typeof r.email_or_handle === 'string' && r.email_or_handle.trim()
      ? { email_or_handle: r.email_or_handle.trim() }
      : {}),
    ...(typeof r.role === 'string' && r.role.trim() ? { role: r.role.trim() } : {}),
    group_tag_prefix: typeof r.group_tag_prefix === 'string' ? r.group_tag_prefix.trim() : '',
    auth_epoch: authEpoch,
    is_active: typeof r.is_active === 'boolean' ? r.is_active : accountId === activeId,
    ...(typeof r.last_used_at_ms === 'number' && Number.isFinite(r.last_used_at_ms)
      ? { last_used_at_ms: r.last_used_at_ms }
      : {}),
  };
}

export function normalizeAccountIdentityState(
  raw: Record<string, unknown> | null | undefined,
): AccountIdentityState {
  if (!raw || typeof raw !== 'object' || Array.isArray(raw)) {
    return createInitialAccountIdentityState();
  }
  const activeId = typeof raw.active_account_id === 'string' ? raw.active_account_id.trim() : '';
  const rawAccounts = Array.isArray(raw.accounts) ? raw.accounts : [];
  const accounts = rawAccounts
    .map((item) => normalizeAccountSummary(item, activeId))
    .filter((item): item is AccountSummary => item !== null);
  const activeEntry = accounts.find((item) => item.account_id === activeId);
  const rawCount = typeof raw.account_count === 'number' && Number.isFinite(raw.account_count)
    ? Math.max(0, Math.floor(raw.account_count))
    : accounts.length;
  const pendingIds = Array.isArray(raw.pending_cleanup_account_ids)
    ? raw.pending_cleanup_account_ids
        .filter((v): v is string => typeof v === 'string' && v.trim().length > 0)
        .map((v) => v.trim())
    : [];
  const groupTagPrefix =
    (typeof raw.group_tag_prefix === 'string' && raw.group_tag_prefix.trim()) ||
    activeEntry?.group_tag_prefix ||
    '';
  const authEpoch =
    typeof raw.auth_epoch === 'number' && Number.isFinite(raw.auth_epoch)
      ? raw.auth_epoch
      : (activeEntry?.auth_epoch ?? 0);
  return {
    active_account_id: activeId,
    account_count: Math.max(rawCount, accounts.length),
    group_tag_prefix: groupTagPrefix,
    auth_epoch: authEpoch,
    last_switch_error: typeof raw.last_switch_error === 'string' ? raw.last_switch_error : '',
    pending_cleanup_account_ids: pendingIds,
    scope_key: scopeKeyForAccount(activeId),
    accounts,
  };
}

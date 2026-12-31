/**
 * Pure L0 transport multi-account session isolation & epoch barrier (BF-836).
 * 0 DOM globals, 0 Svelte, 0 L1 state imports.
 */

export const ACCOUNTS_VAULT_V2_KEY = 'bf_accounts_vault_v2' as const;
export const PAIRED_PRIMARY_V1_KEY = 'bf_paired_primary_v1' as const;
export const RPC_STALE_SESSION_EPOCH_CODE = -1002;
export const RPC_STALE_SESSION_EPOCH_NAME = 'RPC_STALE_SESSION_EPOCH' as const;

export type AccountScopeKey = string;

export interface AccountSessionIdentity {
  readonly accountId: string;
  readonly groupTagPrefix: string;
  readonly authEpoch: number;
  readonly scopeKey: AccountScopeKey;
}

export interface AccountVaultV2Entry {
  readonly accountId: string;
  readonly label: string;
  readonly emailOrHandle?: string;
  readonly primaryDeviceId?: string;
  readonly primaryDeviceName?: string;
  readonly apiBaseUrl: string;
  readonly wsUrl: string;
  readonly authToken: string;
  readonly spkiFingerprint?: string;
  readonly groupTagPrefix?: string;
  readonly lastUsedAtMs: number;
}

export interface AccountVaultV2 {
  readonly version: 2;
  readonly activeAccountId: string;
  readonly accounts: readonly AccountVaultV2Entry[];
}

export interface AccountSwitchTicket {
  readonly epoch: number;
  readonly signal: AbortSignal;
  readonly targetAccountId?: string;
}

export interface GroupTagCheckResult {
  readonly ok: boolean;
  readonly reason?: 'empty_expected_prefix' | 'empty_actual_tag' | 'group_tag_mismatch';
}

export function scopeKeyForAccount(accountId: string | null | undefined): AccountScopeKey {
  const clean = String(accountId ?? '').trim().replace(/[^a-zA-Z0-9_-]/g, '');
  if (!clean) return 'default';
  return clean.startsWith('acct_') ? clean.slice(0, 64) : `acct_${clean.slice(0, 56)}`;
}

export function assertGroupTagMatch(
  expectedPrefix: string | null | undefined,
  actualTag: string | null | undefined,
): GroupTagCheckResult {
  const expected = typeof expectedPrefix === 'string' ? expectedPrefix.trim() : '';
  if (!expected) return { ok: false, reason: 'empty_expected_prefix' };
  const actual = typeof actualTag === 'string' ? actualTag.trim() : '';
  if (!actual) return { ok: false, reason: 'empty_actual_tag' };
  if (actual === expected) return { ok: true };
  if (/[:/._-]$/.test(expected)) {
    return actual.startsWith(expected) ? { ok: true } : { ok: false, reason: 'group_tag_mismatch' };
  }
  const next = actual.startsWith(expected) ? actual.charAt(expected.length) : '';
  return next === ':' || next === '/' || next === '.' || next === '_' || next === '-'
    ? { ok: true }
    : { ok: false, reason: 'group_tag_mismatch' };
}

function nonEmptyStr(val: unknown): string { return typeof val === 'string' ? val.trim() : ''; }

function normalizeVaultEntry(raw: unknown): AccountVaultV2Entry | null {
  if (!raw || typeof raw !== 'object' || Array.isArray(raw)) return null;
  const r = raw as Record<string, unknown>;
  const accountId = nonEmptyStr(r.accountId);
  const apiBaseUrl = nonEmptyStr(r.apiBaseUrl);
  const wsUrl = nonEmptyStr(r.wsUrl);
  const authToken = typeof r.authToken === 'string' ? r.authToken : '';
  if (!accountId || !apiBaseUrl || !wsUrl || !authToken) return null;
  const emailOrHandle = nonEmptyStr(r.emailOrHandle);
  const primaryDeviceId = nonEmptyStr(r.primaryDeviceId);
  const primaryDeviceName = nonEmptyStr(r.primaryDeviceName);
  const groupTagPrefix = nonEmptyStr(r.groupTagPrefix);
  return {
    accountId, label: nonEmptyStr(r.label) || accountId,
    ...(emailOrHandle ? { emailOrHandle } : {}),
    ...(primaryDeviceId ? { primaryDeviceId } : {}),
    ...(primaryDeviceName ? { primaryDeviceName } : {}),
    apiBaseUrl, wsUrl, authToken,
    spkiFingerprint: /^http:\/\//i.test(apiBaseUrl) ? '' : (typeof r.spkiFingerprint === 'string' ? r.spkiFingerprint : ''),
    ...(groupTagPrefix ? { groupTagPrefix } : {}),
    lastUsedAtMs: typeof r.lastUsedAtMs === 'number' && Number.isFinite(r.lastUsedAtMs) ? r.lastUsedAtMs : 0,
  };
}

export function parseAccountsVaultV2(raw: string | null | undefined): AccountVaultV2 | null {
  if (typeof raw !== 'string' || !raw.trim()) return null;
  let parsed: unknown;
  try { parsed = JSON.parse(raw); } catch { return null; }
  if (!parsed || typeof parsed !== 'object' || Array.isArray(parsed)) return null;
  const obj = parsed as Record<string, unknown>;
  if (obj.version !== 2 || !Array.isArray(obj.accounts)) return null;
  const seen = new Set<string>();
  const accounts: AccountVaultV2Entry[] = [];
  for (const item of obj.accounts) {
    const entry = normalizeVaultEntry(item);
    if (!entry || seen.has(entry.accountId)) continue;
    seen.add(entry.accountId);
    accounts.push(entry);
  }
  const reqActive = nonEmptyStr(obj.activeAccountId);
  return { version: 2, activeAccountId: seen.has(reqActive) ? reqActive : (accounts[0]?.accountId ?? ''), accounts };
}

export function serializeAccountsVaultV2(vault: AccountVaultV2): string {
  const accounts = vault.accounts.map(normalizeVaultEntry).filter((i): i is AccountVaultV2Entry => i !== null);
  const activeAccountId = accounts.some((a) => a.accountId === vault.activeAccountId)
    ? vault.activeAccountId
    : (accounts[0]?.accountId ?? '');
  return JSON.stringify({ version: 2, activeAccountId, accounts });
}

export function buildV1CompatMirrorFromVaultV2(vault: AccountVaultV2): string | null {
  const active = vault.accounts.find((a) => a.accountId === vault.activeAccountId) ?? vault.accounts[0];
  if (!active) return null;
  return JSON.stringify({
    apiBaseUrl: active.apiBaseUrl, wsUrl: active.wsUrl, authToken: active.authToken,
    ...(active.primaryDeviceId ? { primaryDeviceId: active.primaryDeviceId } : {}),
    ...(active.primaryDeviceName ? { primaryDeviceName: active.primaryDeviceName } : {}),
    spkiFingerprint: /^http:\/\//i.test(active.apiBaseUrl) ? '' : (active.spkiFingerprint ?? ''),
  });
}

export function migrateV1ToAccountsVaultV2(
  v1Raw: string | null | undefined,
  fallbackAccountId = 'acct_primary',
): AccountVaultV2 | null {
  if (typeof v1Raw !== 'string' || !v1Raw.trim()) return null;
  let parsed: unknown;
  try { parsed = JSON.parse(v1Raw); } catch { return null; }
  if (!parsed || typeof parsed !== 'object' || Array.isArray(parsed)) return null;
  const r = parsed as Record<string, unknown>;
  const accountId = scopeKeyForAccount(nonEmptyStr(r.accountId) || nonEmptyStr(r.primaryDeviceId) || fallbackAccountId);
  const entry = normalizeVaultEntry({ ...r, accountId, label: nonEmptyStr(r.primaryDeviceName) || accountId, lastUsedAtMs: Date.now() });
  return entry ? { version: 2, activeAccountId: entry.accountId, accounts: [entry] } : null;
}

export type SessionBarrierListener = (epoch: number, identity: AccountSessionIdentity) => void;

export class AccountSessionBarrier {
  private epoch = 1;
  private controller = new AbortController();
  private identity: AccountSessionIdentity = { accountId: '', groupTagPrefix: '', authEpoch: 0, scopeKey: 'default' };
  private rollbackIdentity: AccountSessionIdentity | null = null;
  private switching = false;
  private readonly listeners = new Set<SessionBarrierListener>();

  get sessionEpoch(): number { return this.epoch; }
  get signal(): AbortSignal { return this.controller.signal; }
  get currentIdentity(): AccountSessionIdentity { return this.identity; }
  get isSwitching(): boolean { return this.switching; }
  isCurrentEpoch(epoch: number): boolean { return epoch === this.epoch; }
  onChange(cb: SessionBarrierListener): () => void {
    this.listeners.add(cb);
    return () => { this.listeners.delete(cb); };
  }
  private emit(): void {
    for (const cb of this.listeners) { try { cb(this.epoch, this.identity); } catch (err) { void err; } }
  }

  beginSwitch(targetAccountId?: string): AccountSwitchTicket {
    if (!this.switching) this.rollbackIdentity = this.identity;
    this.switching = true;
    this.epoch += 1;
    const prev = this.controller;
    this.controller = new AbortController();
    prev.abort('account_switch');
    this.emit();
    return { epoch: this.epoch, signal: this.controller.signal, ...(targetAccountId ? { targetAccountId } : {}) };
  }

  commitIdentity(next: { accountId: string; groupTagPrefix?: string; authEpoch?: number }): number {
    const accountId = String(next.accountId ?? '').trim();
    this.identity = {
      accountId,
      groupTagPrefix: String(next.groupTagPrefix ?? '').trim(),
      authEpoch: typeof next.authEpoch === 'number' && Number.isFinite(next.authEpoch) ? next.authEpoch : 0,
      scopeKey: scopeKeyForAccount(accountId),
    };
    this.rollbackIdentity = null;
    this.switching = false;
    this.emit();
    return this.epoch;
  }

  rollback(): number {
    this.epoch += 1;
    const prev = this.controller;
    this.controller = new AbortController();
    prev.abort('account_switch_rollback');
    if (this.rollbackIdentity) this.identity = this.rollbackIdentity;
    this.rollbackIdentity = null;
    this.switching = false;
    this.emit();
    return this.epoch;
  }

  assertTag(actualTag: string | null | undefined): GroupTagCheckResult {
    return assertGroupTagMatch(this.identity.groupTagPrefix, actualTag);
  }
}

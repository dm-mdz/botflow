/**
 * L1 Vault domain: S1226-200321 role-agnostic 30-minute (1800s) Vault lease helpers.
 * Compatible with both current fb942e77 core and upcoming #41874 Vault lease backend:
 *  - No per-role / per-bot pre-check configuration; whoever needs a credential requests
 *    (on-demand or in advance) and activates a 30-minute lease upon user approval.
 *  - Within 30 minutes (1800s), no repeated approval prompt is required.
 *  - After 30 minutes (nowMs >= expiresAtMs), lease expires and re-approval is required.
 * Pure TypeScript only; zero DOM, Svelte, or RPC imports.
 */

export const VAULT_LEASE_TTL_SEC = 1800 as const;
export const VAULT_LEASE_TTL_MS = 1_800_000 as const;

export type VaultLeaseRequestOrigin = 'on_demand' | 'advance';
export type VaultLeaseStatus = 'active' | 'expired' | 'revoked' | 'none';

export interface VaultLeaseRecord {
  readonly grantId: string;
  readonly refId: string;
  readonly scope: string;
  readonly usageKind: string;
  readonly mode: string;
  readonly botId: number;
  readonly callerDeviceId: string;
  readonly targetDeviceId: string;
  readonly requesterLabel: string;
  readonly roleAgnostic: true;
  readonly origin: VaultLeaseRequestOrigin;
  readonly grantedAtMs: number;
  readonly expiresAtMs: number;
  readonly revokedAtMs: number;
  readonly ttlSec: number;
  readonly revoked: boolean;
}

export interface VaultLeaseSummary {
  readonly status: VaultLeaseStatus;
  readonly active: boolean;
  readonly remainingSec: number;
  readonly remainingMs: number;
  readonly expiresAtMs: number;
  readonly needsReapproval: boolean;
}

export interface VaultLeaseLookupQuery {
  readonly refId?: string;
  readonly scope?: string;
  readonly usageKind?: string;
}

export interface AdvanceVaultLeaseInput {
  readonly refId: string;
  readonly scope?: string;
  readonly usageKind?: string;
  readonly botId?: number;
  readonly ttlSec?: number;
}

export interface VaultGrantDecisionLeaseInput {
  readonly todoId: string;
  readonly approve: boolean;
  readonly action?: 'allow_30m' | 'allow_once' | 'allow_bot' | 'deny';
  readonly ttlSec?: number;
}

function readPositiveInt(val: unknown, fallback = 0): number {
  const n = Number(val);
  return Number.isFinite(n) && n > 0 ? Math.trunc(n) : fallback;
}

function readTrimmed(val: unknown): string {
  return typeof val === 'string' ? val.trim() : '';
}

export function normalizeVaultLeaseRecord(
  raw: Record<string, unknown>,
  nowMs = Date.now(),
): VaultLeaseRecord | null {
  const grantId = readTrimmed(raw.grant_id ?? raw.grantId ?? raw.id);
  const refId = readTrimmed(raw.ref_id ?? raw.refId);
  const scope = readTrimmed(raw.scope_pattern ?? raw.scope);
  if (!grantId && !refId && !scope) return null;

  const ttlSec = readPositiveInt(raw.ttl_sec ?? raw.ttlSec ?? raw.lease_ttl_sec, VAULT_LEASE_TTL_SEC);
  const grantedAtMs = readPositiveInt(
    raw.granted_at_ms ?? raw.grantedAtMs ?? raw.created_ms ?? raw.updated_ms,
    nowMs,
  );
  const explicitExpiresMs = readPositiveInt(raw.expires_at_ms ?? raw.expiresAtMs ?? raw.expires_ms, 0);
  const explicitRemainingMs = readPositiveInt(raw.remaining_ms ?? raw.remainingMs, 0);
  const expiresAtMs =
    explicitExpiresMs > 0
      ? explicitExpiresMs
      : explicitRemainingMs > 0
        ? nowMs + explicitRemainingMs
        : raw.expired === true
          ? nowMs
          : grantedAtMs + ttlSec * 1000;
  const originRaw = readTrimmed(raw.origin ?? raw.request_origin).toLowerCase();
  const origin: VaultLeaseRequestOrigin =
    originRaw === 'advance' || raw.pre_request === true ? 'advance' : 'on_demand';
  const botId = readPositiveInt(raw.bot_id ?? raw.botId, 0);
  const requesterLabel =
    readTrimmed(raw.requester_name ?? raw.requesterLabel ?? raw.bot_name) ||
    (botId > 0 ? `Bot #${botId}` : 'Any Bot');
  const revokedAtMs = readPositiveInt(raw.revoked_ms ?? raw.revokedAtMs, 0);
  const revoked =
    Boolean(raw.revoked) ||
    revokedAtMs > 0 ||
    readTrimmed(raw.status).toLowerCase() === 'revoked';

  return {
    grantId: grantId || `lease_${refId || scope}_${grantedAtMs}`,
    refId,
    scope: scope || '*',
    usageKind: readTrimmed(raw.usage_kind ?? raw.usageKind) || '*',
    mode: readTrimmed(raw.mode) || 'lease',
    botId,
    callerDeviceId: readTrimmed(raw.caller_device_id ?? raw.callerDeviceId),
    targetDeviceId: readTrimmed(raw.target_device_id ?? raw.targetDeviceId),
    requesterLabel,
    roleAgnostic: true,
    origin,
    grantedAtMs,
    expiresAtMs,
    revokedAtMs,
    ttlSec,
    revoked,
  };
}

export function normalizeVaultLeaseList(
  raw: unknown,
  nowMs = Date.now(),
): VaultLeaseRecord[] {
  if (!raw || typeof raw !== 'object') return [];
  const rec = raw as Record<string, unknown>;
  const rows = Array.isArray(rec.leases)
    ? rec.leases
    : Array.isArray(rec.grants)
      ? rec.grants
      : Array.isArray(rec.items)
        ? rec.items
        : [];
  const out: VaultLeaseRecord[] = [];
  for (const row of rows) {
    if (!row || typeof row !== 'object') continue;
    const parsed = normalizeVaultLeaseRecord(row as Record<string, unknown>, nowMs);
    if (parsed) out.push(parsed);
  }
  return out;
}

export function evaluateVaultLeaseStatus(
  lease: VaultLeaseRecord | null | undefined,
  nowMs = Date.now(),
): VaultLeaseSummary {
  if (!lease) {
    return {
      status: 'none',
      active: false,
      remainingSec: 0,
      remainingMs: 0,
      expiresAtMs: 0,
      needsReapproval: true,
    };
  }
  if (lease.revoked) {
    return {
      status: 'revoked',
      active: false,
      remainingSec: 0,
      remainingMs: 0,
      expiresAtMs: lease.expiresAtMs,
      needsReapproval: true,
    };
  }
  const remainingMs = Math.max(0, lease.expiresAtMs - nowMs);
  const active = remainingMs > 0;
  return {
    status: active ? 'active' : 'expired',
    active,
    remainingSec: active ? Math.ceil(remainingMs / 1000) : 0,
    remainingMs,
    expiresAtMs: lease.expiresAtMs,
    needsReapproval: !active,
  };
}

/**
 * Role-agnostic active lease lookup: ignores bot role / bot_id so any requester
 * reuses an approved credential lease within the 30-minute window without re-applying.
 */
export function findActiveVaultLease(
  leases: readonly VaultLeaseRecord[],
  query: VaultLeaseLookupQuery,
  nowMs = Date.now(),
): VaultLeaseRecord | null {
  const targetRefId = (query.refId ?? '').trim();
  const targetScope = (query.scope ?? '').trim();
  const targetUsage = (query.usageKind ?? '').trim();
  let best: VaultLeaseRecord | null = null;
  for (const lease of leases) {
    if (lease.revoked) continue;
    if (lease.expiresAtMs <= nowMs) continue;
    const matchesTarget =
      (targetRefId.length > 0 && lease.refId === targetRefId) ||
      (targetScope.length > 0 && lease.scope === targetScope);
    if (!matchesTarget) continue;
    if (
      targetUsage &&
      lease.usageKind &&
      lease.usageKind !== targetUsage &&
      lease.usageKind !== '*' &&
      lease.usageKind !== 'any'
    ) {
      continue;
    }
    if (!best || lease.expiresAtMs > best.expiresAtMs) {
      best = lease;
    }
  }
  return best;
}

/**
 * Builds wire request for Settings pre-grant 30-minute Vault lease (`sec.vault.grant.set` 4621).
 * Aligned with BE_VAULT_30M_LEASE_CONTRACT.md (#41874) & backward-compatible with fb942e77.
 */
export function buildAdvanceVaultLeaseReq(input: AdvanceVaultLeaseInput): Record<string, unknown> {
  const ttlSec = readPositiveInt(input.ttlSec, VAULT_LEASE_TTL_SEC);
  return {
    ref_id: input.refId.trim(),
    ...(typeof input.botId === 'number' && input.botId > 0 ? { bot_id: Math.trunc(input.botId) } : {}),
    usage_kind: input.usageKind?.trim() || '*',
    scope_pattern: input.scope?.trim() || '*',
    mode: 'lease',
    ttl_sec: ttlSec,
  };
}

/**
 * Builds canonical wire request for `sec.todo.answer` (4610) aligned with BE_VAULT_30M_LEASE_CONTRACT.md:
 * prefers `action: 'allow_30m'` (tolerates legacy `'allow_bot'` / `'allow_once'` / `'deny'`).
 */
export function buildVaultGrantDecisionWithLeaseReq(
  input: VaultGrantDecisionLeaseInput,
): Record<string, unknown> {
  const action = input.approve ? (input.action ?? 'allow_30m') : 'deny';
  return {
    todo_id: input.todoId.trim(),
    action,
  };
}

export function formatVaultLeaseRemaining(remainingSec: number, isEn = false): string {
  const safe = Math.max(0, Math.trunc(remainingSec));
  if (safe <= 0) return isEn ? 'Expired' : '已过期';
  const mins = Math.floor(safe / 60);
  const secs = safe % 60;
  if (mins === 0) return isEn ? `${secs}s` : `${secs}秒`;
  return isEn ? `${mins}m ${String(secs).padStart(2, '0')}s` : `${mins}分${String(secs).padStart(2, '0')}秒`;
}

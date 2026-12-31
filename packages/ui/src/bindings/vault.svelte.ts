import {
  buildAdvanceVaultLeaseReq,
  buildVaultGrantDecisionWithLeaseReq,
  evaluateVaultLeaseStatus,
  findActiveVaultLease,
  normalizeVaultLeaseList,
  normalizeVaultLeaseRecord,
  VAULT_LEASE_TTL_SEC,
  type AdvanceVaultLeaseInput,
  type VaultLeaseRecord,
  type VaultLeaseSummary,
} from '@botflow/core/state/vault';
import { rpcClient } from '../rpc/client';

export type { AdvanceVaultLeaseInput, VaultLeaseRecord, VaultLeaseSummary };
export { VAULT_LEASE_TTL_SEC };

export interface VaultMetaItem {
  ref_id: string;
  scope: string;
  username: string;
  note: string;
  source: string;
  updated_ms: number;
  last_used_ms: number;
}

export function parseVaultMetaItems(raw: unknown): VaultMetaItem[] {
  if (typeof raw !== 'object' || raw === null) return [];
  const list = (raw as { items?: unknown }).items;
  if (!Array.isArray(list)) return [];
  const out: VaultMetaItem[] = [];
  for (const row of list) {
    if (typeof row !== 'object' || row === null) continue;
    const r = row as Record<string, unknown>;
    const refId = typeof r.ref_id === 'string' ? r.ref_id.trim() : '';
    if (!refId) continue;
    out.push({
      ref_id: refId,
      scope: typeof r.scope === 'string' ? r.scope : '',
      username: typeof r.username === 'string' ? r.username : '',
      note: typeof r.note === 'string' ? r.note : '',
      source: typeof r.source === 'string' ? r.source : '',
      updated_ms: typeof r.updated_ms === 'number' && Number.isFinite(r.updated_ms) ? r.updated_ms : 0,
      last_used_ms:
        typeof r.last_used_ms === 'number' && Number.isFinite(r.last_used_ms) ? r.last_used_ms : 0,
    });
  }
  return out;
}

/**
 * Metadata-only reactive store for the local Password Vault.
 * Strictly zero plaintext secrets ever enter this store.
 */
class VaultStore {
  items = $state<VaultMetaItem[]>([]);
  leases = $state<VaultLeaseRecord[]>([]);
  loading = $state(false);
  leasesLoading = $state(false);
  loaded = $state(false);
  dirty = $state(false);
  loadError = $state<string | null>(null);
  version = $state(0);

  get count(): number {
    return this.items.length;
  }

  markDirty(): void {
    this.dirty = true;
    this.version += 1;
  }

  getActiveLease(refId: string, usageKind?: string, nowMs = Date.now()): VaultLeaseRecord | null {
    return findActiveVaultLease(this.leases, { refId, usageKind }, nowMs);
  }

  hasActiveLease(refId: string, usageKind?: string, nowMs = Date.now()): boolean {
    return this.getActiveLease(refId, usageKind, nowMs) !== null;
  }

  getLeaseSummary(refId: string, usageKind?: string, nowMs = Date.now()): VaultLeaseSummary {
    const active = this.getActiveLease(refId, usageKind, nowMs);
    if (active) return evaluateVaultLeaseStatus(active, nowMs);
    const latestForRef = this.leases
      .filter((l) => l.refId === refId && (!usageKind || l.usageKind === usageKind))
      .sort((a, b) => b.expiresAtMs - a.expiresAtMs)[0];
    return evaluateVaultLeaseStatus(latestForRef ?? null, nowMs);
  }

  async refreshLeases(nowMs = Date.now()): Promise<VaultLeaseRecord[]> {
    this.leasesLoading = true;
    try {
      const res = await rpcClient.call<unknown>('sec.vault.grant.list', {});
      const parsed = normalizeVaultLeaseList(res, nowMs);
      this.leases = parsed;
      return parsed;
    } finally {
      this.leasesLoading = false;
    }
  }

  async requestAdvanceLease(
    input: AdvanceVaultLeaseInput,
    nowMs = Date.now(),
  ): Promise<VaultLeaseRecord> {
    const req = buildAdvanceVaultLeaseReq(input);
    const res = await rpcClient.call<Record<string, unknown>>('sec.vault.grant.set', req);
    const ttlSec = input.ttlSec ?? VAULT_LEASE_TTL_SEC;
    const lease =
      normalizeVaultLeaseRecord(
        {
          ...req,
          ...(res && typeof res === 'object' ? res : {}),
          granted_at_ms: Number(res?.granted_at_ms ?? nowMs) || nowMs,
          expires_at_ms: Number(res?.expires_at_ms ?? res?.expires_ms ?? nowMs + ttlSec * 1000),
          origin: 'advance',
        },
        nowMs,
      ) ??
      normalizeVaultLeaseRecord(
        {
          grant_id: `lease_${input.refId}_${nowMs}`,
          ref_id: input.refId,
          scope: input.scope ?? '',
          usage_kind: input.usageKind ?? 'vault_run',
          granted_at_ms: nowMs,
          expires_at_ms: nowMs + ttlSec * 1000,
          ttl_sec: ttlSec,
          origin: 'advance',
        },
        nowMs,
      )!;
    this.leases = [
      ...this.leases.filter((l) => l.grantId !== lease.grantId),
      lease,
    ];
    this.version += 1;
    return lease;
  }

  async revokeLease(grantId: string): Promise<void> {
    const target = this.leases.find((l) => l.grantId === grantId);
    await rpcClient.call('sec.vault.grant.revoke', {
      grant_id: grantId,
      ...(target ? { bot_id: target.botId, ref_id: target.refId } : {}),
    });
    this.leases = this.leases.filter((l) => l.grantId !== grantId);
    this.version += 1;
  }

  async answerLeaseApprovalTodo(
    todoId: string,
    approve: boolean,
    ttlSec = VAULT_LEASE_TTL_SEC,
  ): Promise<unknown> {
    const req = buildVaultGrantDecisionWithLeaseReq({ todoId, approve, ttlSec });
    const res = await rpcClient.call('sec.todo.answer', req);
    if (approve) {
      await this.refreshLeases().catch(() => undefined);
    }
    return res;
  }

  async refresh(): Promise<VaultMetaItem[]> {
    this.loading = true;
    this.loadError = null;
    try {
      const res = await rpcClient.call<unknown>('sec.vault.list', {});
      const parsed = parseVaultMetaItems(res);
      this.items = parsed;
      this.loaded = true;
      this.dirty = false;
      return parsed;
    } catch (err) {
      this.loadError = err instanceof Error ? err.message : '加载保险箱凭据列表失败';
      throw err;
    } finally {
      this.loading = false;
    }
  }

  reset(): void {
    this.items = [];
    this.leases = [];
    this.loading = false;
    this.leasesLoading = false;
    this.loaded = false;
    this.dirty = false;
    this.loadError = null;
    this.version = 0;
  }
}

export const vaultStore = new VaultStore();

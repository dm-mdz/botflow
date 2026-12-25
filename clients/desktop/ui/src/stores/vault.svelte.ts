import { rpcClient } from '../rpc/client';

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
  loading = $state(false);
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
    this.loading = false;
    this.loaded = false;
    this.dirty = false;
    this.loadError = null;
    this.version = 0;
  }
}

export const vaultStore = new VaultStore();

export const SETTLED_INTERACTION_MAX_SIZE = 512;
export const SETTLED_INTERACTION_TTL_MS = 120_000;
export type InteractionExpiryStatus = 'active' | 'submitting' | 'expired';
export interface InteractionExpiryTarget { readonly id: string; readonly expiresMs?: number; readonly remainingMs?: number; readonly expired?: boolean; }
export interface InteractionExpiryState { readonly status: InteractionExpiryStatus; readonly remainingMs: number; readonly remainingSec: number; readonly canSubmit: boolean; }
export interface InteractionContextRow { readonly key: string; readonly label: string; readonly value: string; readonly monospace: boolean; }

/** BF-754/BF-871 atomic expiry: prefers authoritative remainingMs/expired, falls back to expiresMs-serverNowMs. */
export function resolveInteractionExpiryState(item: InteractionExpiryTarget, serverNowMs: number, inFlightSubmitIds: ReadonlySet<string>): InteractionExpiryState {
  const id = item.id.trim();
  const hasAuthRem = typeof item.remainingMs === 'number' && Number.isFinite(item.remainingMs);
  const exp = typeof item.expiresMs === 'number' && Number.isFinite(item.expiresMs) && item.expiresMs > 0 ? item.expiresMs : 0;
  const rem = hasAuthRem ? Math.max(0, item.remainingMs!) : exp > 0 ? Math.max(0, exp - serverNowMs) : Number.POSITIVE_INFINITY;
  const remNum = Number.isFinite(rem) ? rem : 0, remainingSec = Number.isFinite(rem) ? Math.max(0, Math.ceil(rem / 1000)) : 0;
  if (id && inFlightSubmitIds.has(id)) return { status: 'submitting', remainingMs: remNum, remainingSec, canSubmit: false };
  if (item.expired === true || (Number.isFinite(rem) && rem <= 0)) return { status: 'expired', remainingMs: 0, remainingSec: 0, canSubmit: false };
  return { status: 'active', remainingMs: remNum, remainingSec, canSubmit: true };
}

/** BF-754 LRU (max 512) + 120s TTL cache preventing stale replay resurrection. */
export class SettledInteractionCache {
  private readonly entries = new Map<string, number>();
  constructor(private readonly maxSize = SETTLED_INTERACTION_MAX_SIZE, private readonly ttlMs = SETTLED_INTERACTION_TTL_MS) {}
  get size(): number { return this.entries.size; }
  clear(): void { this.entries.clear(); }

  markSettled(id: string, nowMs: number): void {
    const key = id.trim();
    if (!key) return;
    this.entries.delete(key);
    this.entries.set(key, nowMs);
    this.prune(nowMs);
  }

  isSettled(id: string, nowMs: number): boolean {
    const key = id.trim(), settledAt = key ? this.entries.get(key) : undefined;
    if (settledAt === undefined) return false;
    if (nowMs - settledAt >= this.ttlMs) {
      this.entries.delete(key);
      return false;
    }
    return true;
  }

  prune(nowMs: number): void {
    for (const [k, ts] of this.entries) if (nowMs - ts >= this.ttlMs) this.entries.delete(k);
    while (this.entries.size > this.maxSize) {
      const oldest = this.entries.keys().next().value;
      if (oldest === undefined) break;
      this.entries.delete(oldest);
    }
  }
}

const parseJsonObj = (raw: unknown): unknown => {
  if (typeof raw !== 'string') return raw;
  const s = raw.trim();
  if (!s || (s[0] !== '{' && s[0] !== '[')) return raw;
  try { return JSON.parse(s); } catch { return raw; }
};
const fmtVal = (v: unknown): string => {
  if (typeof v === 'string') return v.trim();
  if (typeof v === 'number' || typeof v === 'boolean') return String(v);
  if (!v || typeof v !== 'object') return '';
  try { return JSON.stringify(v); } catch { return ''; }
};

export function parseInteractionContextRows(optionsJsonOrObj: unknown): InteractionContextRow[] {
  const root = parseJsonObj(optionsJsonOrObj);
  if (!root || typeof root !== 'object') return [];
  const rawCtx = parseJsonObj((root as Record<string, unknown>).context ?? (root as Record<string, unknown>).context_rows);
  if (!rawCtx || typeof rawCtx !== 'object') return [];
  if (Array.isArray(rawCtx)) {
    return rawCtx.flatMap((item, idx) => {
      if (!item || typeof item !== 'object') return [];
      const r = item as Record<string, unknown>, value = fmtVal(r.value ?? r.text ?? '');
      if (!value) return [];
      const key = String(r.key ?? r.id ?? `ctx_${idx}`).trim() || `ctx_${idx}`;
      return [{ key, label: String(r.label ?? r.title ?? key).trim() || key, value, monospace: Boolean(r.monospace ?? r.mono ?? r.code) }];
    });
  }
  return Object.entries(rawCtx as Record<string, unknown>).flatMap(([k, v]) => {
    const key = k.trim(), value = fmtVal(v);
    return key && value ? [{ key, label: key, value, monospace: /id|path|cmd|url/.test(key) }] : [];
  });
}

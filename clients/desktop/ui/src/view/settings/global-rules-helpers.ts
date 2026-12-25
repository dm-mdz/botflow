import { rpcClient } from '../../rpc/client';
import { formatRpcError } from '../../rpc/error-format';
import { RpcError } from '../../rpc/http_transport';

export const DEFAULT_GLOBAL_RULES_MAX_BYTES = 65_536;
export const RULES_CONFLICT_CODE = -207021; // BF_CHAT_E_RULES_CONFLICT
export const NOT_PRIMARY_CODE = -214002;    // BF_SCHED_E_NOT_PRIMARY
export const DM_INVALID_CODE = -100001;     // DM__INVALID
export const DM_PERM_CODE = -100008;        // DM__PERM
export const DM_OVERFLOW_CODE = -100010;    // DM__OVERFLOW (errno.h:37)

export type GlobalRulesMountStatus =
  | 'mounted'
  | 'skipped_missing_dir'
  | 'error'
  | 'uninitialized';

export interface GlobalRulesMountItem {
  vendor: string;
  status: GlobalRulesMountStatus;
  rev: number;
}

export interface GlobalRulesSnapshot {
  content: string;
  rev: number;
  updatedMs: number;
  updatedBy: string;
  maxBytes: number;
  mounts: GlobalRulesMountItem[];
}

export type GlobalRulesValidationError = 'overflow' | 'control_char' | 'marker_collision' | null;

export interface GlobalRulesEditState {
  editable: boolean;
  reason: 'editable' | 'control_only' | 'follower';
  primaryLabel: string;
}

export type GlobalRulesSaveResult =
  | { ok: true; rev: number; updatedMs: number; updatedBy: string; mounts: GlobalRulesMountItem[] }
  | { ok: false; kind: 'conflict'; serverRev: number | null }
  | { ok: false; kind: 'not_primary'; primaryDeviceId: string }
  | { ok: false; kind: 'secret_or_perm' }
  | { ok: false; kind: 'overflow' }
  | { ok: false; kind: 'invalid'; markerCollision: boolean }
  | { ok: false; kind: 'error'; message: string };

const utf8Encoder = new TextEncoder();
const CONTROL_CHAR_RE = /[\u0000-\u0008\u000B\u000C\u000E-\u001F]/;
const MARKER_COLLISION_RE = /<!--\s*botflow:agents:(?:begin|end)\b/i;
const REV_FROM_MSG_RE = /(?:current_)?rev[=:\s]+(\d+)/i;
const PRIMARY_FROM_MSG_RE = /\bprimary=([^\s)]+)/i;
const VALID_MOUNT_STATUSES: ReadonlySet<GlobalRulesMountStatus> = new Set([
  'mounted',
  'skipped_missing_dir',
  'error',
  'uninitialized',
]);

export function measureUtf8Bytes(text: string): number {
  return utf8Encoder.encode(text).length;
}

export function validateGlobalRulesDraft(
  content: string,
  maxBytes: number = DEFAULT_GLOBAL_RULES_MAX_BYTES,
): GlobalRulesValidationError {
  if (measureUtf8Bytes(content) > maxBytes) return 'overflow';
  if (CONTROL_CHAR_RE.test(content)) return 'control_char';
  if (MARKER_COLLISION_RE.test(content)) return 'marker_collision';
  return null;
}

export function resolveGlobalRulesEditState(opts: {
  controlOnly: boolean;
  clusterRole?: string;
  primaryDeviceName?: string;
}): GlobalRulesEditState {
  const primaryLabel = (opts.primaryDeviceName ?? '').trim();
  if (opts.controlOnly) {
    return { editable: false, reason: 'control_only', primaryLabel };
  }
  const role = (opts.clusterRole ?? '').trim().toUpperCase();
  if (role && role !== 'STANDALONE' && role !== 'PRIMARY') {
    return { editable: false, reason: 'follower', primaryLabel };
  }
  return { editable: true, reason: 'editable', primaryLabel };
}

function toSafeInt(value: unknown, fallback = 0): number {
  const n = typeof value === 'number' ? value : Number(value);
  return Number.isFinite(n) && n >= 0 ? Math.floor(n) : fallback;
}

export function normalizeMounts(raw: unknown): GlobalRulesMountItem[] {
  if (!Array.isArray(raw)) return [];
  const out: GlobalRulesMountItem[] = [];
  for (const item of raw) {
    if (!item || typeof item !== 'object') continue;
    const rec = item as Record<string, unknown>;
    const vendor = typeof rec.vendor === 'string' ? rec.vendor.trim().toLowerCase() : '';
    if (!vendor) continue;
    const rawStatus = typeof rec.status === 'string' ? rec.status.trim() : '';
    const status: GlobalRulesMountStatus = VALID_MOUNT_STATUSES.has(rawStatus as GlobalRulesMountStatus)
      ? (rawStatus as GlobalRulesMountStatus)
      : 'uninitialized';
    out.push({ vendor, status, rev: toSafeInt(rec.rev, 0) });
  }
  return out;
}

export async function fetchGlobalRules(): Promise<GlobalRulesSnapshot> {
  const raw = await rpcClient.call<Record<string, unknown>>('agent.rules.get', {});
  const rec = raw && typeof raw === 'object' ? raw : {};
  const rawMax = toSafeInt(rec.max_bytes, 0);
  return {
    content: typeof rec.content === 'string' ? rec.content : '',
    rev: toSafeInt(rec.rev, 0),
    updatedMs: toSafeInt(rec.updated_ms, 0),
    updatedBy: typeof rec.updated_by === 'string' ? rec.updated_by : '',
    maxBytes: rawMax > 0 ? rawMax : DEFAULT_GLOBAL_RULES_MAX_BYTES,
    mounts: normalizeMounts(rec.mounts),
  };
}

function extractServerRev(err: RpcError): number | null {
  const cand = err.details?.rev ?? err.details?.current_rev;
  if (cand !== undefined && cand !== null) {
    const n = Number(cand);
    if (Number.isFinite(n) && n >= 0) return Math.floor(n);
  }
  const m = REV_FROM_MSG_RE.exec(err.message);
  if (m) {
    const n = Number(m[1]);
    if (Number.isFinite(n) && n >= 0) return Math.floor(n);
  }
  return null;
}

function extractPrimaryDeviceId(err: RpcError): string {
  const raw = err.details?.primary_device_id ?? err.details?.primaryDeviceId;
  if (typeof raw === 'string' && raw.trim() && raw.trim().toLowerCase() !== 'unknown') {
    return raw.trim();
  }
  const m = PRIMARY_FROM_MSG_RE.exec(err.message);
  if (m && m[1].trim() && m[1].trim().toLowerCase() !== 'unknown') {
    return m[1].trim();
  }
  return '';
}

export async function saveGlobalRules(
  content: string,
  expectedRev: number,
): Promise<GlobalRulesSaveResult> {
  try {
    const raw = await rpcClient.call<Record<string, unknown>>('agent.rules.set', {
      content,
      expected_rev: expectedRev,
    });
    const rec = raw && typeof raw === 'object' ? raw : {};
    return {
      ok: true,
      rev: toSafeInt(rec.rev, expectedRev + 1),
      updatedMs: toSafeInt(rec.updated_ms, Date.now()),
      updatedBy: typeof rec.updated_by === 'string' ? rec.updated_by : '',
      mounts: normalizeMounts(rec.mounts),
    };
  } catch (err) {
    if (err instanceof RpcError) {
      if (err.code === RULES_CONFLICT_CODE || err.errorName === 'BF_CHAT_E_RULES_CONFLICT') {
        return { ok: false, kind: 'conflict', serverRev: extractServerRev(err) };
      }
      if (err.code === NOT_PRIMARY_CODE || err.errorName === 'BF_SCHED_E_NOT_PRIMARY') {
        return { ok: false, kind: 'not_primary', primaryDeviceId: extractPrimaryDeviceId(err) };
      }
      if (err.code === DM_PERM_CODE || err.code === -10 || err.errorName === 'DM_PERM') {
        return { ok: false, kind: 'secret_or_perm' };
      }
      if (err.code === DM_OVERFLOW_CODE || err.errorName === 'DM_OVERFLOW') {
        return { ok: false, kind: 'overflow' };
      }
      if (err.code === DM_INVALID_CODE || err.code === -2 || err.errorName === 'DM_INVALID') {
        return {
          ok: false,
          kind: 'invalid',
          markerCollision: /botflow:agents|marker/i.test(err.message),
        };
      }
    }
    return { ok: false, kind: 'error', message: formatRpcError(err) };
  }
}

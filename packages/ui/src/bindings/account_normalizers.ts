/** BF-871 canonical snake_case account summary/avatar/group-tag normalizers. */
import { parsePlushLookJson, type PlushLook } from '@botflow/core/contracts';
import { t } from '../lib/i18n/index.svelte';
import { RpcError } from '../rpc/client';

export type AccountAvatarMime = 'image/webp' | 'image/jpeg' | 'image/png';
export type AccountSwitchMode = 'drain' | 'reject' | 'force';
export const TARGET_AVATAR_IMAGE_B64_BYTES = 96 * 1024;
export interface AccountSummaryItem {
  readonly account_id: string; readonly label: string; readonly email_or_handle?: string;
  readonly group_tag_prefix: string; readonly auth_epoch: number; readonly is_active: boolean;
}
export interface AccountSwitchOutcome {
  readonly ok: boolean; readonly active_account_id?: string; readonly auth_epoch?: number; readonly restart_required?: boolean;
  readonly busy_bot_ids?: readonly number[]; readonly error_code?: string; readonly error_message?: string;
}
export interface PendingDrainSwitchState { readonly accountId: string; readonly busyBotIds: readonly number[]; readonly errorMessage: string; }
export interface AccountAvatarSpec { kind: 'image' | 'plush' | 'monogram'; imageDataUrl?: string; plush?: PlushLook; }
export const DEFAULT_USER_PLUSH_LOOK: PlushLook = { shape: 'cloud', color: '#4D8DFF', eyes: 'sparkle', eyewear: null, accessories: [], accessoryColors: {} };

const trimStr = (v: unknown): string => (typeof v === 'string' ? v.trim() : '');
export const isAllowedAvatarMime = (mime: string): mime is AccountAvatarMime => mime === 'image/webp' || mime === 'image/jpeg' || mime === 'image/png';
export const serializeAccountImageAvatar = (mime: AccountAvatarMime, dataB64: string): string => JSON.stringify({ kind: 'image', mime, dataUrl: `data:${mime};base64,${dataB64}` });
export const serializeAccountPlushAvatar = (look: PlushLook): string => JSON.stringify({ kind: 'plush', plush: look });
export function parseAccountAvatar(raw?: string | null): AccountAvatarSpec {
  const s = trimStr(raw);
  if (!s || s === '{}') return { kind: 'monogram' };
  try {
    const p = JSON.parse(s) as Record<string, unknown>;
    if (p.kind === 'image' && typeof p.dataUrl === 'string' && p.dataUrl.startsWith('data:image/')) return { kind: 'image', imageDataUrl: p.dataUrl };
    const plush = parsePlushLookJson(s);
    if (plush) return { kind: 'plush', plush };
  } catch {
    return { kind: 'monogram' };
  }
  return { kind: 'monogram' };
}
export function enforceSingleActiveAccount(list: AccountSummaryItem[], preferredActiveId: string): AccountSummaryItem[] {
  const eff = preferredActiveId.trim() || list.find((a) => a.is_active)?.account_id || '';
  return list.map((a) => ({ ...a, is_active: Boolean(eff) && a.account_id === eff }));
}
export function normalizeSummaryList(raw: unknown, activeId: string): AccountSummaryItem[] {
  if (!Array.isArray(raw)) return [];
  const list = raw.flatMap((item) => {
    if (!item || typeof item !== 'object') return [];
    const r = item as Record<string, unknown>, id = trimStr(r.account_id), email = trimStr(r.email_or_handle);
    if (!id) return [];
    return [{
      account_id: id, label: trimStr(r.label) || trimStr(r.account_name) || id, ...(email ? { email_or_handle: email } : {}),
      group_tag_prefix: trimStr(r.group_tag_prefix), auth_epoch: typeof r.auth_epoch === 'number' && Number.isFinite(r.auth_epoch) ? r.auth_epoch : 0,
      is_active: typeof r.is_active === 'boolean' ? r.is_active : typeof r.active === 'boolean' ? r.active : id === activeId,
    }];
  });
  return enforceSingleActiveAccount(list, activeId);
}
export function isBotBusyRpcError(err: unknown): boolean {
  if (err instanceof RpcError) return err.code === -209022 || err.errorName === 'BF_CLUSTER_E_BOT_BUSY';
  if (!err || typeof err !== 'object') return false;
  const e = err as { code?: unknown; errorName?: unknown; name?: unknown; busy_bot_ids?: unknown };
  return (Array.isArray(e.busy_bot_ids) && e.busy_bot_ids.length > 0) || e.code === -209022 || e.errorName === 'BF_CLUSTER_E_BOT_BUSY' || e.name === 'BF_CLUSTER_E_BOT_BUSY';
}
export const extractBusyBotIds = (raw: unknown): number[] => {
  const o = raw && typeof raw === 'object' ? (raw as { busy_bot_ids?: unknown; data?: { busy_bot_ids?: unknown } }) : null;
  const list = Array.isArray(o?.busy_bot_ids) ? o.busy_bot_ids : o?.data?.busy_bot_ids;
  return Array.isArray(list) ? list.map(Number).filter(Number.isFinite) : [];
};
export const extractActiveTurnCount = (raw: unknown): number => {
  const o = raw && typeof raw === 'object' ? (raw as { active_turn_count?: unknown; data?: { active_turn_count?: unknown } }) : null;
  const n = Number(o?.active_turn_count ?? o?.data?.active_turn_count ?? 0);
  return Number.isFinite(n) && n > 0 ? Math.trunc(n) : 0;
};
export function extractObservedGroupTag(probe: Record<string, unknown>, targetAccountId?: string): string {
  const top = trimStr(probe.group_tag_prefix);
  if (top || !Array.isArray(probe.accounts)) return top;
  const items = probe.accounts.filter((x): x is Record<string, unknown> => Boolean(x && typeof x === 'object'));
  const tgt = (targetAccountId ?? '').trim(), aid = trimStr(probe.active_account_id);
  const picked = (tgt ? items.find((r) => trimStr(r.account_id) === tgt) : undefined) ?? (aid ? items.find((r) => trimStr(r.account_id) === aid) : undefined) ?? items.find((r) => r.is_active === true || r.active === true) ?? items[0];
  return trimStr(picked?.group_tag_prefix);
}
export function formatBusySwitchMessage(rawMsg: string, busyIds: readonly number[], activeTurnCount: number): string {
  const trimmed = rawMsg.trim(), count = activeTurnCount > 0 ? activeTurnCount : busyIds.length;
  return !trimmed || /active turns? running|BF_CLUSTER_E_BOT_BUSY|-209022/i.test(trimmed)
    ? (count > 0 ? t('当前有 {count} 个智能体正在执行任务', { count }) : t('当前有运行中的智能体，请确认切换方式'))
    : trimmed;
}

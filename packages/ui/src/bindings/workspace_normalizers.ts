import type { VendorId } from '@botflow/core/protocol';
import { normalizeOrgRole, type BotOrgRole } from './org_role_policy';
export {
  canManageSubordinate, canToggleForemanRole, isForemanBot, isPermanentWorkerBot, isProjectDirectorBot, isRetiredWorker,
  normalizeOrgRole, resolveBotOrgTier, resolveParentForeman, resolveParentForemanUid,
  type BotOrgRole, type BotOrgTier, type OrgRoleBotLike, type OrgRoleProjectLike,
} from './org_role_policy';

export interface ProjectStage { id: string; title: string; status: 'todo' | 'doing' | 'done'; name?: string; done?: number; total?: number; next_step?: string; nextStep?: string; }
export interface ProjectItem {
  id: number; projUid: string; name: string; description: string; stage?: string; workspacePath: string; archived: boolean;
  sortOrder?: number; extDirector?: boolean; managerBotId: number | null; stages: ProjectStage[]; homeModulesOrder: string[];
}
export interface BotGroup { id: number; projId: number; name: string; sortOrder: number; isDefault: boolean; }
export interface BotRole { id: number; projId: number; name: string; rolePrompt: string; }
export interface BotItem {
  id: number; botUid?: string; projId: number; roleId?: number | null; groupId: number | null; name: string; role: string;
  vendor: VendorId; model: string; reasoningTier: string; permMode: string; serviceTier?: string; isManager: boolean;
  orgRole?: BotOrgRole; effectiveStatus?: string; sortOrder: number; hidden: boolean; pinned: boolean; handoffSummary: string;
  handoffSummaryEnabled?: boolean; execDeviceId: string; bindEpoch: number; extraDirs: string[]; avatarJson?: string;
  dmConvId?: number; lastCompletedAtMs?: number; parentBotId?: number | null; parentBotUid?: string; ephemeral?: boolean;
  retiredMs?: number; vaultFillMask?: number; vaultFillTerm?: boolean; vaultFillBrowser?: boolean;
}
export interface RemoteWorkspaceEntry { deviceId: string; projId: number; projUid?: string; path: string; }
export interface CreateBotInput {
  projId: number; name: string; role: string; roleId?: number | null; vendor: VendorId; model: string; permMode: string;
  reasoningTier?: string; serviceTier?: string; pinned?: boolean; groupId?: number | null; avatarJson?: string; extraDirs?: string[];
  forkFromBotId?: number; vaultFillTerm?: boolean; vaultFillBrowser?: boolean;
}

export const parsePositiveMs = (raw: unknown): number | undefined => {
  const n = raw === null || raw === undefined || raw === '' ? Number.NaN : Number(raw);
  return Number.isFinite(n) && n > 0 ? Math.trunc(n) : undefined;
};
const posId = (a: unknown, b?: unknown): number | null => (a != null && Number(a) > 0 ? Number(a) : b != null && Number(b) > 0 ? Number(b) : null);
const nullId = (a: unknown, b?: unknown): number | null => (a != null ? Number(a) : b != null && Number(b) > 0 ? Number(b) : null);
const intOrZero = (raw: unknown): number => {
  const n = typeof raw === 'number' ? raw : typeof raw === 'string' && raw.trim() ? Number(raw) : Number.NaN;
  return Number.isFinite(n) ? Math.trunc(n) : 0;
};
const asArr = (raw: unknown): unknown[] | null => {
  if (Array.isArray(raw)) return raw;
  if (typeof raw !== 'string' || !raw.trim()) return null;
  try {
    const p = JSON.parse(raw);
    return Array.isArray(p) ? p : null;
  } catch { return null; }
};
const pick = (src: Record<string, unknown>, snake: string, camel: string): unknown => (src[snake] !== undefined ? src[snake] : src[camel]);
function resolveVaultFill(raw: Record<string, unknown>, fbTerm = false, fbBrowser = false) {
  const rm = pick(raw, 'vault_fill_mask', 'vaultFillMask'), rt = pick(raw, 'vault_fill_term', 'vaultFillTerm'), rb = pick(raw, 'vault_fill_browser', 'vaultFillBrowser');
  const pm = rm !== undefined && rm !== null ? Number(rm) : Number.NaN, hasMask = Number.isFinite(pm) && pm >= 0;
  const vaultFillTerm = typeof rt === 'boolean' ? rt : hasMask ? (pm & 1) !== 0 : fbTerm;
  const vaultFillBrowser = typeof rb === 'boolean' ? rb : hasMask ? (pm & 2) !== 0 : fbBrowser;
  return { hasUpdate: rm !== undefined || typeof rt === 'boolean' || typeof rb === 'boolean', vaultFillMask: hasMask ? pm : (vaultFillTerm ? 1 : 0) | (vaultFillBrowser ? 2 : 0), vaultFillTerm, vaultFillBrowser };
}
export function normalizeWorkerResponse(res: Record<string, unknown>, fb: Partial<BotItem> & { id?: number }, retired: boolean): BotItem {
  const raw = (res.bot && typeof res.bot === 'object' ? res.bot : res) as Record<string, unknown>;
  return normalizeBot({
    ...raw, id: raw.id ?? raw.bot_id ?? res.bot_id ?? fb.id ?? 0, bot_uid: raw.bot_uid ?? res.bot_uid ?? fb.botUid ?? '',
    proj_id: raw.proj_id ?? fb.projId ?? 0, parent_bot_id: raw.parent_bot_id ?? fb.parentBotId ?? null,
    parent_bot_uid: raw.parent_bot_uid ?? res.parent_bot_uid ?? fb.parentBotUid ?? '', dm_conv_id: raw.dm_conv_id ?? res.dm_conv_id ?? fb.dmConvId,
    exec_device_id: raw.exec_device_id ?? res.exec_device_id ?? fb.execDeviceId ?? '', vendor: raw.vendor ?? fb.vendor ?? 'agy',
    model: raw.model ?? fb.model ?? '', role: raw.role ?? raw.role_name ?? fb.role ?? '', role_id: raw.role_id ?? fb.roleId ?? null,
    name: raw.name ?? fb.name ?? '', ephemeral: true, hidden: retired, retired_ms: retired ? (parsePositiveMs(raw.retired_ms ?? res.retired_ms) ?? Date.now()) : 0,
  });
}
export function parseStagesField(raw: unknown): ProjectStage[] {
  return (asArr(raw) ?? []).flatMap((item, idx) => {
    if (!item || typeof item !== 'object') return [];
    const r = item as Record<string, unknown>, rawName = typeof r.name === 'string' ? r.name.trim() : '', rawTitle = typeof r.title === 'string' ? r.title.trim() : '';
    const done = typeof r.done === 'number' && Number.isFinite(r.done) ? Math.max(0, Math.round(r.done)) : undefined;
    const total = typeof r.total === 'number' && Number.isFinite(r.total) ? Math.max(0, Math.round(r.total)) : undefined;
    const rs = r.status === 'todo' || r.status === 'doing' || r.status === 'done' ? r.status : undefined;
    const status: ProjectStage['status'] = done !== undefined || total !== undefined ? ((total ?? 0) > 0 && (done ?? 0) >= (total ?? 0) ? 'done' : (done ?? 0) > 0 ? 'doing' : (rs ?? 'todo')) : (rs ?? 'todo');
    const nextStep = typeof r.next_step === 'string' ? r.next_step : typeof r.nextStep === 'string' ? r.nextStep : typeof r.next === 'string' ? r.next : '';
    return [{ id: typeof r.id === 'string' && r.id.trim() ? r.id : `st-${idx}`, title: rawTitle || rawName, name: rawName || rawTitle, status, ...(done !== undefined ? { done } : {}), ...(total !== undefined ? { total } : {}), next_step: nextStep, nextStep }];
  });
}
export const compareProjectOrder = (a: Pick<ProjectItem, 'id' | 'archived' | 'sortOrder'>, b: Pick<ProjectItem, 'id' | 'archived' | 'sortOrder'>): number =>
  Number(a.archived) - Number(b.archived) || (a.sortOrder ?? 0) - (b.sortOrder ?? 0) || a.id - b.id;
export const normalizeProject = (raw: Record<string, unknown>): ProjectItem => ({
  id: Number(raw.id ?? 0), projUid: String(raw.projUid ?? raw.proj_uid ?? ''), name: String(raw.name ?? ''), description: String(raw.description ?? raw.desc ?? ''),
  stage: String(raw.stage ?? ''), workspacePath: String(raw.workspacePath ?? raw.local_work_dir ?? raw.work_dir ?? ''), archived: Boolean(raw.archived),
  sortOrder: intOrZero(raw.sortOrder ?? raw.sort_order), extDirector: Boolean(raw.extDirector ?? raw.ext_director),
  managerBotId: nullId(raw.managerBotId, raw.manager_bot_id), stages: parseStagesField(raw.stages ?? raw.stages_json),
  homeModulesOrder: (asArr(raw.homeModulesOrder ?? raw.home_modules_json) ?? []).map(String),
});
export const normalizeGroup = (raw: Record<string, unknown>): BotGroup => ({ id: Number(raw.id ?? 0), projId: Number(raw.projId ?? raw.proj_id ?? 0), name: String(raw.name ?? ''), sortOrder: Number(raw.sortOrder ?? raw.sort_order ?? 0), isDefault: Boolean(raw.isDefault ?? raw.is_default) });
export const normalizeRole = (raw: Record<string, unknown>): BotRole => ({ id: Number(raw.id ?? 0), projId: Number(raw.projId ?? raw.proj_id ?? 0), name: String(raw.name ?? ''), rolePrompt: String(raw.rolePrompt ?? raw.role_prompt ?? '') });
export function normalizeBot(raw: Record<string, unknown>, prevPerm?: string): BotItem {
  const perm = String(raw.permMode ?? raw.perm_mode ?? '').trim(), rh = raw.handoffSummary ?? raw.handoff_summary, botUid = String(raw.botUid ?? raw.bot_uid ?? '').trim();
  const ephemeral = Boolean(raw.ephemeral), lastCompletedAtMs = parsePositiveMs(raw.lastCompletedAtMs ?? raw.last_completed_at_ms), effStatus = String(raw.effectiveStatus ?? raw.effective_status ?? '').trim();
  const { vaultFillMask, vaultFillTerm, vaultFillBrowser } = resolveVaultFill(raw);
  return {
    id: Number(raw.id ?? raw.bot_id ?? 0), ...(botUid ? { botUid } : {}), projId: Number(raw.projId ?? raw.proj_id ?? 0), roleId: posId(raw.roleId, raw.role_id),
    groupId: nullId(raw.groupId, raw.group_id), name: String(raw.name ?? ''), role: String(raw.role ?? raw.role_name ?? ''), vendor: (raw.vendor ?? 'agy') as VendorId,
    model: String(raw.model ?? ''), reasoningTier: String(raw.reasoningTier ?? raw.effort ?? 'medium'), permMode: perm || prevPerm || 'default',
    serviceTier: typeof (raw.serviceTier ?? raw.service_tier) === 'string' ? String(raw.serviceTier ?? raw.service_tier) : '', isManager: Boolean(raw.isManager ?? raw.is_manager),
    orgRole: ephemeral ? 'worker' : normalizeOrgRole(raw.orgRole ?? raw.org_role), ...(effStatus ? { effectiveStatus: effStatus } : {}), sortOrder: Number(raw.sortOrder ?? raw.sort_order ?? 0),
    hidden: Boolean(raw.hidden), pinned: Boolean(raw.pinned), handoffSummary: typeof rh === 'string' ? rh : '',
    handoffSummaryEnabled: typeof raw.handoffSummaryEnabled === 'boolean' ? raw.handoffSummaryEnabled : typeof rh === 'boolean' ? rh : rh !== '0' && rh !== 'false',
    execDeviceId: String(raw.execDeviceId ?? raw.exec_device_id ?? ''), bindEpoch: Number(raw.bindEpoch ?? raw.bind_epoch ?? 0),
    extraDirs: Array.isArray(raw.extraDirs) ? (raw.extraDirs as string[]) : Array.isArray(raw.dirs) ? (raw.dirs as string[]) : [],
    avatarJson: typeof (raw.avatarJson ?? raw.avatar_json) === 'string' ? String(raw.avatarJson ?? raw.avatar_json) : undefined, dmConvId: posId(raw.dmConvId, raw.dm_conv_id) ?? undefined,
    ...(lastCompletedAtMs ? { lastCompletedAtMs } : {}), parentBotId: posId(raw.parentBotId, raw.parent_bot_id), parentBotUid: String(raw.parentBotUid ?? raw.parent_bot_uid ?? '').trim(),
    ephemeral, retiredMs: parsePositiveMs(raw.retiredMs ?? raw.retired_ms) ?? 0, vaultFillMask, vaultFillTerm, vaultFillBrowser,
  };
}
export const buildCreateBotParams = (i: CreateBotInput): Record<string, unknown> => ({
  proj_id: i.projId, name: i.name.trim(), role: i.role, vendor: i.vendor, model: i.model, effort: i.reasoningTier ?? 'medium', perm_mode: i.permMode,
  ...(i.roleId ? { role_id: i.roleId } : {}), ...(i.groupId ? { group_id: i.groupId } : {}), ...(i.serviceTier !== undefined ? { service_tier: i.serviceTier } : {}),
  ...(i.pinned !== undefined ? { pinned: i.pinned } : {}), ...(i.avatarJson ? { avatar_json: i.avatarJson } : {}),
  ...(i.forkFromBotId && i.forkFromBotId > 0 ? { fork_from_bot_id: i.forkFromBotId } : {}),
  ...(i.vaultFillTerm !== undefined ? { vault_fill_term: Boolean(i.vaultFillTerm) } : {}), ...(i.vaultFillBrowser !== undefined ? { vault_fill_browser: Boolean(i.vaultFillBrowser) } : {}),
});
const BOT_UPDATE_KEY_MAP: ReadonlyArray<readonly [keyof BotItem, string, boolean?]> = [
  ['name', 'name'], ['role', 'role'], ['groupId', 'group_id', true], ['roleId', 'role_id', true], ['vendor', 'vendor'], ['model', 'model'], ['reasoningTier', 'effort'], ['permMode', 'perm_mode'],
  ['serviceTier', 'service_tier'], ['hidden', 'hidden'], ['pinned', 'pinned'], ['sortOrder', 'sort_order'], ['avatarJson', 'avatar_json'], ['handoffSummaryEnabled', 'handoff_summary'],
  ['orgRole', 'org_role'], ['parentBotUid', 'parent_bot_uid'], ['vaultFillMask', 'vault_fill_mask'], ['vaultFillTerm', 'vault_fill_term'], ['vaultFillBrowser', 'vault_fill_browser'],
];
export function buildUpdateBotParams(botId: number, patch: Partial<BotItem>): Record<string, unknown> {
  const params: Record<string, unknown> = { id: botId, bot_id: botId };
  for (const [prop, wire, z] of BOT_UPDATE_KEY_MAP) if (patch[prop] !== undefined) params[wire] = z ? (patch[prop] ?? 0) : patch[prop];
  return params;
}
export function mergeProjectMetaPush(cur: ProjectItem, raw: Record<string, unknown>, projId: number): ProjectItem {
  const norm = normalizeProject({ ...cur, ...raw, id: projId });
  return {
    ...cur, ...(raw.name !== undefined ? { name: norm.name } : {}), ...(raw.desc !== undefined || raw.description !== undefined ? { description: norm.description } : {}),
    ...(raw.stage !== undefined ? { stage: norm.stage } : {}), ...(raw.work_dir !== undefined || raw.local_work_dir !== undefined || raw.workspacePath !== undefined ? { workspacePath: norm.workspacePath } : {}),
    ...(raw.archived !== undefined ? { archived: norm.archived } : {}), ...(raw.sort_order !== undefined || raw.sortOrder !== undefined ? { sortOrder: norm.sortOrder } : {}),
    ...(raw.ext_director !== undefined || raw.extDirector !== undefined ? { extDirector: norm.extDirector } : {}),
    ...(raw.manager_bot_id !== undefined || raw.managerBotId !== undefined ? { managerBotId: norm.managerBotId } : {}),
    ...(raw.stages !== undefined || raw.stages_json !== undefined ? { stages: norm.stages } : {}),
  };
}
export function mergeBotMetaPush(cur: BotItem, raw: Record<string, unknown>): BotItem {
  const src = (raw.bot && typeof raw.bot === 'object' ? raw.bot : raw) as Record<string, unknown>;
  const rGroup = pick(src, 'group_id', 'groupId'), rRoleId = pick(src, 'role_id', 'roleId'), rRole = pick(src, 'role', 'role_name');
  const rTier = src.effort ?? src.reasoning_tier ?? src.reasoningTier, rPerm = src.perm_mode ?? src.permMode, rSvc = pick(src, 'service_tier', 'serviceTier');
  const rSort = pick(src, 'sort_order', 'sortOrder'), rAv = pick(src, 'avatar_json', 'avatarJson'), rExec = pick(src, 'exec_device_id', 'execDeviceId');
  const rEpoch = pick(src, 'bind_epoch', 'bindEpoch'), rHo = pick(src, 'handoff_summary', 'handoffSummary'), rPid = pick(src, 'parent_bot_id', 'parentBotId');
  const rPuid = pick(src, 'parent_bot_uid', 'parentBotUid'), rRet = pick(src, 'retired_ms', 'retiredMs'), rOrg = pick(src, 'org_role', 'orgRole'), rEff = pick(src, 'effective_status', 'effectiveStatus');
  const vf = resolveVaultFill(src, Boolean(cur.vaultFillTerm), Boolean(cur.vaultFillBrowser)), nextEph = typeof src.ephemeral === 'boolean' ? src.ephemeral : Boolean(cur.ephemeral);
  const lastDone = parsePositiveMs(src.lastCompletedAtMs ?? src.last_completed_at_ms), isPres = src.state !== undefined || src.state_name !== undefined || src.presence_seq !== undefined || src.presenceSeq !== undefined;
  return {
    ...cur, ...(typeof src.name === 'string' && src.name.trim() ? { name: src.name } : {}), ...(rGroup !== undefined ? { groupId: posId(rGroup) } : {}),
    ...(rRoleId !== undefined ? { roleId: posId(rRoleId) } : {}), ...(typeof rRole === 'string' ? { role: rRole } : {}), ...(typeof src.vendor === 'string' && src.vendor.trim() ? { vendor: src.vendor as VendorId } : {}),
    ...(typeof src.model === 'string' ? { model: src.model } : {}), ...(typeof rTier === 'string' && rTier.trim() ? { reasoningTier: rTier.trim() } : {}), ...(typeof rPerm === 'string' && rPerm.trim() ? { permMode: rPerm.trim() } : {}),
    ...(typeof rSvc === 'string' ? { serviceTier: rSvc } : {}), ...(typeof src.pinned === 'boolean' ? { pinned: src.pinned } : {}), ...(typeof src.hidden === 'boolean' ? { hidden: src.hidden } : {}),
    ...(typeof rSort === 'number' && Number.isFinite(rSort) ? { sortOrder: rSort } : {}), ...(typeof rAv === 'string' ? { avatarJson: rAv } : {}), ...(typeof rExec === 'string' && (!isPres || rExec.trim().length > 0) ? { execDeviceId: rExec } : {}),
    ...(typeof rEpoch === 'number' && Number.isFinite(rEpoch) ? { bindEpoch: rEpoch } : {}), ...(lastDone ? { lastCompletedAtMs: Math.max(cur.lastCompletedAtMs ?? 0, lastDone) } : {}),
    ...(typeof rHo === 'string' ? { handoffSummary: rHo } : {}), ...(typeof rHo === 'boolean' ? { handoffSummaryEnabled: rHo } : {}), ...(typeof src.handoffSummaryEnabled === 'boolean' ? { handoffSummaryEnabled: src.handoffSummaryEnabled } : {}),
    ...(rPid !== undefined ? { parentBotId: posId(rPid) } : {}), ...(typeof rPuid === 'string' ? { parentBotUid: rPuid.trim() } : {}), ...(typeof src.ephemeral === 'boolean' ? { ephemeral: src.ephemeral } : {}),
    ...(nextEph ? { orgRole: 'worker' as BotOrgRole } : typeof rOrg === 'string' && rOrg.trim() ? { orgRole: normalizeOrgRole(rOrg) } : {}), ...(typeof rEff === 'string' && rEff.trim() ? { effectiveStatus: rEff.trim() } : {}),
    ...(rRet !== undefined ? { retiredMs: parsePositiveMs(rRet) ?? 0 } : {}), ...(vf.hasUpdate ? { vaultFillMask: vf.vaultFillMask, vaultFillTerm: vf.vaultFillTerm, vaultFillBrowser: vf.vaultFillBrowser } : {}),
  };
}

import type { VendorId } from '../gen/vendors.gen';
import { normalizeOrgRole, type BotOrgRole } from './org-role-policy';

export {
  canManageSubordinate, canToggleForemanRole, isForemanBot, isPermanentWorkerBot,
  isProjectDirectorBot, isRetiredWorker, normalizeOrgRole, resolveBotOrgTier,
  resolveParentForeman, resolveParentForemanUid,
  type BotOrgRole, type BotOrgTier, type OrgRoleBotLike, type OrgRoleProjectLike,
} from './org-role-policy';

export interface ProjectStage {
  id: string;
  title: string;
  status: 'todo' | 'doing' | 'done';
  name?: string;
  done?: number;
  total?: number;
  next_step?: string;
  nextStep?: string;
}

export interface ProjectItem {
  id: number;
  projUid: string;
  name: string;
  description: string;
  stage?: string;
  workspacePath: string;
  archived: boolean;
  sortOrder?: number;
  extDirector?: boolean;
  managerBotId: number | null;
  stages: ProjectStage[];
  homeModulesOrder: string[];
}

export interface BotGroup {
  id: number;
  projId: number;
  name: string;
  sortOrder: number;
  isDefault: boolean;
}

export interface BotRole {
  id: number;
  projId: number;
  name: string;
  rolePrompt: string;
}

export interface BotItem {
  id: number;
  botUid?: string;
  projId: number;
  roleId?: number | null;
  groupId: number | null;
  name: string;
  role: string;
  vendor: VendorId;
  model: string;
  reasoningTier: string;
  permMode: string;
  serviceTier?: string;
  isManager: boolean;
  orgRole?: BotOrgRole;
  sortOrder: number;
  hidden: boolean;
  pinned: boolean;
  handoffSummary: string;
  handoffSummaryEnabled?: boolean;
  execDeviceId: string;
  bindEpoch: number;
  extraDirs: string[];
  avatarJson?: string;
  dmConvId?: number;
  lastCompletedAtMs?: number;
  parentBotId?: number | null;
  parentBotUid?: string;
  ephemeral?: boolean;
  retiredMs?: number;
  vaultFillMask?: number;
  vaultFillTerm?: boolean;
  vaultFillBrowser?: boolean;
}

export interface RemoteWorkspaceEntry {
  deviceId: string;
  projId: number;
  projUid?: string;
  path: string;
}

export interface CreateBotInput {
  projId: number;
  name: string;
  role: string;
  roleId?: number | null;
  vendor: VendorId;
  model: string;
  permMode: string;
  reasoningTier?: string;
  serviceTier?: string;
  pinned?: boolean;
  groupId?: number | null;
  avatarJson?: string;
  extraDirs?: string[];
  forkFromBotId?: number;
  vaultFillTerm?: boolean;
  vaultFillBrowser?: boolean;
}

export function parsePositiveMs(raw: unknown): number | undefined {
  if (raw === null || raw === undefined || raw === '') return undefined;
  const n = Number(raw);
  return Number.isFinite(n) && n > 0 ? Math.trunc(n) : undefined;
}

function parsePositiveId(camel: unknown, snake: unknown): number | null {
  if (camel != null && Number(camel) > 0) return Number(camel);
  if (snake != null && Number(snake) > 0) return Number(snake);
  return null;
}

function parseNullableId(camel: unknown, snake: unknown): number | null {
  if (camel != null) return Number(camel);
  return snake != null && Number(snake) > 0 ? Number(snake) : null;
}

function parseIntOrZero(raw: unknown): number {
  if (typeof raw === 'number' && Number.isFinite(raw)) return Math.trunc(raw);
  if (typeof raw === 'string' && raw.trim() !== '' && Number.isFinite(Number(raw))) {
    return Math.trunc(Number(raw));
  }
  return 0;
}

function parseJsonArray(raw: unknown): unknown[] | null {
  if (Array.isArray(raw)) return raw;
  if (typeof raw === 'string' && raw.trim()) {
    try {
      const parsed = JSON.parse(raw);
      if (Array.isArray(parsed)) return parsed;
    } catch {
      return null;
    }
  }
  return null;
}

function pickKey(src: Record<string, unknown>, snake: string, camel: string): unknown {
  return src[snake] !== undefined ? src[snake] : src[camel];
}

export function normalizeWorkerResponse(
  res: Record<string, unknown>,
  fallback: Partial<BotItem> & { id?: number },
  retired: boolean,
): BotItem {
  const raw = (res.bot && typeof res.bot === 'object' ? res.bot : res) as Record<string, unknown>;
  return normalizeBot({
    ...raw,
    id: raw.id ?? raw.bot_id ?? res.bot_id ?? fallback.id ?? 0,
    bot_uid: raw.bot_uid ?? res.bot_uid ?? fallback.botUid ?? '',
    proj_id: raw.proj_id ?? fallback.projId ?? 0,
    parent_bot_id: raw.parent_bot_id ?? fallback.parentBotId ?? null,
    parent_bot_uid: raw.parent_bot_uid ?? res.parent_bot_uid ?? fallback.parentBotUid ?? '',
    dm_conv_id: raw.dm_conv_id ?? res.dm_conv_id ?? fallback.dmConvId,
    exec_device_id: raw.exec_device_id ?? res.exec_device_id ?? fallback.execDeviceId ?? '',
    vendor: raw.vendor ?? fallback.vendor ?? 'agy',
    model: raw.model ?? fallback.model ?? '',
    role: raw.role ?? raw.role_name ?? fallback.role ?? '',
    role_id: raw.role_id ?? fallback.roleId ?? null,
    name: raw.name ?? fallback.name ?? '',
    ephemeral: true,
    hidden: retired,
    retired_ms: retired ? (parsePositiveMs(raw.retired_ms ?? res.retired_ms) ?? Date.now()) : 0,
  });
}

function normalizeStageEntry(item: unknown, idx: number): ProjectStage | null {
  if (!item || typeof item !== 'object') return null;
  const rec = item as Record<string, unknown>;
  const rawName = typeof rec.name === 'string' ? rec.name.trim() : '';
  const rawTitle = typeof rec.title === 'string' ? rec.title.trim() : '';
  const done = typeof rec.done === 'number' && Number.isFinite(rec.done) ? Math.max(0, Math.round(rec.done)) : undefined;
  const total = typeof rec.total === 'number' && Number.isFinite(rec.total) ? Math.max(0, Math.round(rec.total)) : undefined;
  const rawStatus = rec.status === 'todo' || rec.status === 'doing' || rec.status === 'done' ? rec.status : undefined;
  let status: ProjectStage['status'] = rawStatus ?? 'todo';
  if (done !== undefined || total !== undefined) {
    const d = done ?? 0;
    const t = total ?? 0;
    status = t > 0 && d >= t ? 'done' : d > 0 ? 'doing' : (rawStatus ?? 'todo');
  }
  const nextStep = typeof rec.next_step === 'string'
    ? rec.next_step
    : typeof rec.nextStep === 'string'
      ? rec.nextStep
      : typeof rec.next === 'string' ? rec.next : '';
  return {
    id: typeof rec.id === 'string' && rec.id.trim() ? rec.id : `st-${idx}`,
    title: rawTitle || rawName,
    name: rawName || rawTitle,
    status,
    ...(done !== undefined ? { done } : {}),
    ...(total !== undefined ? { total } : {}),
    next_step: nextStep,
    nextStep,
  };
}

export function parseStagesField(raw: unknown): ProjectStage[] {
  const list = parseJsonArray(raw);
  if (!list) return [];
  const out: ProjectStage[] = [];
  for (let i = 0; i < list.length; i++) {
    const norm = normalizeStageEntry(list[i], i);
    if (norm) out.push(norm);
  }
  return out;
}

export function compareProjectOrder(
  a: Pick<ProjectItem, 'id' | 'archived' | 'sortOrder'>,
  b: Pick<ProjectItem, 'id' | 'archived' | 'sortOrder'>,
): number {
  return Number(a.archived) - Number(b.archived) || (a.sortOrder ?? 0) - (b.sortOrder ?? 0) || a.id - b.id;
}

export function normalizeProject(raw: Record<string, unknown>): ProjectItem {
  const homeList = parseJsonArray(raw.homeModulesOrder ?? raw.home_modules_json);
  return {
    id: Number(raw.id ?? 0),
    projUid: String(raw.projUid ?? raw.proj_uid ?? ''),
    name: String(raw.name ?? ''),
    description: String(raw.description ?? raw.desc ?? ''),
    stage: String(raw.stage ?? ''),
    workspacePath: String(raw.workspacePath ?? raw.local_work_dir ?? raw.work_dir ?? ''),
    archived: Boolean(raw.archived),
    sortOrder: parseIntOrZero(raw.sortOrder ?? raw.sort_order),
    extDirector: Boolean(raw.extDirector ?? raw.ext_director),
    managerBotId: parseNullableId(raw.managerBotId, raw.manager_bot_id),
    stages: parseStagesField(raw.stages ?? raw.stages_json),
    homeModulesOrder: homeList ? homeList.map(String) : [],
  };
}

export function normalizeGroup(raw: Record<string, unknown>): BotGroup {
  return {
    id: Number(raw.id ?? 0),
    projId: Number(raw.projId ?? raw.proj_id ?? 0),
    name: String(raw.name ?? ''),
    sortOrder: Number(raw.sortOrder ?? raw.sort_order ?? 0),
    isDefault: Boolean(raw.isDefault ?? raw.is_default),
  };
}

export function normalizeRole(raw: Record<string, unknown>): BotRole {
  return {
    id: Number(raw.id ?? 0),
    projId: Number(raw.projId ?? raw.proj_id ?? 0),
    name: String(raw.name ?? ''),
    rolePrompt: String(raw.rolePrompt ?? raw.role_prompt ?? ''),
  };
}

export function normalizeBot(raw: Record<string, unknown>, prevPerm?: string): BotItem {
  const perm = String(raw.permMode ?? raw.perm_mode ?? '').trim();
  const rawHandoff = raw.handoffSummary ?? raw.handoff_summary;
  const handoffEnabled = typeof raw.handoffSummaryEnabled === 'boolean'
    ? raw.handoffSummaryEnabled
    : typeof rawHandoff === 'boolean'
      ? rawHandoff
      : rawHandoff !== '0' && rawHandoff !== 'false';
  const botUid = String(raw.botUid ?? raw.bot_uid ?? '').trim();
  const ephemeral = Boolean(raw.ephemeral);
  const rawSvcTier = raw.serviceTier ?? raw.service_tier;
  const rawAvatar = raw.avatarJson ?? raw.avatar_json;
  const lastCompletedAtMs = parsePositiveMs(raw.lastCompletedAtMs ?? raw.last_completed_at_ms);
  const rawVaultMask = raw.vaultFillMask ?? raw.vault_fill_mask;
  const parsedVaultMask =
    rawVaultMask !== undefined && rawVaultMask !== null ? Number(rawVaultMask) : Number.NaN;
  const hasVaultMask = Number.isFinite(parsedVaultMask) && parsedVaultMask >= 0;
  const vaultFillTerm =
    typeof raw.vaultFillTerm === 'boolean'
      ? raw.vaultFillTerm
      : typeof raw.vault_fill_term === 'boolean'
        ? raw.vault_fill_term
        : hasVaultMask
          ? (parsedVaultMask & 1) !== 0
          : false;
  const vaultFillBrowser =
    typeof raw.vaultFillBrowser === 'boolean'
      ? raw.vaultFillBrowser
      : typeof raw.vault_fill_browser === 'boolean'
        ? raw.vault_fill_browser
        : hasVaultMask
          ? (parsedVaultMask & 2) !== 0
          : false;
  const vaultFillMask = hasVaultMask
    ? parsedVaultMask
    : (vaultFillTerm ? 1 : 0) | (vaultFillBrowser ? 2 : 0);
  return {
    id: Number(raw.id ?? raw.bot_id ?? 0),
    ...(botUid ? { botUid } : {}),
    projId: Number(raw.projId ?? raw.proj_id ?? 0),
    roleId: parsePositiveId(raw.roleId, raw.role_id),
    groupId: parseNullableId(raw.groupId, raw.group_id),
    name: String(raw.name ?? ''),
    role: String(raw.role ?? raw.role_name ?? ''),
    vendor: (raw.vendor ?? 'agy') as VendorId,
    model: String(raw.model ?? ''),
    reasoningTier: String(raw.reasoningTier ?? raw.effort ?? 'medium'),
    permMode: perm || prevPerm || 'default',
    serviceTier: typeof rawSvcTier === 'string' ? rawSvcTier : '',
    isManager: Boolean(raw.isManager ?? raw.is_manager),
    orgRole: ephemeral ? 'worker' : normalizeOrgRole(raw.orgRole ?? raw.org_role),
    sortOrder: Number(raw.sortOrder ?? raw.sort_order ?? 0),
    hidden: Boolean(raw.hidden),
    pinned: Boolean(raw.pinned),
    handoffSummary: typeof rawHandoff === 'string' ? rawHandoff : '',
    handoffSummaryEnabled: handoffEnabled,
    execDeviceId: String(raw.execDeviceId ?? raw.exec_device_id ?? ''),
    bindEpoch: Number(raw.bindEpoch ?? raw.bind_epoch ?? 0),
    extraDirs: Array.isArray(raw.extraDirs)
      ? (raw.extraDirs as string[])
      : Array.isArray(raw.dirs) ? (raw.dirs as string[]) : [],
    avatarJson: typeof rawAvatar === 'string' ? rawAvatar : undefined,
    dmConvId: parsePositiveId(raw.dmConvId, raw.dm_conv_id) ?? undefined,
    ...(lastCompletedAtMs ? { lastCompletedAtMs } : {}),
    parentBotId: parsePositiveId(raw.parentBotId, raw.parent_bot_id),
    parentBotUid: String(raw.parentBotUid ?? raw.parent_bot_uid ?? '').trim(),
    ephemeral,
    retiredMs: parsePositiveMs(raw.retiredMs ?? raw.retired_ms) ?? 0,
    vaultFillMask,
    vaultFillTerm,
    vaultFillBrowser,
  };
}

export function buildCreateBotParams(input: CreateBotInput): Record<string, unknown> {
  const params: Record<string, unknown> = {
    proj_id: input.projId,
    name: input.name.trim(),
    role: input.role,
    vendor: input.vendor,
    model: input.model,
    effort: input.reasoningTier ?? 'medium',
    perm_mode: input.permMode,
  };
  if (input.roleId) params.role_id = input.roleId;
  if (input.groupId) params.group_id = input.groupId;
  if (input.serviceTier !== undefined) params.service_tier = input.serviceTier;
  if (input.pinned !== undefined) params.pinned = input.pinned;
  if (input.avatarJson) params.avatar_json = input.avatarJson;
  if (input.forkFromBotId && input.forkFromBotId > 0) params.fork_from_bot_id = input.forkFromBotId;
  if (input.vaultFillTerm !== undefined) params.vault_fill_term = Boolean(input.vaultFillTerm);
  if (input.vaultFillBrowser !== undefined) params.vault_fill_browser = Boolean(input.vaultFillBrowser);
  return params;
}

const BOT_UPDATE_KEY_MAP: ReadonlyArray<readonly [keyof BotItem, string, boolean?]> = [
  ['name', 'name'], ['role', 'role'], ['groupId', 'group_id', true], ['roleId', 'role_id', true],
  ['vendor', 'vendor'], ['model', 'model'], ['reasoningTier', 'effort'], ['permMode', 'perm_mode'],
  ['serviceTier', 'service_tier'], ['hidden', 'hidden'], ['pinned', 'pinned'], ['sortOrder', 'sort_order'],
  ['avatarJson', 'avatar_json'], ['handoffSummaryEnabled', 'handoff_summary'],
  ['orgRole', 'org_role'], ['parentBotUid', 'parent_bot_uid'],
  ['vaultFillMask', 'vault_fill_mask'], ['vaultFillTerm', 'vault_fill_term'], ['vaultFillBrowser', 'vault_fill_browser'],
];

export function buildUpdateBotParams(botId: number, patch: Partial<BotItem>): Record<string, unknown> {
  const params: Record<string, unknown> = { id: botId, bot_id: botId };
  for (const [prop, wire, zeroIfNull] of BOT_UPDATE_KEY_MAP) {
    const val = patch[prop];
    if (val !== undefined) params[wire] = zeroIfNull ? (val ?? 0) : val;
  }
  return params;
}

export function mergeProjectMetaPush(
  cur: ProjectItem,
  raw: Record<string, unknown>,
  projId: number,
): ProjectItem {
  const norm = normalizeProject({ ...cur, ...raw, id: projId });
  return {
    ...cur,
    ...(raw.name !== undefined ? { name: norm.name } : {}),
    ...(raw.desc !== undefined || raw.description !== undefined ? { description: norm.description } : {}),
    ...(raw.stage !== undefined ? { stage: norm.stage } : {}),
    ...(raw.work_dir !== undefined || raw.local_work_dir !== undefined || raw.workspacePath !== undefined
      ? { workspacePath: norm.workspacePath } : {}),
    ...(raw.archived !== undefined ? { archived: norm.archived } : {}),
    ...(raw.sort_order !== undefined || raw.sortOrder !== undefined ? { sortOrder: norm.sortOrder } : {}),
    ...(raw.ext_director !== undefined || raw.extDirector !== undefined ? { extDirector: norm.extDirector } : {}),
    ...(raw.manager_bot_id !== undefined || raw.managerBotId !== undefined ? { managerBotId: norm.managerBotId } : {}),
    ...(raw.stages !== undefined || raw.stages_json !== undefined ? { stages: norm.stages } : {}),
  };
}

export function mergeBotMetaPush(cur: BotItem, raw: Record<string, unknown>): BotItem {
  const src = (raw.bot && typeof raw.bot === 'object' ? raw.bot : raw) as Record<string, unknown>;
  const rawGroupId = pickKey(src, 'group_id', 'groupId');
  const rawRoleId = pickKey(src, 'role_id', 'roleId');
  const rawRole = pickKey(src, 'role', 'role_name');
  const rawTier = src.effort ?? src.reasoning_tier ?? src.reasoningTier;
  const rawPerm = src.perm_mode ?? src.permMode;
  const rawSvcTier = pickKey(src, 'service_tier', 'serviceTier');
  const rawSort = pickKey(src, 'sort_order', 'sortOrder');
  const rawAvatar = pickKey(src, 'avatar_json', 'avatarJson');
  const rawExec = pickKey(src, 'exec_device_id', 'execDeviceId');
  const rawEpoch = pickKey(src, 'bind_epoch', 'bindEpoch');
  const rawHandoff = pickKey(src, 'handoff_summary', 'handoffSummary');
  const rawParentId = pickKey(src, 'parent_bot_id', 'parentBotId');
  const rawParentUid = pickKey(src, 'parent_bot_uid', 'parentBotUid');
  const rawRetiredMs = pickKey(src, 'retired_ms', 'retiredMs');
  const rawOrgRole = pickKey(src, 'org_role', 'orgRole');
  const rawVaultMask = pickKey(src, 'vault_fill_mask', 'vaultFillMask');
  const rawVaultTerm = pickKey(src, 'vault_fill_term', 'vaultFillTerm');
  const rawVaultBrowser = pickKey(src, 'vault_fill_browser', 'vaultFillBrowser');
  const hasVaultUpdate =
    rawVaultMask !== undefined || typeof rawVaultTerm === 'boolean' || typeof rawVaultBrowser === 'boolean';
  const nextVaultTerm =
    typeof rawVaultTerm === 'boolean'
      ? rawVaultTerm
      : typeof rawVaultMask === 'number' && Number.isFinite(rawVaultMask)
        ? (rawVaultMask & 1) !== 0
        : Boolean(cur.vaultFillTerm);
  const nextVaultBrowser =
    typeof rawVaultBrowser === 'boolean'
      ? rawVaultBrowser
      : typeof rawVaultMask === 'number' && Number.isFinite(rawVaultMask)
        ? (rawVaultMask & 2) !== 0
        : Boolean(cur.vaultFillBrowser);
  const nextVaultMask =
    typeof rawVaultMask === 'number' && Number.isFinite(rawVaultMask)
      ? rawVaultMask
      : (nextVaultTerm ? 1 : 0) | (nextVaultBrowser ? 2 : 0);
  const nextEphemeral = typeof src.ephemeral === 'boolean' ? src.ephemeral : Boolean(cur.ephemeral);
  const parsedLastDone = parsePositiveMs(src.lastCompletedAtMs ?? src.last_completed_at_ms);
  const mergedLastDone = parsedLastDone ? Math.max(cur.lastCompletedAtMs ?? 0, parsedLastDone) : undefined;
  const isPresencePacket = src.state !== undefined || src.state_name !== undefined ||
    src.presence_seq !== undefined || src.presenceSeq !== undefined;
  const shouldUpdateExec = typeof rawExec === 'string' && (!isPresencePacket || rawExec.trim().length > 0);
  return {
    ...cur,
    ...(typeof src.name === 'string' && src.name.trim() ? { name: src.name } : {}),
    ...(rawGroupId !== undefined ? { groupId: parsePositiveId(rawGroupId, null) } : {}),
    ...(rawRoleId !== undefined ? { roleId: parsePositiveId(rawRoleId, null) } : {}),
    ...(typeof rawRole === 'string' ? { role: rawRole } : {}),
    ...(typeof src.vendor === 'string' && src.vendor.trim() ? { vendor: src.vendor as VendorId } : {}),
    ...(typeof src.model === 'string' ? { model: src.model } : {}),
    ...(typeof rawTier === 'string' && rawTier.trim() ? { reasoningTier: rawTier.trim() } : {}),
    ...(typeof rawPerm === 'string' && rawPerm.trim() ? { permMode: rawPerm.trim() } : {}),
    ...(typeof rawSvcTier === 'string' ? { serviceTier: rawSvcTier } : {}),
    ...(typeof src.pinned === 'boolean' ? { pinned: src.pinned } : {}),
    ...(typeof src.hidden === 'boolean' ? { hidden: src.hidden } : {}),
    ...(typeof rawSort === 'number' && Number.isFinite(rawSort) ? { sortOrder: rawSort } : {}),
    ...(typeof rawAvatar === 'string' ? { avatarJson: rawAvatar } : {}),
    ...(shouldUpdateExec ? { execDeviceId: rawExec } : {}),
    ...(typeof rawEpoch === 'number' && Number.isFinite(rawEpoch) ? { bindEpoch: rawEpoch } : {}),
    ...(mergedLastDone ? { lastCompletedAtMs: mergedLastDone } : {}),
    ...(typeof rawHandoff === 'string' ? { handoffSummary: rawHandoff } : {}),
    ...(typeof rawHandoff === 'boolean' ? { handoffSummaryEnabled: rawHandoff } : {}),
    ...(typeof src.handoffSummaryEnabled === 'boolean' ? { handoffSummaryEnabled: src.handoffSummaryEnabled } : {}),
    ...(rawParentId !== undefined ? { parentBotId: parsePositiveId(rawParentId, null) } : {}),
    ...(typeof rawParentUid === 'string' ? { parentBotUid: rawParentUid.trim() } : {}),
    ...(typeof src.ephemeral === 'boolean' ? { ephemeral: src.ephemeral } : {}),
    ...(nextEphemeral
      ? { orgRole: 'worker' as BotOrgRole }
      : typeof rawOrgRole === 'string' && rawOrgRole.trim() ? { orgRole: normalizeOrgRole(rawOrgRole) } : {}),
    ...(rawRetiredMs !== undefined ? { retiredMs: parsePositiveMs(rawRetiredMs) ?? 0 } : {}),
    ...(hasVaultUpdate
      ? { vaultFillMask: nextVaultMask, vaultFillTerm: nextVaultTerm, vaultFillBrowser: nextVaultBrowser }
      : {}),
  };
}

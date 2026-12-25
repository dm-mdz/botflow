import { rpcClient } from '../rpc/client';
import { minuteClock } from './minute_clock.svelte';
import { routerStore } from './router.svelte';
import {
  compareProjectOrder,
  isProjectDirectorBot,
  mergeBotMetaPush,
  mergeProjectMetaPush,
  normalizeBot,
  normalizeOrgRole,
  normalizeProject,
  normalizeRole,
  normalizeWorkerResponse,
  parsePositiveMs,
  type BotItem,
  type BotOrgRole,
  type BotRole,
  type ProjectItem,
} from './workspace_normalizers';

export type SessionSwitchMode = 'handoff' | 'clean';

export interface SwitchBotSessionOpts {
  mode: SessionSwitchMode;
  convId?: number;
  clearRedlines?: boolean;
  forceCancel?: boolean;
  deferAfterTurn?: boolean;
  reason?: string;
}

export interface SwitchBotSessionResult {
  ok: boolean;
  mode: SessionSwitchMode;
  oldSess: string;
  newSess: string;
  deferred: boolean;
  handoffSeq?: number;
  msgId?: number;
}

export interface SpawnWorkerOpts {
  label?: string;
  workDir?: string;
  execDeviceId?: string;
  permMode?: string;
}

export interface WorkspaceWorkerState {
  getBots(): BotItem[];
  setBots(next: BotItem[]): void;
  getRetiredByParent(): Record<string, BotItem[]>;
  setRetiredByParent(next: Record<string, BotItem[]>): void;
  getRetiredById(): Record<number, BotItem>;
  setRetiredById(next: Record<number, BotItem>): void;
  dirtyParents: Set<string>;
}

export interface WorkspacePushContext {
  getProjects(): ProjectItem[];
  setProjects(next: ProjectItem[]): void;
  getBots(): BotItem[];
  setBots(next: BotItem[]): void;
  getRoles(): BotRole[];
  setRoles(next: BotRole[]): void;
  scheduleSyncReload(): void;
  onWorkerRetired?: (bot: BotItem) => void;
  onWorkerWoken?: (bot: BotItem) => void;
}

export function dedupeById<T extends { id: number }>(list: readonly T[]): T[] {
  const byId = new Map<number, T>();
  for (const item of list) {
    byId.set(item.id, item);
  }
  return Array.from(byId.values());
}

export function upsertProjectInList(list: readonly ProjectItem[], proj: ProjectItem): ProjectItem[] {
  if (!proj.id) return [...list];
  const idx = list.findIndex((p) => p.id === proj.id);
  const next = idx >= 0 ? list.map((p, i) => (i === idx ? proj : p)) : [...list, proj];
  return dedupeById(next).sort(compareProjectOrder);
}

export function upsertRoleInList(list: readonly BotRole[], raw: Record<string, unknown>): BotRole[] {
  const role = normalizeRole(raw);
  if (!role.id) return [...list];
  const idx = list.findIndex((r) => r.id === role.id);
  if (idx >= 0) {
    const next = list.slice();
    next[idx] = { ...next[idx]!, ...role };
    return next;
  }
  return [...list, role];
}

const STRUCTURAL_PROJ_EVENTS = new Set([
  'created',
  'deleted',
  'archived',
  'restored',
  'copied',
  'workspace_updated',
  'ui_pref_updated',
]);

const PROJECT_META_KEYS = [
  'desc',
  'description',
  'stage',
  'work_dir',
  'local_work_dir',
  'workspacePath',
  'archived',
  'sort_order',
  'sortOrder',
  'ext_director',
  'extDirector',
  'manager_bot_id',
  'managerBotId',
  'stages',
  'stages_json',
] as const;

function hasNonEmptyProjectName(raw: Record<string, unknown>): boolean {
  return typeof raw.name === 'string' && raw.name.trim().length > 0;
}

function hasProjectMetaFields(raw: Record<string, unknown>): boolean {
  if (hasNonEmptyProjectName(raw)) return true;
  for (const key of PROJECT_META_KEYS) {
    const val = raw[key];
    if (val !== undefined && val !== null) return true;
  }
  return false;
}

export function applyProjectPushEvent(
  payload: Record<string, unknown>,
  ctx: WorkspacePushContext,
): void {
  const ev = String(payload.event ?? payload.action ?? payload.kind ?? '').trim();
  if (ev === 'sync') {
    ctx.scheduleSyncReload();
    return;
  }
  if (ev === 'role_updated' || payload.type === 'role_updated') {
    const rawRole = (
      payload.role && typeof payload.role === 'object' ? payload.role : payload
    ) as Record<string, unknown>;
    ctx.setRoles(upsertRoleInList(ctx.getRoles(), rawRole));
    return;
  }
  if (STRUCTURAL_PROJ_EVENTS.has(ev)) {
    ctx.scheduleSyncReload();
    return;
  }
  const raw = (
    payload.project && typeof payload.project === 'object' ? payload.project : payload
  ) as Record<string, unknown>;
  const projId = Number(raw?.id ?? raw?.proj_id ?? 0);
  if (!Number.isFinite(projId) || projId <= 0) {
    if (ev.length > 0) ctx.scheduleSyncReload();
    return;
  }
  const projects = ctx.getProjects();
  const idx = projects.findIndex((p) => p.id === projId);
  if (!hasProjectMetaFields(raw) || (idx < 0 && !hasNonEmptyProjectName(raw))) {
    ctx.scheduleSyncReload();
    return;
  }
  const merged =
    idx >= 0
      ? mergeProjectMetaPush(projects[idx]!, raw, projId)
      : normalizeProject({ ...raw, id: projId });
  ctx.setProjects(upsertProjectInList(projects, merged));
}

export function applyBotPushEvent(
  payload: Record<string, unknown>,
  ctx: WorkspacePushContext,
): void {
  const ev = String(payload.event ?? payload.action ?? payload.kind ?? '').trim();
  if (ev === 'sync') {
    ctx.scheduleSyncReload();
    return;
  }
  if (ev === 'role_updated' || payload.type === 'role_updated') {
    const rawRole = (
      payload.role && typeof payload.role === 'object' ? payload.role : payload
    ) as Record<string, unknown>;
    ctx.setRoles(upsertRoleInList(ctx.getRoles(), rawRole));
    return;
  }
  const src = (
    payload.bot && typeof payload.bot === 'object' ? payload.bot : payload
  ) as Record<string, unknown>;
  const botId = Number(src.bot_id ?? src.botId ?? src.id ?? 0);
  if (!botId || botId <= 0) {
    ctx.scheduleSyncReload();
    return;
  }
  const bots = ctx.getBots();
  const idx = bots.findIndex((b) => b.id === botId);

  if (ev === 'bot_deleted') {
    if (idx < 0) return;
    const removed = bots[idx]!;
    const remaining = bots.filter((b) => b.id !== botId);
    ctx.setBots(remaining);
    if (routerStore.selectedBotId === botId) {
      const fallback = remaining.find((b) => b.projId === removed.projId && !b.hidden);
      routerStore.selectedBotId = fallback?.id ?? 0;
      if (removed.dmConvId && routerStore.convId === removed.dmConvId) {
        routerStore.convId = fallback?.dmConvId ?? 0;
        if (!fallback && routerStore.activePane === 'chat') {
          routerStore.navigate('home');
        }
      }
    }
    return;
  }

  if (ev === 'bot_retired') {
    const retiredAt = parsePositiveMs(src.retired_ms ?? src.retiredMs) ?? Date.now();
    const retiredBot: BotItem =
      idx >= 0
        ? {
            ...mergeBotMetaPush(bots[idx]!, src),
            ephemeral: true,
            hidden: true,
            retiredMs: retiredAt,
          }
        : normalizeBot({
            ...src,
            id: botId,
            ephemeral: true,
            hidden: true,
            retired_ms: retiredAt,
          });
    if (idx >= 0) {
      ctx.setBots(bots.filter((b) => b.id !== botId));
    }
    ctx.onWorkerRetired?.(retiredBot);
    return;
  }

  if (ev === 'bot_created' || ev === 'bot_woken') {
    const projId = Number(src.proj_id ?? src.projId ?? 0);
    const name = typeof src.name === 'string' ? src.name.trim() : '';
    const dmConvId = Number(src.dm_conv_id ?? src.dmConvId ?? 0);
    if (projId <= 0 || !name) {
      if (ev === 'bot_woken') {
        ctx.onWorkerWoken?.(normalizeBot({ ...src, id: botId, hidden: false, retired_ms: 0 }));
      }
      ctx.scheduleSyncReload();
      return;
    }
    const proj = ctx.getProjects().find((p) => p.id === projId);
    const norm = normalizeBot({
      ...src,
      id: botId,
      proj_id: projId,
      ...(ev === 'bot_woken' ? { hidden: false, retired_ms: 0 } : {}),
    });
    const withMgr =
      proj?.managerBotId === botId
        ? { ...norm, isManager: true, orgRole: 'worker' as const }
        : norm;
    const next = idx >= 0 ? bots.map((b, i) => (i === idx ? { ...b, ...withMgr } : b)) : [...bots, withMgr];
    ctx.setBots(dedupeById(next));
    if (ev === 'bot_woken') {
      ctx.onWorkerWoken?.(withMgr);
    }
    if (dmConvId <= 0) {
      ctx.scheduleSyncReload();
    }
    return;
  }

  if (idx >= 0) {
    const prev = bots[idx]!;
    const proj = ctx.getProjects().find((p) => p.id === prev.projId);
    const mergedRaw = mergeBotMetaPush(prev, src);
    const merged =
      proj?.managerBotId === botId
        ? { ...mergedRaw, isManager: true, orgRole: 'worker' as const }
        : mergedRaw;
    const next = bots.slice();
    next[idx] = merged;
    ctx.setBots(next);
    if ((merged.lastCompletedAtMs ?? 0) > (prev.lastCompletedAtMs ?? 0)) {
      minuteClock.tickNow();
    }
  } else {
    ctx.scheduleSyncReload();
  }
}

const ABNORMAL_TURN_STATUSES = new Set([
  'aborted',
  'cancelled',
  'canceled',
  'error',
  'failed',
  'interrupted',
]);

export function applyTurnStreamCompletedPush(
  payload: Record<string, unknown>,
  ctx: WorkspacePushContext,
): void {
  const kind = String(payload.kind ?? payload.event ?? payload.type ?? '').trim().toLowerCase();
  const isDone = kind === 'done' || kind === 'turn_done' || payload.done === true;
  if (!isDone) return;
  const status = String(payload.status ?? '').trim().toLowerCase();
  const hasErr =
    (typeof payload.error === 'string' && payload.error.trim().length > 0) ||
    (typeof payload.error_msg === 'string' && payload.error_msg.trim().length > 0);
  if (
    payload.aborted === true ||
    payload.cancelled === true ||
    payload.canceled === true ||
    hasErr ||
    (status && ABNORMAL_TURN_STATUSES.has(status))
  ) {
    return;
  }
  const botId = Number(payload.bot_id ?? payload.botId ?? 0);
  if (!Number.isFinite(botId) || botId <= 0) return;
  const finishedAtMs = parsePositiveMs(payload.finished_at_ms ?? payload.finishedAtMs) ?? Date.now();
  const bots = ctx.getBots();
  const idx = bots.findIndex((b) => b.id === botId);
  if (idx >= 0) {
    const prev = bots[idx]!;
    if (finishedAtMs > (prev.lastCompletedAtMs ?? 0)) {
      const next = bots.slice();
      next[idx] = { ...prev, lastCompletedAtMs: finishedAtMs };
      ctx.setBots(next);
    }
    minuteClock.tickNow();
  }
}

export function recordRetiredWorkerInState(state: WorkspaceWorkerState, bot: BotItem): void {
  const retired: BotItem = {
    ...bot,
    ephemeral: true,
    hidden: true,
    retiredMs: bot.retiredMs && bot.retiredMs > 0 ? bot.retiredMs : Date.now(),
  };
  state.setRetiredById({ ...state.getRetiredById(), [retired.id]: retired });
  const pUid = retired.parentBotUid?.trim() ?? '';
  if (!pUid) return;
  state.dirtyParents.add(pUid);
  const byParent = state.getRetiredByParent();
  const cur = byParent[pUid];
  if (cur) {
    const next = [retired, ...cur.filter((b) => b.id !== retired.id)].sort(
      (a, b) => (b.retiredMs ?? 0) - (a.retiredMs ?? 0),
    );
    state.setRetiredByParent({ ...byParent, [pUid]: next });
  }
}

export function clearRetiredWorkerInState(
  state: WorkspaceWorkerState,
  botId: number,
  parentBotUid?: string,
): void {
  const byId = state.getRetiredById();
  const prev = byId[botId];
  if (prev) {
    const nextById = { ...byId };
    delete nextById[botId];
    state.setRetiredById(nextById);
  }
  const pUid = (parentBotUid ?? prev?.parentBotUid ?? '').trim();
  const byParent = state.getRetiredByParent();
  if (pUid && byParent[pUid]) {
    state.setRetiredByParent({ ...byParent, [pUid]: byParent[pUid]!.filter((b) => b.id !== botId) });
  }
}

export async function spawnWorkerRpc(
  state: WorkspaceWorkerState,
  parentBot: BotItem,
  opts?: SpawnWorkerOpts,
): Promise<BotItem> {
  const res = await rpcClient.call<Record<string, unknown>>('chat.bot.worker.spawn', {
    parent_bot_id: parentBot.id,
    ...(parentBot.botUid ? { parent_bot_uid: parentBot.botUid } : {}),
    ...(opts?.label?.trim() ? { label: opts.label.trim() } : {}),
    ...(opts?.workDir?.trim() ? { work_dir: opts.workDir.trim() } : {}),
    ...(opts?.execDeviceId?.trim() ? { exec_device_id: opts.execDeviceId.trim() } : {}),
    ...(opts?.permMode?.trim() ? { perm_mode: opts.permMode.trim() } : {}),
  });
  const worker = normalizeWorkerResponse(
    res,
    {
      projId: parentBot.projId,
      parentBotId: parentBot.id,
      parentBotUid: parentBot.botUid,
      execDeviceId: parentBot.execDeviceId,
      vendor: parentBot.vendor,
      model: parentBot.model,
      role: parentBot.role,
      roleId: parentBot.roleId,
    },
    false,
  );
  const bots = state.getBots();
  const idx = bots.findIndex((b) => b.id === worker.id);
  state.setBots(idx >= 0 ? bots.map((b, i) => (i === idx ? worker : b)) : [...bots, worker]);
  return worker;
}

export async function retireWorkerRpc(
  state: WorkspaceWorkerState,
  botId: number,
  reason?: string,
): Promise<void> {
  const bots = state.getBots();
  const cur = bots.find((b) => b.id === botId);
  const res = await rpcClient.call<Record<string, unknown>>('chat.bot.worker.retire', {
    bot_id: botId,
    ...(cur?.botUid ? { bot_uid: cur.botUid } : {}),
    ...(reason ? { reason } : {}),
  });
  state.setBots(bots.filter((b) => b.id !== botId));
  const retiredBot: BotItem = cur
    ? {
        ...cur,
        parentBotUid: String(res.parent_bot_uid ?? cur.parentBotUid ?? '').trim(),
        ephemeral: true,
        hidden: true,
        retiredMs: parsePositiveMs(res.retired_ms ?? res.retiredMs) ?? Date.now(),
      }
    : normalizeWorkerResponse(res, { id: botId }, true);
  recordRetiredWorkerInState(state, retiredBot);
}

export async function wakeWorkerRpc(state: WorkspaceWorkerState, botId: number): Promise<BotItem> {
  const bots = state.getBots();
  const prev = bots.find((b) => b.id === botId) ?? state.getRetiredById()[botId];
  const res = await rpcClient.call<Record<string, unknown>>('chat.bot.worker.wake', {
    bot_id: botId,
    ...(prev?.botUid ? { bot_uid: prev.botUid } : {}),
  });
  const woken = normalizeWorkerResponse(res, { ...prev, id: botId }, false);
  const idx = bots.findIndex((b) => b.id === woken.id);
  state.setBots(idx >= 0 ? bots.map((b, i) => (i === idx ? woken : b)) : [...bots, woken]);
  clearRetiredWorkerInState(state, woken.id, woken.parentBotUid);
  return woken;
}

export async function listRetiredWorkersRpc(
  state: WorkspaceWorkerState,
  parentBotUid: string,
  projId: number,
  force = false,
  parentBotId?: number,
): Promise<BotItem[]> {
  const uid = parentBotUid.trim();
  const key = uid || (parentBotId && parentBotId > 0 ? `id:${parentBotId}` : '');
  const byParent = state.getRetiredByParent();
  if (!force && key && key in byParent && !state.dirtyParents.has(key)) {
    return byParent[key]!;
  }
  const res = await rpcClient.call<{ items?: Record<string, unknown>[] }>('chat.bot.retired.list', {
    proj_id: projId,
    ...(uid ? { parent_bot_uid: uid } : {}),
    ...(parentBotId && parentBotId > 0 ? { parent_bot_id: parentBotId } : {}),
  });
  const items = (Array.isArray(res?.items) ? res.items : []).map((raw) =>
    normalizeBot({ ...raw, ephemeral: true, hidden: true }),
  );
  if (key) {
    state.setRetiredByParent({ ...state.getRetiredByParent(), [key]: items });
    state.dirtyParents.delete(key);
  }
  if (items.length > 0) {
    const nextById = { ...state.getRetiredById() };
    for (const item of items) nextById[item.id] = item;
    state.setRetiredById(nextById);
  }
  return items;
}

export async function setBotOrgRoleRpc(
  bots: readonly BotItem[],
  proj: ProjectItem | undefined,
  botId: number,
  orgRole: BotOrgRole,
  setBots: (next: BotItem[]) => void,
): Promise<void> {
  const cur = bots.find((b) => b.id === botId);
  if (!cur) return;
  const isDirector = isProjectDirectorBot(proj, cur) || cur.isManager;
  if (orgRole === 'foreman' && (isDirector || cur.ephemeral)) {
    throw new Error('一级项目管理或临时分身不可设为二级管理');
  }
  const res = await rpcClient.call<Record<string, unknown>>('chat.bot.update', {
    id: botId,
    bot_id: botId,
    org_role: orgRole,
  });
  const rawBot = (res?.bot && typeof res.bot === 'object' ? res.bot : res) as Record<string, unknown>;
  const resolved =
    typeof rawBot?.org_role === 'string' && rawBot.org_role.trim()
      ? normalizeOrgRole(rawBot.org_role)
      : orgRole;
  const idx = bots.findIndex((b) => b.id === botId);
  if (idx >= 0) {
    const curUid = cur.botUid?.trim() ?? '';
    const demotingForeman = cur.orgRole === 'foreman' && resolved === 'worker';
    const next = bots.map((b, i) => {
      if (i === idx) {
        return {
          ...b,
          orgRole: resolved,
          ...(resolved === 'foreman' ? { parentBotUid: '', parentBotId: null } : {}),
        };
      }
      if (
        demotingForeman &&
        !b.ephemeral &&
        b.projId === cur.projId &&
        ((curUid && b.parentBotUid?.trim() === curUid) || b.parentBotId === cur.id)
      ) {
        return { ...b, parentBotUid: '', parentBotId: null };
      }
      return b;
    });
    setBots(next);
  }
}

export async function switchBotSessionRpc(
  bot: BotItem | undefined,
  botId: number,
  opts: SwitchBotSessionOpts,
): Promise<SwitchBotSessionResult> {
  const convId = opts.convId ?? bot?.dmConvId ?? 0;
  const mode: SessionSwitchMode = opts.mode;
  const forceCancel = Boolean(opts.forceCancel);
  const deferAfterTurn = opts.deferAfterTurn !== undefined ? opts.deferAfterTurn : !forceCancel;
  const clearRedlines = opts.clearRedlines !== undefined ? opts.clearRedlines : mode === 'clean';
  const res = await rpcClient.call<Record<string, unknown>>('chat.handoff.trigger', {
    bot_id: botId,
    conv_id: convId,
    mode,
    reason: opts.reason ?? (mode === 'clean' ? 'manual_clean_ui' : 'manual_handoff_ui'),
    defer_after_turn: deferAfterTurn,
    skip_summary: mode === 'clean',
    clear_redlines: clearRedlines,
    force_cancel: forceCancel,
  });
  return {
    ok: res?.ok !== false,
    mode: res?.mode === 'clean' ? 'clean' : mode,
    oldSess: String(res?.old_sess ?? ''),
    newSess: String(res?.new_sess ?? ''),
    deferred: Boolean(res?.deferred),
    ...(typeof res?.handoff_seq === 'number' ? { handoffSeq: res.handoff_seq } : {}),
    ...(typeof res?.msg_id === 'number' ? { msgId: res.msg_id } : {}),
  };
}

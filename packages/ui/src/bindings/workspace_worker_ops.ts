/** Workspace ephemeral-worker & session-switch RPC helpers. */
import { rpcClient } from '../rpc/client';
import {
  isProjectDirectorBot, normalizeBot, normalizeOrgRole, normalizeWorkerResponse, parsePositiveMs,
  type BotItem, type BotOrgRole, type ProjectItem,
} from './workspace_normalizers';

export type SessionSwitchMode = 'handoff' | 'clean';
export interface SwitchBotSessionOpts {
  mode: SessionSwitchMode; convId?: number; clearRedlines?: boolean;
  forceCancel?: boolean; deferAfterTurn?: boolean; reason?: string;
}
export interface SwitchBotSessionResult { ok: boolean; mode: SessionSwitchMode; oldSess: string; newSess: string; deferred: boolean; handoffSeq?: number; msgId?: number; }
export interface SpawnWorkerOpts { label?: string; workDir?: string; execDeviceId?: string; permMode?: string; }
export interface WorkspaceWorkerState {
  getBots: () => BotItem[]; setBots: (next: BotItem[]) => void;
  getRetiredById: () => Record<number, BotItem>; setRetiredById: (next: Record<number, BotItem>) => void;
  getRetiredByParent: () => Record<string, BotItem[]>; setRetiredByParent: (next: Record<string, BotItem[]>) => void;
  dirtyParents: Set<string>;
}

const upsertBot = (bots: readonly BotItem[], bot: BotItem): BotItem[] => {
  const idx = bots.findIndex((b) => b.id === bot.id);
  return idx >= 0 ? bots.map((b, i) => (i === idx ? bot : b)) : [...bots, bot];
};

export function recordRetiredWorkerInState(state: WorkspaceWorkerState, bot: BotItem): void {
  const retired: BotItem = { ...bot, ephemeral: true, hidden: true, retiredMs: bot.retiredMs && bot.retiredMs > 0 ? bot.retiredMs : Date.now() };
  state.setRetiredById({ ...state.getRetiredById(), [retired.id]: retired });
  const pUid = retired.parentBotUid?.trim() ?? '';
  if (!pUid) return;
  state.dirtyParents.add(pUid);
  const byParent = state.getRetiredByParent(), cur = byParent[pUid];
  if (cur) {
    const next = [retired, ...cur.filter((b) => b.id !== retired.id)].sort((a, b) => (b.retiredMs ?? 0) - (a.retiredMs ?? 0));
    state.setRetiredByParent({ ...byParent, [pUid]: next });
  }
}

export function clearRetiredWorkerInState(state: WorkspaceWorkerState, botId: number, parentBotUid?: string): void {
  const byId = state.getRetiredById(), prev = byId[botId];
  if (prev) {
    const next = { ...byId };
    delete next[botId];
    state.setRetiredById(next);
  }
  const pUid = (parentBotUid ?? prev?.parentBotUid ?? '').trim(), byParent = state.getRetiredByParent();
  if (pUid && byParent[pUid]) {
    state.setRetiredByParent({ ...byParent, [pUid]: byParent[pUid]!.filter((b) => b.id !== botId) });
  }
}

export async function spawnWorkerRpc(state: WorkspaceWorkerState, parentBot: BotItem, opts?: SpawnWorkerOpts): Promise<BotItem> {
  const res = await rpcClient.call<Record<string, unknown>>('chat.bot.worker.spawn', {
    parent_bot_id: parentBot.id,
    ...(parentBot.botUid ? { parent_bot_uid: parentBot.botUid } : {}),
    ...(opts?.label?.trim() ? { label: opts.label.trim() } : {}),
    ...(opts?.workDir?.trim() ? { work_dir: opts.workDir.trim() } : {}),
    ...(opts?.execDeviceId?.trim() ? { exec_device_id: opts.execDeviceId.trim() } : {}),
    ...(opts?.permMode?.trim() ? { perm_mode: opts.permMode.trim() } : {}),
  });
  const worker = normalizeWorkerResponse(res, { projId: parentBot.projId, parentBotId: parentBot.id, parentBotUid: parentBot.botUid, execDeviceId: parentBot.execDeviceId, vendor: parentBot.vendor, model: parentBot.model, role: parentBot.role, roleId: parentBot.roleId }, false);
  state.setBots(upsertBot(state.getBots(), worker));
  return worker;
}

export async function retireWorkerRpc(state: WorkspaceWorkerState, botId: number, reason?: string): Promise<void> {
  const bots = state.getBots(), cur = bots.find((b) => b.id === botId);
  const res = await rpcClient.call<Record<string, unknown>>('chat.bot.worker.retire', {
    bot_id: botId, ...(cur?.botUid ? { bot_uid: cur.botUid } : {}), ...(reason ? { reason } : {}),
  });
  state.setBots(bots.filter((b) => b.id !== botId));
  const retiredBot: BotItem = cur
    ? { ...cur, parentBotUid: String(res.parent_bot_uid ?? cur.parentBotUid ?? '').trim(), ephemeral: true, hidden: true, retiredMs: parsePositiveMs(res.retired_ms ?? res.retiredMs) ?? Date.now() }
    : normalizeWorkerResponse(res, { id: botId }, true);
  recordRetiredWorkerInState(state, retiredBot);
}

export async function wakeWorkerRpc(state: WorkspaceWorkerState, botId: number): Promise<BotItem> {
  const bots = state.getBots(), prev = bots.find((b) => b.id === botId) ?? state.getRetiredById()[botId];
  const res = await rpcClient.call<Record<string, unknown>>('chat.bot.worker.wake', { bot_id: botId, ...(prev?.botUid ? { bot_uid: prev.botUid } : {}) });
  const woken = normalizeWorkerResponse(res, { ...prev, id: botId }, false);
  state.setBots(upsertBot(bots, woken));
  clearRetiredWorkerInState(state, woken.id, woken.parentBotUid);
  return woken;
}

export async function listRetiredWorkersRpc(state: WorkspaceWorkerState, parentBotUid: string, projId: number, force = false, parentBotId?: number): Promise<BotItem[]> {
  const uid = parentBotUid.trim(), key = uid || (parentBotId && parentBotId > 0 ? `id:${parentBotId}` : '');
  const byParent = state.getRetiredByParent();
  if (!force && key && key in byParent && !state.dirtyParents.has(key)) return byParent[key]!;
  const res = await rpcClient.call<{ items?: Record<string, unknown>[] }>('chat.bot.retired.list', {
    proj_id: projId, ...(uid ? { parent_bot_uid: uid } : {}), ...(parentBotId && parentBotId > 0 ? { parent_bot_id: parentBotId } : {}),
  });
  const items = (Array.isArray(res?.items) ? res.items : []).map((raw) => normalizeBot({ ...raw, ephemeral: true, hidden: true }));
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

export async function setBotOrgRoleRpc(bots: readonly BotItem[], proj: ProjectItem | undefined, botId: number, orgRole: BotOrgRole, setBots: (next: BotItem[]) => void): Promise<void> {
  const cur = bots.find((b) => b.id === botId);
  if (!cur) return;
  if (orgRole === 'foreman' && (isProjectDirectorBot(proj, cur) || cur.isManager || cur.ephemeral)) {
    throw new Error('一级项目管理或临时分身不可设为二级管理');
  }
  const res = await rpcClient.call<Record<string, unknown>>('chat.bot.update', { id: botId, bot_id: botId, org_role: orgRole });
  const rawBot = (res?.bot && typeof res.bot === 'object' ? res.bot : res) as Record<string, unknown>;
  const resolved = typeof rawBot?.org_role === 'string' && rawBot.org_role.trim() ? normalizeOrgRole(rawBot.org_role) : orgRole;
  const idx = bots.findIndex((b) => b.id === botId);
  if (idx < 0) return;
  const curUid = cur.botUid?.trim() ?? '', demoting = cur.orgRole === 'foreman' && resolved === 'worker';
  setBots(bots.map((b, i) => {
    if (i === idx) return { ...b, orgRole: resolved, ...(resolved === 'foreman' ? { parentBotUid: '', parentBotId: null } : {}) };
    if (demoting && !b.ephemeral && b.projId === cur.projId && ((curUid && b.parentBotUid?.trim() === curUid) || b.parentBotId === cur.id)) {
      return { ...b, parentBotUid: '', parentBotId: null };
    }
    return b;
  }));
}

export async function switchBotSessionRpc(bot: BotItem | undefined, botId: number, opts: SwitchBotSessionOpts): Promise<SwitchBotSessionResult> {
  const mode = opts.mode, forceCancel = Boolean(opts.forceCancel);
  const res = await rpcClient.call<Record<string, unknown>>('chat.handoff.trigger', {
    bot_id: botId, conv_id: opts.convId ?? bot?.dmConvId ?? 0, mode,
    reason: opts.reason ?? (mode === 'clean' ? 'manual_clean_ui' : 'manual_handoff_ui'),
    defer_after_turn: opts.deferAfterTurn !== undefined ? opts.deferAfterTurn : !forceCancel,
    skip_summary: mode === 'clean', clear_redlines: opts.clearRedlines !== undefined ? opts.clearRedlines : mode === 'clean', force_cancel: forceCancel,
  });
  return {
    ok: res?.ok !== false, mode: res?.mode === 'clean' ? 'clean' : mode,
    oldSess: String(res?.old_sess ?? ''), newSess: String(res?.new_sess ?? ''), deferred: Boolean(res?.deferred),
    ...(typeof res?.handoff_seq === 'number' ? { handoffSeq: res.handoff_seq } : {}),
    ...(typeof res?.msg_id === 'number' ? { msgId: res.msg_id } : {}),
  };
}

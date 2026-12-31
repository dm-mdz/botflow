import { minuteClock } from './minute_clock.svelte';
import { routerStore } from './router.svelte';
import {
  compareProjectOrder, mergeBotMetaPush, mergeProjectMetaPush, normalizeBot, normalizeProject,
  normalizeRole, parsePositiveMs, type BotItem, type BotRole, type ProjectItem,
} from './workspace_normalizers';

export interface WorkspacePushContext {
  getProjects(): ProjectItem[]; setProjects(next: ProjectItem[]): void;
  getBots(): BotItem[]; setBots(next: BotItem[]): void;
  getRoles(): BotRole[]; setRoles(next: BotRole[]): void;
  scheduleSyncReload(): void;
  onWorkerRetired?: (bot: BotItem) => void;
  onWorkerWoken?: (bot: BotItem) => void;
}

export function dedupeById<T extends { id: number }>(list: readonly T[]): T[] {
  const byId = new Map<number, T>();
  for (const item of list) byId.set(item.id, item);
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
  return idx >= 0 ? list.map((r, i) => (i === idx ? { ...r, ...role } : r)) : [...list, role];
}

const STRUCTURAL_PROJ_EVENTS = new Set(['created', 'deleted', 'archived', 'restored', 'copied', 'workspace_updated', 'ui_pref_updated']);
const PROJECT_META_KEYS = ['desc', 'description', 'stage', 'work_dir', 'local_work_dir', 'workspacePath', 'archived', 'sort_order', 'sortOrder', 'ext_director', 'extDirector', 'manager_bot_id', 'managerBotId', 'stages', 'stages_json'] as const;
const ABNORMAL_TURN_STATUSES = new Set(['aborted', 'cancelled', 'canceled', 'error', 'failed', 'interrupted']);
const hasName = (r: Record<string, unknown>): boolean => typeof r.name === 'string' && r.name.trim().length > 0;
const applyMgr = (bot: BotItem, proj: ProjectItem | undefined): BotItem => (proj?.managerBotId === bot.id ? { ...bot, isManager: true, orgRole: 'worker' } : bot);

export function applyProjectPushEvent(payload: Record<string, unknown>, ctx: WorkspacePushContext): void {
  const ev = String(payload.event ?? payload.action ?? payload.kind ?? '').trim();
  if (ev === 'proj_groups_updated') return;
  if (ev === 'sync' || STRUCTURAL_PROJ_EVENTS.has(ev)) return ctx.scheduleSyncReload();
  if (ev === 'role_updated' || payload.type === 'role_updated') {
    const rawRole = (payload.role && typeof payload.role === 'object' ? payload.role : payload) as Record<string, unknown>;
    ctx.setRoles(upsertRoleInList(ctx.getRoles(), rawRole));
    return;
  }
  const raw = (payload.project && typeof payload.project === 'object' ? payload.project : payload) as Record<string, unknown>;
  const projId = Number(raw?.id ?? raw?.proj_id ?? 0);
  if (!Number.isFinite(projId) || projId <= 0) return ev.length > 0 ? ctx.scheduleSyncReload() : undefined;
  const projects = ctx.getProjects(), idx = projects.findIndex((p) => p.id === projId);
  const hasMeta = hasName(raw) || PROJECT_META_KEYS.some((k) => raw[k] !== undefined && raw[k] !== null);
  if (!hasMeta || (idx < 0 && !hasName(raw))) return ctx.scheduleSyncReload();
  const merged = idx >= 0 ? mergeProjectMetaPush(projects[idx]!, raw, projId) : normalizeProject({ ...raw, id: projId });
  ctx.setProjects(upsertProjectInList(projects, merged));
}

export function applyBotPushEvent(payload: Record<string, unknown>, ctx: WorkspacePushContext): void {
  const ev = String(payload.event ?? payload.action ?? payload.kind ?? '').trim();
  if (ev === 'sync') return ctx.scheduleSyncReload();
  if (ev === 'role_updated' || payload.type === 'role_updated') {
    const rawRole = (payload.role && typeof payload.role === 'object' ? payload.role : payload) as Record<string, unknown>;
    ctx.setRoles(upsertRoleInList(ctx.getRoles(), rawRole));
    return;
  }
  const src = (payload.bot && typeof payload.bot === 'object' ? payload.bot : payload) as Record<string, unknown>;
  const botId = Number(src.bot_id ?? src.botId ?? src.id ?? 0);
  if (!botId || botId <= 0) return ctx.scheduleSyncReload();
  const bots = ctx.getBots(), idx = bots.findIndex((b) => b.id === botId);
  if (ev === 'bot_deleted') {
    if (idx < 0) return;
    const removed = bots[idx]!, remaining = bots.filter((b) => b.id !== botId);
    ctx.setBots(remaining);
    if (routerStore.selectedBotId === botId) {
      const fb = remaining.find((b) => b.projId === removed.projId && !b.hidden);
      routerStore.selectedBotId = fb?.id ?? 0;
      if (removed.dmConvId && routerStore.convId === removed.dmConvId) {
        routerStore.convId = fb?.dmConvId ?? 0;
        if (!fb && routerStore.activePane === 'chat') routerStore.navigate('home');
      }
    }
    return;
  }
  if (ev === 'bot_retired') {
    const retiredAt = parsePositiveMs(src.retired_ms ?? src.retiredMs) ?? Date.now();
    const retiredBot = idx >= 0
      ? { ...mergeBotMetaPush(bots[idx]!, src), ephemeral: true, hidden: true, retiredMs: retiredAt }
      : normalizeBot({ ...src, id: botId, ephemeral: true, hidden: true, retired_ms: retiredAt });
    if (idx >= 0) ctx.setBots(bots.filter((b) => b.id !== botId));
    ctx.onWorkerRetired?.(retiredBot);
    return;
  }
  if (ev === 'bot_created' || ev === 'bot_woken') {
    const projId = Number(src.proj_id ?? src.projId ?? 0), dmConvId = Number(src.dm_conv_id ?? src.dmConvId ?? 0);
    if (projId <= 0 || !hasName(src)) {
      if (ev === 'bot_woken') ctx.onWorkerWoken?.(normalizeBot({ ...src, id: botId, hidden: false, retired_ms: 0 }));
      ctx.scheduleSyncReload();
      return;
    }
    const norm = applyMgr(normalizeBot({ ...src, id: botId, proj_id: projId, ...(ev === 'bot_woken' ? { hidden: false, retired_ms: 0 } : {}) }), ctx.getProjects().find((p) => p.id === projId));
    ctx.setBots(dedupeById(idx >= 0 ? bots.map((b, i) => (i === idx ? { ...b, ...norm } : b)) : [...bots, norm]));
    if (ev === 'bot_woken') ctx.onWorkerWoken?.(norm);
    if (dmConvId <= 0) ctx.scheduleSyncReload();
    return;
  }
  if (idx >= 0) {
    const prev = bots[idx]!;
    const merged = applyMgr(mergeBotMetaPush(prev, src), ctx.getProjects().find((p) => p.id === prev.projId));
    ctx.setBots(bots.map((b, i) => (i === idx ? merged : b)));
    if ((merged.lastCompletedAtMs ?? 0) > (prev.lastCompletedAtMs ?? 0)) minuteClock.tickNow();
  } else {
    ctx.scheduleSyncReload();
  }
}

export function applyTurnStreamCompletedPush(payload: Record<string, unknown>, ctx: WorkspacePushContext): void {
  const kind = String(payload.kind ?? payload.event ?? payload.type ?? '').trim().toLowerCase();
  if (kind !== 'done' && kind !== 'turn_done' && payload.done !== true) return;
  const status = String(payload.status ?? '').trim().toLowerCase();
  const hasErr = (typeof payload.error === 'string' && payload.error.trim().length > 0) || (typeof payload.error_msg === 'string' && payload.error_msg.trim().length > 0);
  if (payload.aborted === true || payload.cancelled === true || payload.canceled === true || hasErr || (status && ABNORMAL_TURN_STATUSES.has(status))) return;
  const botId = Number(payload.bot_id ?? payload.botId ?? 0);
  if (!Number.isFinite(botId) || botId <= 0) return;
  const finishedAtMs = parsePositiveMs(payload.finished_at_ms ?? payload.finishedAtMs) ?? Date.now();
  const bots = ctx.getBots(), idx = bots.findIndex((b) => b.id === botId);
  if (idx < 0) return;
  const prev = bots[idx]!;
  if (finishedAtMs > (prev.lastCompletedAtMs ?? 0)) ctx.setBots(bots.map((b, i) => (i === idx ? { ...prev, lastCompletedAtMs: finishedAtMs } : b)));
  minuteClock.tickNow();
}

export {
  clearRetiredWorkerInState, listRetiredWorkersRpc, recordRetiredWorkerInState, retireWorkerRpc,
  setBotOrgRoleRpc, spawnWorkerRpc, switchBotSessionRpc, wakeWorkerRpc,
  type SessionSwitchMode, type SpawnWorkerOpts, type SwitchBotSessionOpts, type SwitchBotSessionResult, type WorkspaceWorkerState,
} from './workspace_worker_ops';

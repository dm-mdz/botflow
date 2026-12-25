import { observeHostServerClock } from '../lib/server-clock';
import { rpcClient } from '../rpc/client';
import { hostBridge } from '../rpc/host_bridge';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { presenceStore } from './presence.svelte';
import { routerStore } from './router.svelte';
import { streamStore } from './stream.svelte';
import { SyncRefreshScheduler } from './sync_refresh_coordinator';
import {
  buildCreateBotParams, buildUpdateBotParams, compareProjectOrder, isForemanBot,
  isProjectDirectorBot, isRetiredWorker, normalizeBot, normalizeGroup,
  normalizeProject, normalizeRole,
  type BotGroup, type BotItem, type BotOrgRole, type BotRole, type CreateBotInput,
  type ProjectItem, type ProjectStage, type RemoteWorkspaceEntry,
} from './workspace_normalizers';
import {
  applyBotPushEvent, applyProjectPushEvent, applyTurnStreamCompletedPush,
  clearRetiredWorkerInState, listRetiredWorkersRpc, recordRetiredWorkerInState,
  retireWorkerRpc, setBotOrgRoleRpc, spawnWorkerRpc, switchBotSessionRpc,
  upsertProjectInList, wakeWorkerRpc,
  type SessionSwitchMode, type SpawnWorkerOpts, type SwitchBotSessionOpts,
  type SwitchBotSessionResult, type WorkspacePushContext, type WorkspaceWorkerState,
} from './workspace_push';
import {
  buildCreatedBotItem, buildFallbackManagerBot, buildProjectUpdatePayload,
  computeSortOrderDiff, mergeWorkspaceSnapshot, type ProjectUpdatePatch,
} from './workspace_snapshot';

export { isForemanBot, isProjectDirectorBot, isRetiredWorker };
export type {
  BotGroup, BotItem, BotOrgRole, BotRole, ProjectItem, ProjectStage,
  RemoteWorkspaceEntry, SessionSwitchMode, SwitchBotSessionOpts, SwitchBotSessionResult,
};

class WorkspaceStore {
  projects = $state<ProjectItem[]>([]);
  groups = $state<BotGroup[]>([]);
  roles = $state<BotRole[]>([]);
  bots = $state<BotItem[]>([]);
  retiredByParentUid = $state<Record<string, BotItem[]>>({});
  retiredById = $state<Record<number, BotItem>>({});
  remoteWorkspaces = $state<RemoteWorkspaceEntry[]>([]);
  bootId = $state<string>('');
  lastPushSeq = $state<number>(0);
  private retiredDirtyParents = new Set<string>();
  private unsubProj: (() => void) | null = null;
  private unsubBot: (() => void) | null = null;
  private unsubTurnStream: (() => void) | null = null;
  private inFlightFullSnapshot: Promise<void> | null = null;
  private snapshotController: AbortController | null = null;
  private documentHidden = false;
  private trailingFullSnapshotRequested = false;
  private syncScheduler = new SyncRefreshScheduler({
    initialDebounceMs: 800,
    minCooldownMs: 4000,
    run: () => this.runSyncSnapshot(),
  });

  private scheduleSyncReload(): void {
    this.syncScheduler.schedule();
  }

  private async runSyncSnapshot(): Promise<void> {
    if (this.inFlightFullSnapshot !== null) {
      this.trailingFullSnapshotRequested = true;
      await this.inFlightFullSnapshot.catch(() => undefined);
      if (this.documentHidden) {
        this.trailingFullSnapshotRequested = false;
        this.syncScheduler.schedule();
        return;
      }
      if (!this.trailingFullSnapshotRequested) return;
      this.trailingFullSnapshotRequested = false;
    }
    await this.loadSnapshot().catch(() => undefined);
  }

  setDocumentHidden(hidden: boolean): void {
    this.documentHidden = hidden;
    this.syncScheduler.setHidden(hidden);
    // The resume reconcile must never join a snapshot from before suspension.
    if (hidden) {
      if (this.trailingFullSnapshotRequested) this.syncScheduler.schedule();
      this.invalidateFullSnapshot();
    }
  }

  private invalidateFullSnapshot(): void {
    this.trailingFullSnapshotRequested = false;
    this.snapshotController?.abort();
    this.snapshotController = null;
    this.inFlightFullSnapshot = null;
  }

  clearPendingSyncReload(): void {
    this.syncScheduler.cancelPending();
  }

  resetSyncState(): void {
    this.documentHidden = false;
    this.syncScheduler.reset();
    this.invalidateFullSnapshot();
  }

  private workerState(): WorkspaceWorkerState {
    return {
      getBots: () => this.bots, setBots: (next) => { this.bots = next; },
      getRetiredByParent: () => this.retiredByParentUid, setRetiredByParent: (next) => { this.retiredByParentUid = next; },
      getRetiredById: () => this.retiredById, setRetiredById: (next) => { this.retiredById = next; },
      dirtyParents: this.retiredDirtyParents,
    };
  }

  private pushCtx(): WorkspacePushContext {
    return {
      getProjects: () => this.projects, setProjects: (next) => { this.projects = next; },
      getBots: () => this.bots, setBots: (next) => { this.bots = next; },
      getRoles: () => this.roles, setRoles: (next) => { this.roles = next; },
      scheduleSyncReload: () => this.scheduleSyncReload(),
      onWorkerRetired: (bot) => recordRetiredWorkerInState(this.workerState(), bot),
      onWorkerWoken: (bot) => clearRetiredWorkerInState(this.workerState(), bot.id, bot.parentBotUid),
    };
  }

  init(): void {
    if (!this.unsubProj) {
      this.unsubProj = pushRouter.onTopic(TOPICS.TOPIC_PROJ, (payload) => {
        applyProjectPushEvent(payload, this.pushCtx());
      });
    }
    if (!this.unsubBot) {
      this.unsubBot = pushRouter.onTopic(TOPICS.TOPIC_BOT, (payload) => {
        applyBotPushEvent(payload, this.pushCtx());
      });
    }
    if (!this.unsubTurnStream) {
      this.unsubTurnStream = pushRouter.onTopic(TOPICS.TOPIC_TURN_STREAM, (payload) => {
        applyTurnStreamCompletedPush(payload, this.pushCtx());
      });
    }
  }

  getProject(projId: number): ProjectItem | undefined {
    return this.projects.find((p) => p.id === projId);
  }

  get activeProject(): ProjectItem | undefined {
    return (
      (routerStore.projId > 0 ? this.getProject(routerStore.projId) : undefined) ??
      this.projects.find((p) => !p.archived) ??
      this.projects[0]
    );
  }

  getBot(botId: number): BotItem | undefined {
    return this.bots.find((b) => b.id === botId);
  }

  getBotOrRetired(botId: number): BotItem | undefined {
    return this.getBot(botId) ?? this.retiredById[botId];
  }

  botsByProject(projId: number, includeHidden = false): BotItem[] {
    return this.bots
      .filter((b) => b.projId === projId && !isRetiredWorker(b) && (includeHidden || !b.hidden))
      .sort((a, b) => Number(b.pinned) - Number(a.pinned) || a.sortOrder - b.sortOrder || a.id - b.id);
  }

  groupsByProject(projId: number): BotGroup[] {
    return this.groups
      .filter((g) => g.projId === projId)
      .sort((a, b) => a.sortOrder - b.sortOrder || a.id - b.id);
  }

  getRole(roleId: number | null | undefined): BotRole | undefined {
    if (!roleId) return undefined;
    return this.roles.find((r) => r.id === roleId);
  }

  rolesByProject(projId: number): BotRole[] {
    return this.roles.filter((r) => r.projId === projId);
  }

  async loadRoles(projId: number): Promise<BotRole[]> {
    const res = await rpcClient.call<Record<string, unknown>>('chat.role.list', { proj_id: projId });
    const rawList = Array.isArray(res) ? res : Array.isArray(res?.roles) ? res.roles : Array.isArray(res?.items) ? res.items : [];
    const loaded = (rawList as Record<string, unknown>[]).map(normalizeRole);
    const others = this.roles.filter((r) => r.projId !== projId);
    this.roles = [...others, ...loaded];
    return loaded;
  }

  async upsertRole(input: { id?: number; projId: number; name: string; rolePrompt: string }): Promise<BotRole> {
    const res = await rpcClient.call<Record<string, unknown>>('chat.role.upsert', {
      ...(input.id ? { id: input.id } : {}),
      proj_id: input.projId,
      name: input.name.trim() || '自定义角色',
      role_prompt: input.rolePrompt,
    });
    const role = normalizeRole({
      ...res,
      id: res.id ?? input.id ?? 0,
      proj_id: res.proj_id ?? input.projId,
      name: res.name ?? (input.name.trim() || '自定义角色'),
      role_prompt: res.role_prompt ?? input.rolePrompt,
    });
    const idx = this.roles.findIndex((r) => r.id === role.id);
    if (idx >= 0) this.roles[idx] = role;
    else this.roles = [...this.roles, role];
    return role;
  }

  private upsertProjectLocal(proj: ProjectItem): void {
    this.projects = upsertProjectInList(this.projects, proj);
  }

  applySnapshot(snap: Record<string, unknown>, scopedProjId?: number): void {
    observeHostServerClock(snap.server_now_ms ?? snap.serverNowMs);
    const prevBootId = this.bootId;
    const next = mergeWorkspaceSnapshot(
      {
        projects: this.projects,
        groups: this.groups,
        roles: this.roles,
        bots: this.bots,
        bootId: this.bootId,
        lastPushSeq: this.lastPushSeq,
      },
      snap,
      scopedProjId,
    );
    this.projects = next.projects;
    this.groups = next.groups;
    this.roles = next.roles;
    this.bots = next.bots;
    this.bootId = next.bootId;
    this.lastPushSeq = next.lastPushSeq;

    const bootChanged = Boolean(prevBootId && next.bootId && prevBootId !== next.bootId);
    // BF-630 + RC5b: Apply presences BEFORE active_streams so a Follower's stale IDLE presence
    // never wipes out a freshly hydrated active stream; on core boot_id change ALWAYS reset
    // presenceStore even when snap.presences is [] (push_presence_list_all is in-memory only).
    if (bootChanged || (Array.isArray(snap.presences) && snap.presences.length > 0)) {
      const presences = Array.isArray(snap.presences)
        ? (snap.presences as Record<string, unknown>[])
        : [];
      presenceStore.applySnapshotPresence(presences, { bootReset: bootChanged });
    }
    if (Array.isArray(snap.active_streams) && snap.active_streams.length > 0) {
      streamStore.hydrateResumeSnapshot(snap.active_streams as Record<string, unknown>[]);
    }
  }

  async loadSnapshot(projId?: number): Promise<void> {
    if (projId === undefined) {
      if (this.inFlightFullSnapshot) return this.inFlightFullSnapshot;
      const controller = new AbortController();
      this.snapshotController = controller;
      const { signal } = controller;
      const p = (async () => {
        const res = await rpcClient.call<Record<string, unknown>>('chat.snapshot', {}, { signal });
        // The native HTTP bridge may finish even after cancellation.
        if (!signal.aborted) this.applySnapshot(res, undefined);
      })();
      this.inFlightFullSnapshot = p;
      try {
        await p;
      } finally {
        if (this.inFlightFullSnapshot === p) {
          this.inFlightFullSnapshot = null;
          this.snapshotController = null;
        }
      }
      return;
    }
    const res = await rpcClient.call<Record<string, unknown>>('chat.snapshot', { proj_id: projId });
    this.applySnapshot(res, projId);
  }

  async createProject(input: { name: string; description: string; workspacePath: string; stage?: string }): Promise<ProjectItem> {
    const trimmed = input.name.trim();
    if (!trimmed) throw new Error('项目名称不能为空');
    const res = await rpcClient.call<Record<string, unknown>>('chat.proj.create', {
      name: trimmed,
      desc: input.description,
      work_dir: input.workspacePath,
      ...(input.stage !== undefined ? { stage: input.stage } : {}),
    });
    const created = normalizeProject({
      ...res,
      name: res.name ?? trimmed,
      desc: res.desc ?? input.description,
      stage: res.stage ?? input.stage ?? '',
      work_dir: res.work_dir ?? res.local_work_dir ?? input.workspacePath,
    });
    this.upsertProjectLocal(created);

    if (created.id > 0 && created.managerBotId && created.managerBotId > 0) {
      const dmConvId = Number(res.dm_conv_id ?? 0) || undefined;
      let synced = false;
      try {
        const botRes = await rpcClient.call<{ items?: Record<string, unknown>[]; bots?: Record<string, unknown>[] }>('chat.bot.list', {
          proj_id: created.id,
          include_hidden: true,
        });
        const rawList = Array.isArray(botRes?.items) ? botRes.items : Array.isArray(botRes?.bots) ? botRes.bots : [];
        if (rawList.length > 0) {
          const existingPerm = new Map(this.bots.map((b) => [b.id, b.permMode]));
          const nextProjBots = rawList.map((raw) => {
            const norm = normalizeBot(raw, existingPerm.get(Number(raw.id ?? raw.bot_id ?? 0)));
            return norm.id === created.managerBotId ? { ...norm, isManager: true, orgRole: 'worker' as BotOrgRole } : norm;
          });
          this.bots = [...this.bots.filter((b) => b.projId !== created.id), ...nextProjBots];
          synced = nextProjBots.some((b) => b.id === created.managerBotId);
        }
      } catch {
        // Fallback below ensures Tier-1 Bot is visible even if bot.list fails transiently.
      }
      if (!synced && !this.bots.some((b) => b.id === created.managerBotId)) {
        this.bots = [...this.bots, buildFallbackManagerBot(created.id, created.managerBotId, dmConvId)];
      }
    } else if (created.id > 0 && 'manager_bot_id' in res && Number(res.manager_bot_id ?? 0) === 0) {
      try {
        const mgr = await this.createBot({
          projId: created.id, name: '一级项目管理', role: '一级项目管理',
          vendor: 'claude', model: '', permMode: 'default',
        });
        if (mgr.id > 0) {
          await rpcClient.call('chat.proj.update', { id: created.id, manager_bot_id: mgr.id });
          const nextProj: ProjectItem = { ...created, managerBotId: mgr.id };
          this.upsertProjectLocal(nextProj);
          const bIdx = this.bots.findIndex((b) => b.id === mgr.id);
          if (bIdx >= 0) this.bots[bIdx] = { ...this.bots[bIdx], isManager: true, orgRole: 'worker' };
          return nextProj;
        }
      } catch {
        // Non-fatal: keep created project even if manager provisioning fails.
      }
    }
    return created;
  }

  async updateProject(projId: number, patch: ProjectUpdatePatch): Promise<ProjectItem | undefined> {
    const cur = this.getProject(projId);
    if (!cur) return undefined;
    const { params, updated } = buildProjectUpdatePayload(cur, projId, patch);
    await rpcClient.call('chat.proj.update', params);
    if (patch.sortOrder !== undefined) {
      this.upsertProjectLocal(updated);
    } else {
      const idx = this.projects.findIndex((p) => p.id === projId);
      if (idx >= 0) this.projects[idx] = updated;
    }
    return updated;
  }

  async reorderProjects(orderedIds: number[]): Promise<void> {
    const { nextOrder, changed } = computeSortOrderDiff(orderedIds, (id) => this.getProject(id));
    if (changed.length === 0) return;
    const prevProjects = this.projects.map((p) => ({ ...p }));
    this.projects = this.projects
      .map((p) => (nextOrder.has(p.id) ? { ...p, sortOrder: nextOrder.get(p.id)! } : p))
      .sort(compareProjectOrder);
    try {
      await Promise.all(
        changed.map(({ id, sortOrder }) =>
          rpcClient.call('chat.proj.update', { id, sort_order: sortOrder }),
        ),
      );
    } catch (err) {
      this.projects = prevProjects;
      void this.loadSnapshot().catch(() => {});
      throw err;
    }
  }

  async updateProjectStages(projId: number, stages: ProjectStage[]): Promise<void> {
    await this.updateProject(projId, { stages });
  }

  async copyProjectTeam(input: { srcProjId: number; name: string; workDir: string; copyMemory?: boolean }): Promise<ProjectItem> {
    const res = await rpcClient.call<Record<string, unknown>>('chat.proj.copy_team', {
      src_id: input.srcProjId,
      name: input.name.trim(),
      work_dir: input.workDir.trim(),
      copy_memory: Boolean(input.copyMemory),
    });
    const created = normalizeProject({
      ...res,
      name: res.name ?? input.name.trim(),
      work_dir: res.work_dir ?? input.workDir.trim(),
    });
    if (created.id > 0) this.upsertProjectLocal(created);
    return created;
  }

  async deepCopyProject(input: { srcProjId: number; name: string; workDir: string; copyMemory?: boolean }): Promise<ProjectItem> {
    const res = await rpcClient.call<Record<string, unknown>>('chat.proj.deep_copy', {
      src_id: input.srcProjId,
      name: input.name.trim(),
      work_dir: input.workDir.trim(),
      copy_memory: input.copyMemory ?? true,
    });
    const created = normalizeProject({
      ...res,
      name: res.name ?? input.name.trim(),
      work_dir: res.work_dir ?? input.workDir.trim(),
    });
    if (created.id > 0) this.upsertProjectLocal(created);
    return created;
  }

  async archiveProject(projId: number, archived: boolean): Promise<void> {
    await rpcClient.call('chat.proj.archive', { id: projId, archived });
    const idx = this.projects.findIndex((p) => p.id === projId);
    if (idx >= 0) this.projects[idx] = { ...this.projects[idx], archived };
    if (archived) void hostBridge.browserViewDestroy(projId).catch(() => undefined);
  }

  async deleteProject(projId: number): Promise<void> {
    await rpcClient.call('chat.proj.delete', { id: projId, force: false });
    this.projects = this.projects.filter((p) => p.id !== projId);
    void hostBridge.browserViewDestroy(projId).catch(() => undefined);
  }

  async upsertGroup(input: { id?: number; projId: number; name: string }): Promise<BotGroup> {
    const trimmed = input.name.trim();
    if (!trimmed) throw new Error('分组名称不能为空');
    const res = await rpcClient.call<Record<string, unknown>>('chat.group.upsert', {
      id: input.id ?? 0,
      proj_id: input.projId,
      name: trimmed,
    });
    const next = normalizeGroup({
      ...res,
      id: res.id ?? input.id ?? Date.now(),
      proj_id: res.proj_id ?? input.projId,
      name: res.name ?? trimmed,
    });
    const idx = this.groups.findIndex((g) => g.id === next.id);
    if (idx >= 0) this.groups[idx] = { ...this.groups[idx], ...next };
    else this.groups = [...this.groups, next];
    return next;
  }

  async deleteGroup(groupId: number): Promise<void> {
    await rpcClient.call('chat.group.delete', { id: groupId });
    this.groups = this.groups.filter((g) => g.id !== groupId);
    this.bots = this.bots.map((b) => (b.groupId === groupId ? { ...b, groupId: null } : b));
  }

  async createBot(input: CreateBotInput): Promise<BotItem> {
    const res = await rpcClient.call<Record<string, unknown>>('chat.bot.create', buildCreateBotParams(input));
    const { created, resolvedRoleId } = buildCreatedBotItem(res, input);
    if (created.id > 0 && input.extraDirs && input.extraDirs.length > 0) {
      await this.setBotExtraDirs(created.id, input.extraDirs);
    }
    const existingIdx = this.bots.findIndex((b) => b.id === created.id);
    if (existingIdx >= 0) {
      const prev = this.bots[existingIdx]!;
      this.bots[existingIdx] = { ...prev, ...created, roleId: created.roleId ?? prev.roleId ?? null };
    } else {
      this.bots = [...this.bots, created];
    }
    if (resolvedRoleId && resolvedRoleId > 0 && !this.getRole(resolvedRoleId) && input.forkFromBotId) {
      await this.loadRoles(created.projId).catch(() => undefined);
    }
    return created;
  }

  async updateBot(botId: number, patch: Partial<BotItem>): Promise<void> {
    const cur = this.getBot(botId);
    if (!cur) return;
    const isDirector = isProjectDirectorBot(this.getProject(cur.projId), cur) || cur.isManager;
    if (isDirector && patch.hidden === true) throw new Error('一级项目管理禁止隐藏');
    if (patch.orgRole === 'foreman' && (isDirector || cur.ephemeral)) {
      throw new Error('一级项目管理或临时分身不可设为二级管理');
    }
    await rpcClient.call('chat.bot.update', buildUpdateBotParams(botId, patch));
    const idx = this.bots.findIndex((b) => b.id === botId);
    if (idx >= 0) {
      let nextBot: BotItem = { ...this.bots[idx], ...patch };
      if (patch.parentBotUid !== undefined) {
        const nextParentUid = patch.parentBotUid.trim();
        const parentMatch = nextParentUid
          ? this.bots.find((b) => b.projId === cur.projId && b.botUid?.trim() === nextParentUid)
          : undefined;
        nextBot = { ...nextBot, parentBotUid: nextParentUid, parentBotId: parentMatch?.id ?? null };
      }
      this.bots[idx] = nextBot;
    }
  }

  setBotOrgRole(botId: number, orgRole: BotOrgRole): Promise<void> {
    const cur = this.getBot(botId);
    return setBotOrgRoleRpc(this.bots, cur ? this.getProject(cur.projId) : undefined, botId, orgRole, (next) => { this.bots = next; });
  }

  switchBotSession(botId: number, opts: SwitchBotSessionOpts): Promise<SwitchBotSessionResult> {
    return switchBotSessionRpc(this.getBot(botId), botId, opts);
  }

  async reorderBots(orderedIds: number[]): Promise<void> {
    const { nextOrder, changed } = computeSortOrderDiff(orderedIds, (id) => this.getBot(id));
    if (changed.length === 0) return;
    const prevBots = this.bots.map((b) => ({ ...b }));
    this.bots = this.bots.map((b) =>
      nextOrder.has(b.id) ? { ...b, sortOrder: nextOrder.get(b.id)! } : b,
    );
    try {
      await Promise.all(
        changed.map(({ id, sortOrder }) =>
          rpcClient.call('chat.bot.update', buildUpdateBotParams(id, { sortOrder })),
        ),
      );
    } catch (err) {
      this.bots = prevBots;
      void this.loadSnapshot().catch(() => {});
      throw err;
    }
  }

  async setBotExtraDirs(botId: number, dirs: string[]): Promise<void> {
    const bounded = dirs.slice(0, 8);
    await rpcClient.call('chat.bot.extra_dirs.set', { bot_id: botId, dirs: bounded });
    const idx = this.bots.findIndex((b) => b.id === botId);
    if (idx >= 0) this.bots[idx] = { ...this.bots[idx], extraDirs: bounded };
  }

  async deleteBot(botId: number): Promise<void> {
    const cur = this.getBot(botId);
    if (cur && (isProjectDirectorBot(this.getProject(cur.projId), cur) || cur.isManager)) {
      throw new Error('一级项目管理禁止删除');
    }
    await rpcClient.call('chat.bot.delete', { id: botId, bot_id: botId });
    this.bots = this.bots.filter((b) => b.id !== botId);
  }

  spawnWorker(parentBot: BotItem, opts?: SpawnWorkerOpts): Promise<BotItem> { return spawnWorkerRpc(this.workerState(), parentBot, opts); }
  retireWorker(botId: number, reason?: string): Promise<void> { return retireWorkerRpc(this.workerState(), botId, reason); }
  wakeWorker(botId: number): Promise<BotItem> { return wakeWorkerRpc(this.workerState(), botId); }
  listRetiredWorkers(parentBotUid: string, projId: number, force = false, parentBotId?: number): Promise<BotItem[]> {
    return listRetiredWorkersRpc(this.workerState(), parentBotUid, projId, force, parentBotId);
  }

  async loadRemoteWorkspace(deviceId: string, projId: number, projUid?: string): Promise<string> {
    const resolvedUid = projUid ?? this.getProject(projId)?.projUid ?? String(projId);
    const res = await rpcClient.call<{ local_work_dir?: string; path?: string }>('dev.workspace.get', { proj_uid: resolvedUid, device_id: deviceId });
    const path = String(res.local_work_dir ?? res.path ?? '');
    const idx = this.remoteWorkspaces.findIndex((w) => w.deviceId === deviceId && w.projId === projId);
    const entry: RemoteWorkspaceEntry = { deviceId, projId, projUid: resolvedUid, path };
    if (idx >= 0) this.remoteWorkspaces[idx] = entry;
    else this.remoteWorkspaces = [...this.remoteWorkspaces, entry];
    return path;
  }

  async setRemoteWorkspace(deviceId: string, projId: number, localWorkDir: string, projUid?: string): Promise<void> {
    const resolvedUid = projUid ?? this.getProject(projId)?.projUid ?? String(projId);
    await rpcClient.call('dev.workspace.set', { proj_uid: resolvedUid, device_id: deviceId, local_work_dir: localWorkDir });
    const idx = this.remoteWorkspaces.findIndex((w) => w.deviceId === deviceId && w.projId === projId);
    const entry: RemoteWorkspaceEntry = { deviceId, projId, projUid: resolvedUid, path: localWorkDir };
    if (idx >= 0) this.remoteWorkspaces[idx] = entry;
    else this.remoteWorkspaces = [...this.remoteWorkspaces, entry];
  }

  updateBotExecBindingLocal(botId: number, execDeviceId: string, bindEpoch: number): void {
    const idx = this.bots.findIndex((b) => b.id === botId);
    if (idx >= 0) this.bots[idx] = { ...this.bots[idx], execDeviceId, bindEpoch };
  }
}

export const workspaceStore = new WorkspaceStore();

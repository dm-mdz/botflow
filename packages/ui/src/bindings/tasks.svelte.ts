import { pushRouter, TOPICS } from '../rpc/push_router';
import { botTaskPlanStore } from './bot_task_plan_cache.svelte';
import { routerStore } from './router.svelte';
import { SyncRefreshScheduler } from './sync_refresh_coordinator';
import { workspaceStore } from './workspace.svelte';
import {
  isSamePauseScopeType, mergeItemsByProjId, mergeTasksPreservingLoadedDone, normalizePauseScopeType,
  type DecisionSettledListener, type DecisionSettledRef, type TaskDecision, type TaskItem,
  type TaskPauseScope, type TaskPauseScopeType, type TaskSchedule,
} from './tasks_normalizers';
import {
  applyLocalDecisionAnswer, dispatchTaskPushPayload, mergePausedScopesForProjectList,
  upsertHydratedTaskInList, upsertPausedScopeInList,
} from './tasks_state_helpers';
import {
  acceptTaskRpc, answerDecisionRpc, createDecisionRpc, createParallelBatchRpc, createTaskRpc,
  deleteScheduleRpc, fetchProjectDecisionListRpc, fetchProjectTaskListRpc, fetchProjectTasksBundleRpc,
  fetchTaskDetailRpc, formatLeadDuration, formatThroughputRate, mergeLoadMoreDonePage, parseUtilizationByProjSnapshot, pauseScopeRpc,
  rejectTaskRpc, resumeScopeRpc, runBoundedProjPool, setTaskUtilizationWhitelistRpc, submitTaskRpc,
  updateTaskRpc, upsertScheduleRpc,
  type CreateTaskRpcInput, type TaskBoardThroughput, type TaskBoardUtilization, type TaskProjectSummary,
  type TaskThroughputWindow, type TaskUtilizationWhitelistSetResult,
} from './tasks_rpc_ops';

export * from './tasks_normalizers';
export { formatLeadDuration, formatThroughputRate };
export type { TaskBoardThroughput, TaskBoardUtilization, TaskProjectSummary, TaskThroughputWindow, TaskUtilizationWhitelistSetResult };

const isDocHidden = (): boolean => typeof document !== 'undefined' && document.hidden === true;
const readPushEvent = (p: Record<string, unknown>): string => String(p.event ?? p.kind ?? p.action ?? p.type ?? '').trim().toLowerCase();
const readPushProjId = (p: Record<string, unknown>): number => Number(p.proj_id ?? p.projId ?? 0);

function upsertDecisionInList(list: readonly TaskDecision[], item: TaskDecision): TaskDecision[] {
  const idx = list.findIndex((d) => (item.id > 0 && d.id === item.id) || (Boolean(item.decisionUid) && d.decisionUid === item.decisionUid));
  return idx >= 0 ? list.map((d, i) => (i === idx ? { ...d, ...item } : d)) : [...list, item];
}
const dedupeDecisions = (list: readonly TaskDecision[]): TaskDecision[] => list.reduce<TaskDecision[]>(upsertDecisionInList, []);

class TasksStore {
  tasks = $state<TaskItem[]>([]);
  pausedScopes = $state<TaskPauseScope[]>([]);
  decisions = $state<TaskDecision[]>([]);
  schedules = $state<TaskSchedule[]>([]);
  summaryByProj = $state<Record<number, TaskProjectSummary>>({});
  utilizationByProj = $state<Record<number, TaskBoardUtilization>>({});
  loadingMoreDoneByProj = $state<Record<number, boolean>>({});
  taskMutationRevByProj = $state<Record<number, number>>({});
  private unsub: (() => void) | null = null;
  private decisionSettledListeners = new Set<DecisionSettledListener>();
  private refreshAllGen = 0;
  private refreshDecisionsGen = 0;
  private documentHidden = false;
  private pendingTaskPushes: Record<string, unknown>[] = [];
  private pushRafId: number | null = null;
  private lastPushFlushAt = 0;
  private refreshSchedByProj = new Map<number, SyncRefreshScheduler>();
  private inFlightRefreshByProj = new Map<number, Promise<void>>();
  private dirtyTaskProjIds = new Set<number>();
  private pendingDecisionProjIds = new Set<number>();
  private compactTaskIds = new Set<number>();
  private decisionsScheduler = new SyncRefreshScheduler({
    initialDebounceMs: 800, minCooldownMs: 4000, isHidden: () => this.documentHidden || isDocHidden(),
    run: async () => {
      const ids = Array.from(this.pendingDecisionProjIds);
      this.pendingDecisionProjIds.clear();
      if (ids.length > 0) await this.refreshDecisions(ids);
    },
  });

  onDecisionSettled(listener: DecisionSettledListener): () => void {
    this.decisionSettledListeners.add(listener);
    return () => { this.decisionSettledListeners.delete(listener); };
  }
  private emitDecisionSettled(ref: DecisionSettledRef): void {
    for (const listener of this.decisionSettledListeners) listener(ref);
  }

  private resolvePauseProjId(scopeType: TaskPauseScopeType, scopeId: number | string, explicitProjId?: number): number {
    if (typeof explicitProjId === 'number' && explicitProjId > 0) return explicitProjId;
    const normType = normalizePauseScopeType(scopeType), numId = Number(scopeId);
    if (normType === 'project') {
      if (Number.isFinite(numId) && numId > 0) return numId;
      const byUid = workspaceStore.projects.find((p) => p.projUid === String(scopeId));
      if (byUid?.id) return byUid.id;
    } else if (normType === 'bot' && Number.isFinite(numId) && numId > 0) {
      const botProj = workspaceStore.getBot(numId)?.projId;
      if (botProj && botProj > 0) return botProj;
    } else if (normType === 'task' && Number.isFinite(numId) && numId > 0) {
      const taskProj = this.tasks.find((t) => t.id === numId)?.projId;
      if (taskProj && taskProj > 0) return taskProj;
    }
    return routerStore.projId > 0 ? routerStore.projId : (workspaceStore.activeProject?.id ?? 0);
  }

  private upsertPausedScopeLocal(entry: TaskPauseScope): void { this.pausedScopes = upsertPausedScopeInList(this.pausedScopes, entry); }

  private matchesScope(scope: TaskPauseScope, normType: TaskPauseScopeType, scopeId: number | string): boolean {
    const idStr = String(scopeId);
    const projUid = normType === 'project' && Number.isFinite(Number(scopeId)) ? workspaceStore.getProject(Number(scopeId))?.projUid : undefined;
    return isSamePauseScopeType(scope.scopeType, normType)
      && (String(scope.scopeId) === idStr || (projUid !== undefined && String(scope.scopeId) === projUid) || (normType === 'project' && scope.projId != null && String(scope.projId) === idStr));
  }

  private isTasksPaneActive(): boolean { return routerStore.isTaskSurfaceVisible(); }

  private getOrCreateProjectScheduler(projId: number): SyncRefreshScheduler {
    let sched = this.refreshSchedByProj.get(projId);
    if (!sched) {
      sched = new SyncRefreshScheduler({
        initialDebounceMs: 800, minCooldownMs: 4000,
        isHidden: () => this.documentHidden || isDocHidden(),
        run: () => this.refresh(projId).catch(() => undefined),
      });
      if (this.documentHidden) sched.setHidden(true);
      this.refreshSchedByProj.set(projId, sched);
    }
    return sched;
  }

  markProjectDirty(projId: number): void { if (projId > 0) this.dirtyTaskProjIds.add(projId); }
  isProjectDirty(projId: number): boolean { return this.dirtyTaskProjIds.has(projId); }
  flushDirtyProjectIfNeeded(projId: number): void {
    if (projId > 0 && this.dirtyTaskProjIds.has(projId)) {
      this.dirtyTaskProjIds.delete(projId);
      void this.refresh(projId).catch(() => undefined);
    }
  }
  private scheduleProjectRefresh(projId: number): void {
    if (projId <= 0) return;
    if (!this.isTasksPaneActive()) return this.markProjectDirty(projId);
    this.getOrCreateProjectScheduler(projId).schedule();
  }
  private scheduleDecisionsRefresh(projIds: readonly number[]): void {
    const valid = projIds.filter((id) => id > 0);
    for (const id of valid) this.pendingDecisionProjIds.add(id);
    if (valid.length > 0) this.decisionsScheduler.schedule();
  }
  clearPendingSyncReload(refreshedProjId?: number): void {
    this.decisionsScheduler.cancelPending();
    this.pendingDecisionProjIds.clear();
    if (refreshedProjId && refreshedProjId > 0) this.refreshSchedByProj.get(refreshedProjId)?.cancelPending();
  }
  setDocumentHidden(hidden: boolean): void {
    this.documentHidden = hidden;
    this.decisionsScheduler.setHidden(hidden);
    for (const sched of this.refreshSchedByProj.values()) sched.setHidden(hidden);
    if (hidden) this.cancelPushRaf();
    else if (this.pendingTaskPushes.length > 0) this.flushPendingTaskPushes();
  }
  pruneDeletedProjects(activeProjIds: ReadonlySet<number>): void {
    for (const [pid, sched] of this.refreshSchedByProj.entries()) {
      if (!activeProjIds.has(pid)) {
        sched.dispose();
        this.refreshSchedByProj.delete(pid);
        this.dirtyTaskProjIds.delete(pid);
      }
    }
  }

  getProjectSummary(projId: number): TaskProjectSummary | undefined { return this.summaryByProj[projId]; }
  getTaskMutationRev(projId: number): number { return projId > 0 ? (this.taskMutationRevByProj[projId] ?? 0) : 0; }
  private bumpTaskMutationRev(projId: number): void {
    if (projId > 0) this.taskMutationRevByProj = { ...this.taskMutationRevByProj, [projId]: (this.taskMutationRevByProj[projId] ?? 0) + 1 };
  }
  hasMoreDone(projId: number): boolean { return Boolean(this.summaryByProj[projId]?.hasMoreDone); }
  isLoadingMoreDone(projId: number): boolean { return Boolean(this.loadingMoreDoneByProj[projId]); }
  isCompactTask(taskId: number): boolean { return this.compactTaskIds.has(taskId); }

  private setProjectSummary(projId: number, summary: TaskProjectSummary | undefined): void {
    if (summary) {
      this.summaryByProj = { ...this.summaryByProj, [projId]: summary };
    } else if (projId in this.summaryByProj) {
      const { [projId]: _drop, ...rest } = this.summaryByProj;
      this.summaryByProj = rest;
    }
  }

  private setProjectUtilization(projId: number, util: TaskBoardUtilization | undefined): void {
    if (projId > 0 && util) this.utilizationByProj = { ...this.utilizationByProj, [projId]: util };
  }

  ingestUtilizationSnapshot(snap: Record<string, unknown> | null | undefined): void {
    const parsed = parseUtilizationByProjSnapshot(snap);
    if (Object.keys(parsed).length > 0) this.utilizationByProj = { ...this.utilizationByProj, ...parsed };
  }

  async saveUtilizationWhitelist(
    projId: number, excludedRoles: readonly string[], excludedBotIds: readonly number[],
  ): Promise<TaskUtilizationWhitelistSetResult> {
    const expectedUpdatedAtMs = this.utilizationByProj[projId]?.updated_at_ms;
    const res = await setTaskUtilizationWhitelistRpc({ projId, excludedRoles, excludedBotIds, expectedUpdatedAtMs });
    if (res.ok && res.utilization) this.setProjectUtilization(projId, res.utilization);
    else if (res.conflict) await this.refresh(projId, { force: true, skipDecisions: true }).catch(() => undefined);
    return res;
  }

  resetForHostSwitch(): void {
    this.cancelPushRaf();
    this.pendingTaskPushes = [];
    this.lastPushFlushAt = 0;
    this.refreshAllGen += 1; this.refreshDecisionsGen += 1;
    for (const sched of this.refreshSchedByProj.values()) sched.dispose();
    this.refreshSchedByProj.clear(); this.decisionsScheduler.reset();
    this.inFlightRefreshByProj.clear(); this.pendingDecisionProjIds.clear();
    this.dirtyTaskProjIds.clear(); this.compactTaskIds.clear();
    this.documentHidden = false; this.summaryByProj = {}; this.utilizationByProj = {};
    this.loadingMoreDoneByProj = {}; this.taskMutationRevByProj = {};
    botTaskPlanStore.reset();
    this.tasks = []; this.pausedScopes = []; this.decisions = []; this.schedules = [];
  }

  private cancelPushRaf(): void {
    if (this.pushRafId !== null && typeof cancelAnimationFrame === 'function') cancelAnimationFrame(this.pushRafId);
    this.pushRafId = null;
  }
  private queueTaskPush(payload: Record<string, unknown>): void {
    const ev = readPushEvent(payload);
    const pid = readPushProjId(payload);
    if (ev === 'utilization_updated' && pid > 0) {
      const idx = this.pendingTaskPushes.findIndex((item) => readPushEvent(item) === 'utilization_updated' && readPushProjId(item) === pid);
      if (idx >= 0) {
        this.pendingTaskPushes[idx] = payload;
        return;
      }
    }
    if ((ev === 'sync' || ev === 'task_sync' || ev === 'sync_applied') && !Array.isArray(payload.tasks) && !Array.isArray(payload.paused_scopes)) {
      if (this.pendingTaskPushes.some((item) => readPushEvent(item) === ev && readPushProjId(item) === pid && !Array.isArray(item.tasks) && !Array.isArray(item.paused_scopes))) return;
    }
    this.pendingTaskPushes.push(payload);
  }
  private applyTaskPushBatch(batch: readonly Record<string, unknown>[]): void {
    let nextTasks: TaskItem[] | null = null;
    let nextPaused: TaskPauseScope[] | null = null;
    let nextSchedules: TaskSchedule[] | null = null;
    let nextDecisions: TaskDecision[] | null = null;
    const utilPatch: Record<number, TaskBoardUtilization> = {};
    let hasUtilPatch = false;
    const revPatch: Record<number, number> = {};
    let hasRevPatch = false;
    const host = {
      getActiveProjId: () => routerStore.projId,
      isTaskSurfaceActive: () => this.isTasksPaneActive(),
      getAllProjIds: () => workspaceStore.projects.map((p) => p.id).filter((id) => id > 0),
      setTasks: (next: TaskItem[]) => { nextTasks = next; },
      setPausedScopes: (next: TaskPauseScope[]) => { nextPaused = next; },
      upsertPausedScope: (entry: TaskPauseScope) => { nextPaused = upsertPausedScopeInList(nextPaused ?? this.pausedScopes, entry); },
      getSchedules: () => nextSchedules ?? this.schedules,
      setSchedules: (next: TaskSchedule[]) => { nextSchedules = next; },
      getDecisions: () => nextDecisions ?? this.decisions,
      setDecisions: (next: TaskDecision[]) => { nextDecisions = dedupeDecisions(next); },
      emitDecisionSettled: (ref: DecisionSettledRef) => this.emitDecisionSettled(ref),
      bumpTaskMutationRev: (pid: number) => {
        if (pid <= 0) return;
        hasRevPatch = true;
        revPatch[pid] = (revPatch[pid] ?? this.taskMutationRevByProj[pid] ?? 0) + 1;
      },
      setUtilization: (pid: number, util: TaskBoardUtilization) => {
        if (pid <= 0) return;
        hasUtilPatch = true;
        utilPatch[pid] = util;
      },
      scheduleProjectRefresh: (pid: number) => this.scheduleProjectRefresh(pid),
      scheduleDecisionsRefresh: (ids: readonly number[]) => this.scheduleDecisionsRefresh(ids),
    };
    for (const payload of batch) dispatchTaskPushPayload(payload, host);
    if (nextTasks !== null) this.tasks = nextTasks;
    if (nextPaused !== null) this.pausedScopes = nextPaused;
    if (nextSchedules !== null) this.schedules = nextSchedules;
    if (nextDecisions !== null) this.decisions = nextDecisions;
    if (hasUtilPatch) this.utilizationByProj = { ...this.utilizationByProj, ...utilPatch };
    if (hasRevPatch) this.taskMutationRevByProj = { ...this.taskMutationRevByProj, ...revPatch };
  }
  flushPendingTaskPushes(): void {
    this.cancelPushRaf();
    if (this.documentHidden || this.pendingTaskPushes.length === 0) return;
    const batch = this.pendingTaskPushes;
    this.pendingTaskPushes = [];
    this.applyTaskPushBatch(batch);
    this.lastPushFlushAt = Date.now();
  }
  enqueueTaskPush(payload: Record<string, unknown>): void {
    if (this.documentHidden) {
      this.queueTaskPush(payload);
      return;
    }
    const now = Date.now();
    if (typeof requestAnimationFrame !== 'function' || (this.pushRafId === null && this.pendingTaskPushes.length === 0 && now - this.lastPushFlushAt >= 16)) {
      this.lastPushFlushAt = now;
      this.applyTaskPushBatch([payload]);
      return;
    }
    this.queueTaskPush(payload);
    if (this.pushRafId === null) this.pushRafId = requestAnimationFrame(() => this.flushPendingTaskPushes());
  }
  handleTaskPush(payload: Record<string, unknown>): void { this.applyTaskPushBatch([payload]); }
  init(): void {
    if (this.unsub) return;
    this.unsub = pushRouter.onTopic(TOPICS.TOPIC_TASK, (payload) => { this.enqueueTaskPush(payload); });
  }

  markDecisionAnsweredLocal(ref: DecisionSettledRef & { chosenOption?: string, answerNote?: string }): void {
    const next = applyLocalDecisionAnswer(this.decisions, ref);
    if (next) this.decisions = next;
  }

  isScopePaused(scopeType: TaskPauseScopeType, scopeId: number | string): boolean {
    const normType = normalizePauseScopeType(scopeType);
    return this.pausedScopes.some((s) => s.paused && this.matchesScope(s, normType, scopeId));
  }

  private mergePausedScopesForProject(projId: number, incomingRaw: readonly Record<string, unknown>[] | undefined): void {
    this.pausedScopes = mergePausedScopesForProjectList(
      this.pausedScopes, projId, incomingRaw, (t, id, pid) => this.resolvePauseProjId(t, id, pid),
    );
  }

  async refresh(projId: number, opts?: { force?: boolean; skipDecisions?: boolean }): Promise<void> {
    if (!opts?.force) {
      const existing = this.inFlightRefreshByProj.get(projId);
      if (existing) return existing;
    }
    this.dirtyTaskProjIds.delete(projId);
    const tracked = (async () => {
      const bundle = await fetchProjectTasksBundleRpc(projId, { doneLimit: 20, compact: true, skipDecisions: opts?.skipDecisions });
      const merged = mergeTasksPreservingLoadedDone(this.tasks, projId, bundle.tasks, bundle.compact, this.compactTaskIds, bundle.summary);
      this.tasks = merged.nextTasks;
      this.setProjectSummary(projId, merged.nextSummary);
      if (bundle.utilization) this.setProjectUtilization(projId, bundle.utilization);
      this.mergePausedScopesForProject(projId, bundle.pausedScopes);
      if (bundle.decisions) this.decisions = dedupeDecisions(mergeItemsByProjId(this.decisions, bundle.decisions, projId));
      this.schedules = mergeItemsByProjId(this.schedules, bundle.schedules, projId);
    })();
    this.inFlightRefreshByProj.set(projId, tracked);
    try {
      await tracked;
    } finally {
      if (this.inFlightRefreshByProj.get(projId) === tracked) this.inFlightRefreshByProj.delete(projId);
    }
  }

  async refreshAll(projIds: readonly number[]): Promise<void> {
    const gen = ++this.refreshAllGen;
    await runBoundedProjPool(projIds, 4, () => gen === this.refreshAllGen, async (pid) => {
      this.dirtyTaskProjIds.delete(pid);
      const res = await fetchProjectTaskListRpc(pid, { includeDone: false, compact: true });
      if (gen !== this.refreshAllGen) return;
      const merged = mergeTasksPreservingLoadedDone(this.tasks, pid, res.tasks, res.compact, this.compactTaskIds, res.summary);
      this.tasks = merged.nextTasks;
      this.setProjectSummary(pid, merged.nextSummary);
      if (res.utilization) this.setProjectUtilization(pid, res.utilization);
      this.mergePausedScopesForProject(pid, res.pausedScopes);
    });
  }

  async loadMoreDone(projId: number, limit = 50, opts?: { statusGroup?: 'active' | 'archived', updatedAfterMs?: number }): Promise<number> {
    if (projId <= 0 || this.loadingMoreDoneByProj[projId]) return 0;
    this.loadingMoreDoneByProj = { ...this.loadingMoreDoneByProj, [projId]: true };
    try {
      const existingDoneCount = this.tasks.filter((t) => t.projId === projId && t.status === 'DONE').length;
      const cursorMs = opts?.updatedAfterMs ?? (opts?.statusGroup === 'archived' ? this.summaryByProj[projId]?.archivedCursorMs : undefined);
      const hasCursor = typeof cursorMs === 'number' && cursorMs > 0;
      const res = await fetchProjectTaskListRpc(projId, {
        ...(opts?.statusGroup ? { statusGroup: opts.statusGroup } : { status: 'ACCEPTED' }),
        ...(hasCursor ? { updatedAfterMs: cursorMs } : {}), limit, offset: hasCursor ? 0 : existingDoneCount, compact: true,
      });
      const { nextTasks, addedIds, nextSummary } = mergeLoadMoreDonePage(this.tasks, projId, res, this.summaryByProj[projId]);
      if (addedIds.length > 0) {
        this.tasks = nextTasks;
        if (res.compact) for (const id of addedIds) this.compactTaskIds.add(id);
      }
      this.summaryByProj = { ...this.summaryByProj, [projId]: nextSummary };
      return addedIds.length;
    } finally {
      this.loadingMoreDoneByProj = { ...this.loadingMoreDoneByProj, [projId]: false };
    }
  }

  async hydrateTask(projId: number, taskId: number): Promise<TaskItem> {
    const hydrated = await fetchTaskDetailRpc(projId, taskId);
    if (!hydrated) throw new Error('task detail unavailable');
    this.compactTaskIds.delete(taskId);
    this.compactTaskIds.delete(hydrated.id);
    this.tasks = upsertHydratedTaskInList(this.tasks, hydrated);
    return hydrated;
  }

  async refreshDecisions(projIds: readonly number[]): Promise<void> {
    const gen = ++this.refreshDecisionsGen;
    await runBoundedProjPool(projIds, 4, () => gen === this.refreshDecisionsGen, async (pid) => {
      const decisions = await fetchProjectDecisionListRpc(pid);
      if (gen !== this.refreshDecisionsGen || !decisions) return;
      this.decisions = dedupeDecisions(mergeItemsByProjId(this.decisions, decisions, pid));
    });
  }

  private resolveDefaultBotId(projId: number, preferred?: number | null): number {
    if (preferred && preferred > 0) return preferred;
    const proj = workspaceStore.getProject(projId);
    if (proj?.managerBotId && proj.managerBotId > 0) return proj.managerBotId;
    const bots = workspaceStore.botsByProject(projId, true);
    return bots.length > 0 && bots[0].id > 0 ? bots[0].id : 1;
  }

  async createTask(input: CreateTaskRpcInput): Promise<TaskItem> {
    const created = await createTaskRpc(input, this.resolveDefaultBotId(input.projId, input.assigneeBotId));
    this.tasks = upsertHydratedTaskInList(this.tasks, created);
    this.bumpTaskMutationRev(input.projId);
    return created;
  }

  private patchTaskLocal(taskId: number, patch: Partial<TaskItem>): void {
    const idx = this.tasks.findIndex((t) => t.id === taskId);
    if (idx < 0) return;
    this.tasks[idx] = { ...this.tasks[idx], ...patch };
    this.bumpTaskMutationRev(this.tasks[idx].projId);
  }

  async updateTask(taskId: number, patch: Partial<TaskItem>): Promise<void> {
    await updateTaskRpc(taskId, patch);
    this.patchTaskLocal(taskId, { ...patch, updatedAtMs: Date.now() });
  }
  async submitTask(taskId: number, note = ''): Promise<void> {
    await submitTaskRpc(taskId, note);
    this.patchTaskLocal(taskId, { status: 'REVIEW' });
  }
  async acceptTask(taskId: number): Promise<void> {
    await acceptTaskRpc(taskId);
    this.patchTaskLocal(taskId, { status: 'DONE' });
  }
  async rejectTask(taskId: number, reason: string): Promise<void> {
    await rejectTaskRpc(taskId, reason);
    this.patchTaskLocal(taskId, { status: 'REJECTED', rejectReason: reason });
  }
  async pauseScope(scopeType: TaskPauseScopeType, scopeId: number | string, projId?: number, reason?: string): Promise<void> {
    const normType = normalizePauseScopeType(scopeType);
    this.upsertPausedScopeLocal(await pauseScopeRpc(normType, scopeId, this.resolvePauseProjId(normType, scopeId, projId), reason));
  }
  async resumeScope(scopeType: TaskPauseScopeType, scopeId: number | string, projId?: number): Promise<void> {
    const normType = normalizePauseScopeType(scopeType);
    await resumeScopeRpc(normType, scopeId, this.resolvePauseProjId(normType, scopeId, projId));
    this.pausedScopes = this.pausedScopes.filter((s) => !this.matchesScope(s, normType, scopeId));
  }
  async createParallelBatch(projId: number, title: string, items: Array<{ title: string, assigneeBotId: number | null }>): Promise<void> {
    await createParallelBatchRpc(projId, title, items.map((i) => ({ title: i.title.trim(), bot_id: this.resolveDefaultBotId(projId, i.assigneeBotId), assignee_bot_id: i.assigneeBotId })));
    this.bumpTaskMutationRev(projId);
  }
  async createDecision(projId: number, question: string, options: string[]): Promise<TaskDecision> {
    const created = await createDecisionRpc(projId, question, options);
    this.decisions = upsertDecisionInList(this.decisions, created);
    return created;
  }
  async answerDecision(decisionUid: string, chosenOption: string, answerNote: string): Promise<void> {
    const uid = String(decisionUid ?? '').trim();
    const matchTarget = (d: TaskDecision): boolean => Boolean((d.decisionUid && d.decisionUid === uid) || (d.id > 0 && String(d.id) === uid));
    const target = this.decisions.find(matchTarget);
    const nextStatus = await answerDecisionRpc(uid, target?.id, chosenOption, answerNote);
    this.decisions = this.decisions.map((d) =>
      matchTarget(d) ? (nextStatus === 'CLOSED' ? { ...d, status: 'CLOSED' } : { ...d, status: 'ANSWERED', chosenOption, answerNote }) : d);
    this.emitDecisionSettled({ decisionId: target?.id, decisionUid: uid, m4TodoId: target?.m4TodoId });
  }
  async upsertSchedule(input: Omit<TaskSchedule, 'id'> & { id?: number }): Promise<void> {
    const saved = await upsertScheduleRpc(input);
    const idx = this.schedules.findIndex((s) => s.id === saved.id);
    this.schedules = idx >= 0 ? this.schedules.map((s, i) => (i === idx ? saved : s)) : [...this.schedules, saved];
  }
  async deleteSchedule(scheduleId: number): Promise<void> {
    await deleteScheduleRpc(scheduleId);
    this.schedules = this.schedules.filter((s) => s.id !== scheduleId);
  }
}

export const tasksStore = new TasksStore();

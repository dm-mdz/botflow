import { pushRouter, TOPICS } from '../rpc/push_router';
import { botTaskPlanStore } from './bot_task_plan_cache.svelte';
import { routerStore } from './router.svelte';
import { SyncRefreshScheduler } from './sync_refresh_coordinator';
import { workspaceStore } from './workspace.svelte';
import {
  applyDecisionPushEvent,
  isSamePauseScopeType,
  mergeItemsByProjId,
  mergeTasksPreservingLoadedDone,
  normalizePausedScope,
  normalizePauseScopeType,
  normalizeSchedule,
  normalizeTask,
  type DecisionSettledListener,
  type DecisionSettledRef,
  type TaskDecision,
  type TaskItem,
  type TaskPauseScope,
  type TaskPauseScopeType,
  type TaskSchedule,
} from './tasks_normalizers';
import {
  acceptTaskRpc,
  answerDecisionRpc,
  createDecisionRpc,
  createParallelBatchRpc,
  createTaskRpc,
  deleteScheduleRpc,
  fetchProjectDecisionListRpc,
  fetchProjectTaskListRpc,
  fetchProjectTasksBundleRpc,
  fetchTaskDetailRpc,
  mergeLoadMoreDonePage,
  pauseScopeRpc,
  rejectTaskRpc,
  resumeScopeRpc,
  runBoundedProjPool,
  submitTaskRpc,
  updateTaskRpc,
  upsertScheduleRpc,
  type CreateTaskRpcInput,
  type TaskProjectSummary,
} from './tasks_rpc_ops';

export * from './tasks_normalizers';
export type { TaskProjectSummary };

function isDocHidden(): boolean {
  return typeof document !== 'undefined' && document.hidden === true;
}

class TasksStore {
  tasks = $state<TaskItem[]>([]);
  pausedScopes = $state<TaskPauseScope[]>([]);
  decisions = $state<TaskDecision[]>([]);
  schedules = $state<TaskSchedule[]>([]);
  summaryByProj = $state<Record<number, TaskProjectSummary>>({});
  loadingMoreDoneByProj = $state<Record<number, boolean>>({});
  taskMutationRevByProj = $state<Record<number, number>>({});
  private unsub: (() => void) | null = null;
  private decisionSettledListeners = new Set<DecisionSettledListener>();
  private refreshAllGen = 0;
  private refreshDecisionsGen = 0;
  private documentHidden = false;
  private refreshSchedByProj = new Map<number, SyncRefreshScheduler>();
  private inFlightRefreshByProj = new Map<number, Promise<void>>();
  private dirtyTaskProjIds = new Set<number>();
  private pendingDecisionProjIds = new Set<number>();
  private compactTaskIds = new Set<number>();
  private decisionsScheduler = new SyncRefreshScheduler({
    initialDebounceMs: 800,
    minCooldownMs: 4000,
    isHidden: () => this.documentHidden || isDocHidden(),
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

  private resolvePauseProjId(
    scopeType: TaskPauseScopeType,
    scopeId: number | string,
    explicitProjId?: number,
  ): number {
    if (typeof explicitProjId === 'number' && explicitProjId > 0) return explicitProjId;
    const normType = normalizePauseScopeType(scopeType);
    const numId = Number(scopeId);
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

  private upsertPausedScopeLocal(entry: TaskPauseScope): void {
    const idx = this.pausedScopes.findIndex(
      (s) => isSamePauseScopeType(s.scopeType, entry.scopeType) && String(s.scopeId) === String(entry.scopeId),
    );
    if (!entry.paused) {
      if (idx >= 0) this.pausedScopes = this.pausedScopes.filter((_, i) => i !== idx);
      return;
    }
    if (idx >= 0) {
      const next = this.pausedScopes.slice();
      next[idx] = { ...next[idx], ...entry, paused: true };
      this.pausedScopes = next;
    } else {
      this.pausedScopes = [...this.pausedScopes, { ...entry, paused: true }];
    }
  }

  private matchesScope(
    scope: TaskPauseScope,
    normType: TaskPauseScopeType,
    scopeId: number | string,
  ): boolean {
    const idStr = String(scopeId);
    const projUid =
      normType === 'project' && Number.isFinite(Number(scopeId))
        ? workspaceStore.getProject(Number(scopeId))?.projUid
        : undefined;
    return (
      isSamePauseScopeType(scope.scopeType, normType) &&
      (String(scope.scopeId) === idStr ||
        (projUid !== undefined && String(scope.scopeId) === projUid) ||
        (normType === 'project' && scope.projId != null && String(scope.projId) === idStr))
    );
  }

  private isTasksPaneActive(): boolean {
    return routerStore.activePane === 'home' || routerStore.activePane === 'tasks';
  }

  private getOrCreateProjectScheduler(projId: number): SyncRefreshScheduler {
    let sched = this.refreshSchedByProj.get(projId);
    if (!sched) {
      sched = new SyncRefreshScheduler({
        initialDebounceMs: 800,
        minCooldownMs: 4000,
        isHidden: () => this.documentHidden || isDocHidden(),
        run: () => this.refresh(projId).catch(() => undefined),
      });
      if (this.documentHidden) sched.setHidden(true);
      this.refreshSchedByProj.set(projId, sched);
    }
    return sched;
  }

  markProjectDirty(projId: number): void {
    if (projId > 0) this.dirtyTaskProjIds.add(projId);
  }

  isProjectDirty(projId: number): boolean {
    return this.dirtyTaskProjIds.has(projId);
  }

  flushDirtyProjectIfNeeded(projId: number): void {
    if (projId > 0 && this.dirtyTaskProjIds.has(projId)) {
      this.dirtyTaskProjIds.delete(projId);
      void this.refresh(projId).catch(() => undefined);
    }
  }

  private scheduleProjectRefresh(projId: number): void {
    if (projId <= 0) return;
    if (!this.isTasksPaneActive()) {
      this.markProjectDirty(projId);
      return;
    }
    this.getOrCreateProjectScheduler(projId).schedule();
  }

  private scheduleDecisionsRefresh(projIds: readonly number[]): void {
    let added = false;
    for (const id of projIds) {
      if (id > 0) {
        this.pendingDecisionProjIds.add(id);
        added = true;
      }
    }
    if (added) this.decisionsScheduler.schedule();
  }

  clearPendingSyncReload(refreshedProjId?: number): void {
    this.decisionsScheduler.cancelPending();
    this.pendingDecisionProjIds.clear();
    if (refreshedProjId && refreshedProjId > 0) {
      this.refreshSchedByProj.get(refreshedProjId)?.cancelPending();
    }
  }

  setDocumentHidden(hidden: boolean): void {
    this.documentHidden = hidden;
    this.decisionsScheduler.setHidden(hidden);
    for (const sched of this.refreshSchedByProj.values()) {
      sched.setHidden(hidden);
    }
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

  getProjectSummary(projId: number): TaskProjectSummary | undefined {
    return this.summaryByProj[projId];
  }

  getTaskMutationRev(projId: number): number {
    return projId > 0 ? (this.taskMutationRevByProj[projId] ?? 0) : 0;
  }

  private bumpTaskMutationRev(projId: number): void {
    if (projId <= 0) return;
    this.taskMutationRevByProj = {
      ...this.taskMutationRevByProj,
      [projId]: (this.taskMutationRevByProj[projId] ?? 0) + 1,
    };
  }

  hasMoreDone(projId: number): boolean {
    return Boolean(this.summaryByProj[projId]?.hasMoreDone);
  }

  isLoadingMoreDone(projId: number): boolean {
    return Boolean(this.loadingMoreDoneByProj[projId]);
  }

  isCompactTask(taskId: number): boolean {
    return this.compactTaskIds.has(taskId);
  }

  private syncCompactIdsForProject(projId: number, incoming: readonly TaskItem[], compact: boolean): void {
    for (const t of this.tasks) {
      if (t.projId === projId) this.compactTaskIds.delete(t.id);
    }
    if (compact) {
      for (const t of incoming) this.compactTaskIds.add(t.id);
    } else {
      for (const t of incoming) this.compactTaskIds.delete(t.id);
    }
  }

  private setProjectSummary(projId: number, summary: TaskProjectSummary | undefined): void {
    if (summary) {
      this.summaryByProj = { ...this.summaryByProj, [projId]: summary };
    } else if (projId in this.summaryByProj) {
      const { [projId]: _drop, ...rest } = this.summaryByProj;
      this.summaryByProj = rest;
    }
  }

  resetForHostSwitch(): void {
    this.refreshAllGen += 1;
    this.refreshDecisionsGen += 1;
    for (const sched of this.refreshSchedByProj.values()) sched.dispose();
    this.refreshSchedByProj.clear();
    this.decisionsScheduler.reset();
    this.inFlightRefreshByProj.clear();
    this.pendingDecisionProjIds.clear();
    this.dirtyTaskProjIds.clear();
    this.compactTaskIds.clear();
    this.documentHidden = false;
    this.summaryByProj = {};
    this.loadingMoreDoneByProj = {};
    this.taskMutationRevByProj = {};
    botTaskPlanStore.reset();
    this.tasks = [];
    this.pausedScopes = [];
    this.decisions = [];
    this.schedules = [];
  }

  handleTaskPush(payload: Record<string, unknown>): void {
    const pushProjId = Number(payload.proj_id ?? payload.projId ?? 0);
    if (Array.isArray(payload.tasks)) {
      this.tasks = (payload.tasks as Record<string, unknown>[]).map((raw) => normalizeTask(raw));
      if (pushProjId > 0) this.bumpTaskMutationRev(pushProjId);
    }
    if (Array.isArray(payload.paused_scopes)) {
      this.pausedScopes = (payload.paused_scopes as Record<string, unknown>[]).map((raw) => normalizePausedScope(raw));
    }
    const ev = String(payload.event ?? payload.kind ?? payload.action ?? payload.type ?? '').trim().toLowerCase();

    if (ev === 'sync' || ev === 'task_sync' || ev === 'sync_applied') {
      if (pushProjId > 0) this.bumpTaskMutationRev(pushProjId);
      if (pushProjId > 0 && routerStore.projId === pushProjId) {
        this.scheduleProjectRefresh(pushProjId);
        if (!this.isTasksPaneActive()) {
          this.scheduleDecisionsRefresh([pushProjId]);
        }
      } else {
        const projIds = workspaceStore.projects.map((p) => p.id).filter((id) => id > 0);
        if (pushProjId <= 0) {
          for (const pid of projIds) this.bumpTaskMutationRev(pid);
        }
        if (projIds.length > 0) this.scheduleDecisionsRefresh(projIds);
      }
      return;
    }

    if (ev === 'pause_changed' || ev === 'task_paused' || ev === 'task_resumed') {
      const hasScope = payload.scope_type != null || payload.scopeType != null || payload.scope != null;
      const hasId = payload.scope_id != null || payload.scopeId != null;
      if (hasScope && hasId) {
        const paused = typeof payload.paused === 'boolean' ? payload.paused : ev !== 'task_resumed';
        this.upsertPausedScopeLocal(normalizePausedScope({ ...payload, paused }));
      } else if (pushProjId > 0) {
        this.scheduleProjectRefresh(pushProjId);
      }
      return;
    }

    if (ev === 'schedule_fired' || ev.startsWith('task_schedule')) {
      if (payload.schedule && typeof payload.schedule === 'object') {
        const norm = normalizeSchedule(payload.schedule as Record<string, unknown>, pushProjId);
        if (norm.id > 0) {
          const idx = this.schedules.findIndex((s) => s.id === norm.id);
          if (idx >= 0) {
            const next = this.schedules.slice();
            next[idx] = { ...next[idx], ...norm };
            this.schedules = next;
          } else {
            this.schedules = [...this.schedules, norm];
          }
        }
      } else if (pushProjId > 0 && routerStore.projId === pushProjId) {
        this.scheduleProjectRefresh(pushProjId);
      }
      return;
    }

    const decRes = applyDecisionPushEvent(this.decisions, ev, payload);
    if (decRes) {
      this.decisions = decRes.next;
      if (decRes.settledRef) this.emitDecisionSettled(decRes.settledRef);
      return;
    }
    if (
      (ev === 'task_created' || ev === 'task_updated' || ev === 'task_submitted' || ev === 'task_accepted' || ev === 'task_rejected') &&
      pushProjId > 0
    ) {
      this.bumpTaskMutationRev(pushProjId);
      if (routerStore.projId === pushProjId) this.scheduleProjectRefresh(pushProjId);
    }
  }

  init(): void {
    if (this.unsub) return;
    this.unsub = pushRouter.onTopic(TOPICS.TOPIC_TASK, (payload) => { this.handleTaskPush(payload); });
  }

  markDecisionAnsweredLocal(
    ref: DecisionSettledRef & { chosenOption?: string; answerNote?: string },
  ): void {
    const targetId = ref.decisionId && ref.decisionId > 0 ? ref.decisionId : 0;
    const targetUid = ref.decisionUid?.trim() ?? '';
    const targetTodoId = ref.m4TodoId?.trim() ?? '';
    if (!targetId && !targetUid && !targetTodoId) return;
    let changed = false;
    const next = this.decisions.map((d) => {
      if (d.status !== 'OPEN') return d;
      const matched =
        (targetId > 0 && d.id === targetId) ||
        (targetUid.length > 0 && d.decisionUid === targetUid) ||
        (targetTodoId.length > 0 && d.m4TodoId === targetTodoId);
      if (!matched) return d;
      changed = true;
      return {
        ...d,
        status: 'ANSWERED' as const,
        ...(ref.chosenOption ? { chosenOption: ref.chosenOption } : {}),
        ...(ref.answerNote ? { answerNote: ref.answerNote } : {}),
      };
    });
    if (changed) this.decisions = next;
  }

  isScopePaused(scopeType: TaskPauseScopeType, scopeId: number | string): boolean {
    const normType = normalizePauseScopeType(scopeType);
    return this.pausedScopes.some((s) => s.paused && this.matchesScope(s, normType, scopeId));
  }

  private mergePausedScopesForProject(
    projId: number,
    incomingRaw: readonly Record<string, unknown>[] | undefined,
  ): void {
    const incoming = Array.isArray(incomingRaw)
      ? incomingRaw.map((raw) => {
          const norm = normalizePausedScope(raw);
          return norm.projId && norm.projId > 0 ? norm : { ...norm, projId };
        })
      : [];
    const others = this.pausedScopes.filter(
      (s) => this.resolvePauseProjId(s.scopeType, s.scopeId, s.projId) !== projId,
    );
    this.pausedScopes = [...others, ...incoming];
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
      this.mergePausedScopesForProject(projId, bundle.pausedScopes);
      if (bundle.decisions) this.decisions = mergeItemsByProjId(this.decisions, bundle.decisions, projId);
      this.schedules = mergeItemsByProjId(this.schedules, bundle.schedules, projId);
    })();
    this.inFlightRefreshByProj.set(projId, tracked);
    try {
      await tracked;
    } finally {
      if (this.inFlightRefreshByProj.get(projId) === tracked) {
        this.inFlightRefreshByProj.delete(projId);
      }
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
      this.mergePausedScopesForProject(pid, res.pausedScopes);
    });
  }

  async loadMoreDone(projId: number, limit = 50): Promise<number> {
    if (projId <= 0 || this.loadingMoreDoneByProj[projId]) return 0;
    this.loadingMoreDoneByProj = { ...this.loadingMoreDoneByProj, [projId]: true };
    try {
      const existingDoneCount = this.tasks.filter((t) => t.projId === projId && t.status === 'DONE').length;
      const res = await fetchProjectTaskListRpc(projId, {
        status: 'ACCEPTED', limit, offset: existingDoneCount, compact: true,
      });
      const { nextTasks, addedIds, nextSummary } = mergeLoadMoreDonePage(
        this.tasks, projId, res, this.summaryByProj[projId],
      );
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
    const idx = this.tasks.findIndex((t) => t.id === hydrated.id);
    if (idx >= 0) {
      const next = this.tasks.slice();
      next[idx] = hydrated;
      this.tasks = next;
    } else {
      this.tasks = [...this.tasks, hydrated];
    }
    return hydrated;
  }

  /** BF-651: Lightweight authoritative decision reconciliation via `task.decision.list (6153)` only. */
  async refreshDecisions(projIds: readonly number[]): Promise<void> {
    const gen = ++this.refreshDecisionsGen;
    await runBoundedProjPool(projIds, 4, () => gen === this.refreshDecisionsGen, async (pid) => {
      const decisions = await fetchProjectDecisionListRpc(pid);
      if (gen !== this.refreshDecisionsGen || !decisions) return;
      this.decisions = mergeItemsByProjId(this.decisions, decisions, pid);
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
    this.tasks = [...this.tasks, created];
    this.bumpTaskMutationRev(input.projId);
    return created;
  }

  async updateTask(taskId: number, patch: Partial<TaskItem>): Promise<void> {
    await updateTaskRpc(taskId, patch);
    const idx = this.tasks.findIndex((t) => t.id === taskId);
    if (idx >= 0) {
      this.tasks[idx] = { ...this.tasks[idx], ...patch, updatedAtMs: Date.now() };
      this.bumpTaskMutationRev(this.tasks[idx].projId);
    }
  }

  async submitTask(taskId: number, note = ''): Promise<void> {
    await submitTaskRpc(taskId, note);
    const idx = this.tasks.findIndex((t) => t.id === taskId);
    if (idx >= 0) {
      this.tasks[idx] = { ...this.tasks[idx], status: 'REVIEW' };
      this.bumpTaskMutationRev(this.tasks[idx].projId);
    }
  }

  async acceptTask(taskId: number): Promise<void> {
    await acceptTaskRpc(taskId);
    const idx = this.tasks.findIndex((t) => t.id === taskId);
    if (idx >= 0) {
      this.tasks[idx] = { ...this.tasks[idx], status: 'DONE' };
      this.bumpTaskMutationRev(this.tasks[idx].projId);
    }
  }

  async rejectTask(taskId: number, reason: string): Promise<void> {
    await rejectTaskRpc(taskId, reason);
    const idx = this.tasks.findIndex((t) => t.id === taskId);
    if (idx >= 0) {
      this.tasks[idx] = { ...this.tasks[idx], status: 'REJECTED', rejectReason: reason };
      this.bumpTaskMutationRev(this.tasks[idx].projId);
    }
  }

  async pauseScope(
    scopeType: TaskPauseScopeType,
    scopeId: number | string,
    projId?: number,
    reason?: string,
  ): Promise<void> {
    const normType = normalizePauseScopeType(scopeType);
    const resolvedProjId = this.resolvePauseProjId(normType, scopeId, projId);
    this.upsertPausedScopeLocal(await pauseScopeRpc(normType, scopeId, resolvedProjId, reason));
  }

  async resumeScope(
    scopeType: TaskPauseScopeType,
    scopeId: number | string,
    projId?: number,
  ): Promise<void> {
    const normType = normalizePauseScopeType(scopeType);
    const resolvedProjId = this.resolvePauseProjId(normType, scopeId, projId);
    await resumeScopeRpc(normType, scopeId, resolvedProjId);
    this.pausedScopes = this.pausedScopes.filter((s) => !this.matchesScope(s, normType, scopeId));
  }

  async createParallelBatch(
    projId: number,
    title: string,
    items: Array<{ title: string; assigneeBotId: number | null }>,
  ): Promise<void> {
    const mapped = items.map((i) => ({
      title: i.title.trim(),
      bot_id: this.resolveDefaultBotId(projId, i.assigneeBotId),
      assignee_bot_id: i.assigneeBotId,
    }));
    await createParallelBatchRpc(projId, title, mapped);
    this.bumpTaskMutationRev(projId);
  }

  async createDecision(projId: number, question: string, options: string[]): Promise<TaskDecision> {
    const created = await createDecisionRpc(projId, question, options);
    this.decisions = [...this.decisions, created];
    return created;
  }

  async answerDecision(decisionUid: string, chosenOption: string, answerNote: string): Promise<void> {
    const uid = String(decisionUid ?? '').trim();
    const matchTarget = (d: TaskDecision): boolean =>
      Boolean((d.decisionUid && d.decisionUid === uid) || (d.id > 0 && String(d.id) === uid));
    const target = this.decisions.find(matchTarget);
    const nextStatus = await answerDecisionRpc(uid, target?.id, chosenOption, answerNote);
    this.decisions = this.decisions.map((d) =>
      matchTarget(d)
        ? nextStatus === 'CLOSED'
          ? { ...d, status: 'CLOSED' }
          : { ...d, status: 'ANSWERED', chosenOption, answerNote }
        : d,
    );
    this.emitDecisionSettled({ decisionId: target?.id, decisionUid: uid, m4TodoId: target?.m4TodoId });
  }

  async upsertSchedule(input: Omit<TaskSchedule, 'id'> & { id?: number }): Promise<void> {
    const saved = await upsertScheduleRpc(input);
    const idx = this.schedules.findIndex((s) => s.id === saved.id);
    if (idx >= 0) this.schedules[idx] = saved;
    else this.schedules = [...this.schedules, saved];
  }

  async deleteSchedule(scheduleId: number): Promise<void> {
    await deleteScheduleRpc(scheduleId);
    this.schedules = this.schedules.filter((s) => s.id !== scheduleId);
  }
}

export const tasksStore = new TasksStore();

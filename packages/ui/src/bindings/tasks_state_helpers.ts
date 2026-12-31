/** Pure tasks state mutation & push-dispatch helpers extracted from tasks.svelte.ts. */
import {
  applyDecisionPushEvent, isSamePauseScopeType, normalizePausedScope, normalizeSchedule, normalizeTask,
  type DecisionSettledRef, type TaskDecision, type TaskItem, type TaskPauseScope, type TaskSchedule,
} from './tasks_normalizers';
import { normalizeTaskBoardUtilization, type TaskBoardUtilization } from './tasks_rpc_ops';

const TASK_MUTATION_EVENTS = new Set(['task_created', 'task_updated', 'task_submitted', 'task_accepted', 'task_rejected', 'task_cancelled']);

export function upsertPausedScopeInList(list: readonly TaskPauseScope[], entry: TaskPauseScope): TaskPauseScope[] {
  const idx = list.findIndex((s) => isSamePauseScopeType(s.scopeType, entry.scopeType) && String(s.scopeId) === String(entry.scopeId));
  if (!entry.paused) return idx >= 0 ? list.filter((_, i) => i !== idx) : [...list];
  return idx >= 0 ? list.map((s, i) => (i === idx ? { ...s, ...entry, paused: true } : s)) : [...list, { ...entry, paused: true }];
}
export function applyLocalDecisionAnswer(decisions: readonly TaskDecision[], ref: DecisionSettledRef & { chosenOption?: string; answerNote?: string }): TaskDecision[] | null {
  const tid = ref.decisionId && ref.decisionId > 0 ? ref.decisionId : 0, tuid = ref.decisionUid?.trim() ?? '', ttodo = ref.m4TodoId?.trim() ?? '';
  if (!tid && !tuid && !ttodo) return null;
  let changed = false;
  const next = decisions.map((d) => {
    if (d.status !== 'OPEN' || !((tid > 0 && d.id === tid) || (tuid && d.decisionUid === tuid) || (ttodo && d.m4TodoId === ttodo))) return d;
    changed = true;
    return { ...d, status: 'ANSWERED' as const, ...(ref.chosenOption ? { chosenOption: ref.chosenOption } : {}), ...(ref.answerNote ? { answerNote: ref.answerNote } : {}) };
  });
  return changed ? next : null;
}
export interface TaskPushDispatchHost {
  getActiveProjId(): number; isTaskSurfaceActive(): boolean; getAllProjIds(): number[];
  setTasks(next: TaskItem[]): void; setPausedScopes(next: TaskPauseScope[]): void; upsertPausedScope(entry: TaskPauseScope): void;
  getSchedules(): readonly TaskSchedule[]; setSchedules(next: TaskSchedule[]): void;
  getDecisions(): readonly TaskDecision[]; setDecisions(next: TaskDecision[]): void;
  emitDecisionSettled(ref: DecisionSettledRef): void; bumpTaskMutationRev(projId: number): void;
  setUtilization?(projId: number, util: TaskBoardUtilization): void;
  scheduleProjectRefresh(projId: number): void; scheduleDecisionsRefresh(projIds: readonly number[]): void;
}
export function dispatchTaskPushPayload(payload: Record<string, unknown>, host: TaskPushDispatchHost): void {
  const pushProjId = Number(payload.proj_id ?? payload.projId ?? 0);
  const pushUtil = normalizeTaskBoardUtilization(payload.utilization);
  if (pushProjId > 0 && pushUtil) host.setUtilization?.(pushProjId, pushUtil);
  if (Array.isArray(payload.tasks)) {
    host.setTasks((payload.tasks as Record<string, unknown>[]).map((raw) => normalizeTask(raw)));
    if (pushProjId > 0) host.bumpTaskMutationRev(pushProjId);
  }
  if (Array.isArray(payload.paused_scopes)) {
    host.setPausedScopes((payload.paused_scopes as Record<string, unknown>[]).map((raw) => normalizePausedScope(raw)));
  }
  const ev = String(payload.event ?? payload.kind ?? payload.action ?? payload.type ?? '').trim().toLowerCase();
  if (ev === 'utilization_updated') return;
  if (ev === 'sync' || ev === 'task_sync' || ev === 'sync_applied') {
    if (pushProjId > 0) host.bumpTaskMutationRev(pushProjId);
    if (pushProjId > 0 && host.getActiveProjId() === pushProjId) {
      host.scheduleProjectRefresh(pushProjId);
      if (!host.isTaskSurfaceActive()) host.scheduleDecisionsRefresh([pushProjId]);
    } else {
      const projIds = host.getAllProjIds();
      if (pushProjId <= 0) for (const pid of projIds) host.bumpTaskMutationRev(pid);
      if (projIds.length > 0) host.scheduleDecisionsRefresh(projIds);
    }
    return;
  }
  if (ev === 'pause_changed' || ev === 'task_paused' || ev === 'task_resumed') {
    const hasScope = payload.scope_type != null || payload.scopeType != null || payload.scope != null;
    if (hasScope && (payload.scope_id != null || payload.scopeId != null)) {
      host.upsertPausedScope(normalizePausedScope({ ...payload, paused: typeof payload.paused === 'boolean' ? payload.paused : ev !== 'task_resumed' }));
    } else if (pushProjId > 0) host.scheduleProjectRefresh(pushProjId);
    return;
  }
  if (ev === 'schedule_fired' || ev.startsWith('task_schedule')) {
    if (payload.schedule && typeof payload.schedule === 'object') {
      const norm = normalizeSchedule(payload.schedule as Record<string, unknown>, pushProjId);
      if (norm.id > 0) {
        const cur = host.getSchedules(), idx = cur.findIndex((s) => s.id === norm.id);
        host.setSchedules(idx >= 0 ? cur.map((s, i) => (i === idx ? { ...s, ...norm } : s)) : [...cur, norm]);
      }
    } else if (pushProjId > 0 && host.getActiveProjId() === pushProjId) host.scheduleProjectRefresh(pushProjId);
    return;
  }
  const decRes = applyDecisionPushEvent(host.getDecisions(), ev, payload);
  if (decRes) {
    host.setDecisions(decRes.next);
    if (decRes.settledRef) host.emitDecisionSettled(decRes.settledRef);
    return;
  }
  if (TASK_MUTATION_EVENTS.has(ev) && pushProjId > 0) {
    host.bumpTaskMutationRev(pushProjId);
    if (host.getActiveProjId() === pushProjId) host.scheduleProjectRefresh(pushProjId);
  }
}
export function mergePausedScopesForProjectList(
  existing: readonly TaskPauseScope[], projId: number, incomingRaw: readonly Record<string, unknown>[] | undefined,
  resolveProjId: (scopeType: TaskPauseScope['scopeType'], scopeId: number | string, explicitProjId?: number) => number,
): TaskPauseScope[] {
  const incoming = Array.isArray(incomingRaw)
    ? incomingRaw.map((raw) => {
        const n = normalizePausedScope(raw);
        return n.projId && n.projId > 0 ? n : { ...n, projId };
      })
    : [];
  return [...existing.filter((s) => resolveProjId(s.scopeType, s.scopeId, s.projId) !== projId), ...incoming];
}
export const upsertHydratedTaskInList = (existing: readonly TaskItem[], hydrated: TaskItem): TaskItem[] => {
  const idx = existing.findIndex((t) => t.id === hydrated.id);
  return idx >= 0 ? existing.map((t, i) => (i === idx ? hydrated : t)) : [...existing, hydrated];
};

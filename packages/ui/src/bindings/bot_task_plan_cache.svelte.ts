import type { TaskItem } from './tasks_normalizers';
import { fetchProjectTaskListRpc, type TaskProjectSummary } from './tasks_rpc_ops';

export interface BotTaskPlanEntry {
  projId: number;
  botId: number;
  tasks: TaskItem[];
  summary: TaskProjectSummary | null;
  rev: number;
  fetchedAtMs: number;
}

function makePlanKey(projId: number, botId: number): string {
  return `${projId}:${botId}`;
}

/**
 * Single-flight per-bot formal task plan cache keyed by (projId, botId, mutationRev).
 * Keeps per-bot task.list(assignee_bot_id) results strictly isolated from project-wide
 * tasksStore.tasks and tasksStore.summaryByProj so Home pagination never perturbs it.
 */
class BotTaskPlanCacheStore {
  entries = $state<Record<string, BotTaskPlanEntry>>({});
  private inFlight = new Map<string, { rev: number; token: number; promise: Promise<BotTaskPlanEntry | null> }>();
  private attemptedRev = new Map<string, number>();
  private latestTokenByKey = new Map<string, number>();
  private resetGen = 0;
  private reqSeq = 0;

  get(projId: number, botId: number): BotTaskPlanEntry | null {
    if (projId <= 0 || botId <= 0) return null;
    return this.entries[makePlanKey(projId, botId)] ?? null;
  }

  ensure(projId: number, botId: number, mutationRev: number): Promise<BotTaskPlanEntry | null> {
    if (projId <= 0 || botId <= 0) return Promise.resolve(null);
    const key = makePlanKey(projId, botId);
    const existing = this.entries[key];
    if (existing && existing.rev >= mutationRev) {
      return Promise.resolve(existing);
    }
    const inflight = this.inFlight.get(key);
    if (inflight && inflight.rev === mutationRev) {
      return inflight.promise;
    }
    if (this.attemptedRev.get(key) === mutationRev) {
      return Promise.resolve(existing ?? null);
    }
    this.attemptedRev.set(key, mutationRev);
    const gen = this.resetGen;
    const token = ++this.reqSeq;
    this.latestTokenByKey.set(key, token);
    const promise = (async (): Promise<BotTaskPlanEntry | null> => {
      try {
        const res = await fetchProjectTaskListRpc(projId, {
          assigneeBotId: botId,
          compact: true,
          doneLimit: 20,
        });
        const current = this.entries[key];
        if (
          gen !== this.resetGen ||
          this.latestTokenByKey.get(key) !== token ||
          (current && current.rev > mutationRev)
        ) {
          return current ?? null;
        }
        const entry: BotTaskPlanEntry = {
          projId,
          botId,
          tasks: res.tasks,
          summary: res.summary ?? null,
          rev: mutationRev,
          fetchedAtMs: Date.now(),
        };
        this.entries = { ...this.entries, [key]: entry };
        return entry;
      } catch {
        if (
          gen === this.resetGen &&
          this.latestTokenByKey.get(key) === token &&
          this.attemptedRev.get(key) === mutationRev
        ) {
          this.attemptedRev.delete(key);
        }
        return this.entries[key] ?? null;
      } finally {
        const cur = this.inFlight.get(key);
        if (cur?.token === token) {
          this.inFlight.delete(key);
        }
      }
    })();
    this.inFlight.set(key, { rev: mutationRev, token, promise });
    return promise;
  }

  reset(): void {
    this.resetGen += 1;
    this.inFlight.clear();
    this.attemptedRev.clear();
    this.latestTokenByKey.clear();
    this.entries = {};
  }
}

export const botTaskPlanStore = new BotTaskPlanCacheStore();

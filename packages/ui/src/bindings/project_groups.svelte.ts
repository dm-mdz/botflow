import { scopeKeyForAccount, type AccountScopeKey } from '@botflow/core/transport';
import { fetchProjectGroupsRpc, normalizeProjectIds, parseProjectGroupsWire, saveProjectGroupsRpc, serializeProjectGroupsForRpc, sortProjectGroups, type ProjGroupProjectRef, type ProjectGroupItem } from '../rpc/proj_groups_rpc';
import { clearProjectGroupsRaw, readProjectGroupsRaw, writeProjectGroupsRaw } from './prefs.svelte';
import type { BotItem, ProjectItem } from './workspace.svelte';

export type { ProjectGroupItem };
export type ProjectGroupLeadEntry = { proj: ProjectItem; leadBot?: BotItem | null; busy: boolean };
export type ProjectGroupPartition<T> = { grouped: Array<{ group: ProjectGroupItem; items: T[] }>; ungrouped: T[] };

class ProjectGroupsStore {
  groups = $state<ProjectGroupItem[]>([]);
  accountScopeKey = $state<AccountScopeKey>('default');
  updatedMs = $state<number>(0);
  private projectsProvider: () => readonly ProjGroupProjectRef[] = () => [];
  private syncEpoch = 0;
  private writeSeq = 0;
  private migratedScopes = new Set<string>();
  private refreshInFlight: Promise<void> | null = null;
  private pushInFlight: Promise<boolean> | null = null;
  private pushDirty = false;

  constructor() { this.hydrate(); }
  get sortedGroups(): ProjectGroupItem[] { return sortProjectGroups(this.groups); }
  bindProjectsProvider(fn: () => readonly ProjGroupProjectRef[]): void { this.projectsProvider = fn; }
  hydrate(): void {
    const raw = readProjectGroupsRaw(this.accountScopeKey);
    try { this.groups = raw ? parseProjectGroupsWire(JSON.parse(raw), []) : []; }
    catch { this.groups = []; }
  }

  private persist(push = false): void {
    if (this.groups.length === 0) clearProjectGroupsRaw(this.accountScopeKey);
    else writeProjectGroupsRaw(JSON.stringify(this.groups), this.accountScopeKey);
    if (!push) return;
    this.writeSeq += 1;
    void this.pushToServer();
  }

  reset(): void {
    this.syncEpoch += 1;
    [this.writeSeq, this.updatedMs, this.refreshInFlight, this.pushInFlight, this.pushDirty, this.groups] = [0, 0, null, null, false, []];
  }

  setAccountScope(accountIdOrScope: string | null | undefined): AccountScopeKey {
    this.reset();
    this.accountScopeKey = scopeKeyForAccount(accountIdOrScope);
    this.hydrate();
    return this.accountScopeKey;
  }

  clearAccountScope(accountIdOrScope: string): void {
    const scope = scopeKeyForAccount(accountIdOrScope);
    this.migratedScopes.delete(scope);
    clearProjectGroupsRaw(scope);
    if (scope === this.accountScopeKey) this.reset();
  }

  pushToServer(): Promise<boolean> {
    if (this.pushInFlight) {
      this.pushDirty = true;
      return this.pushInFlight;
    }
    const epoch = this.syncEpoch;
    let run: Promise<boolean> | null = null;
    run = (async () => {
      let ok = false;
      do {
        this.pushDirty = false;
        const seq = ++this.writeSeq;
        const resp = await saveProjectGroupsRpc(serializeProjectGroupsForRpc(this.groups, this.projectsProvider())).catch(() => null);
        if (epoch !== this.syncEpoch) return false;
        ok = Boolean(resp && resp.ok !== false);
        if (!ok || this.pushDirty || seq !== this.writeSeq) continue;
        const ms = Number(resp?.updated_ms ?? 0);
        if (Number.isFinite(ms) && ms > this.updatedMs) this.updatedMs = ms;
        if (!Array.isArray(resp?.groups)) continue;
        this.groups = parseProjectGroupsWire(resp.groups, this.projectsProvider());
        this.persist();
      } while (this.pushDirty && epoch === this.syncEpoch);
      return ok;
    })().finally(() => { if (this.pushInFlight === run) this.pushInFlight = null; });
    return (this.pushInFlight = run);
  }

  async refresh(force = false): Promise<void> {
    if (this.refreshInFlight && !force) return this.refreshInFlight;
    const [epoch, startSeq, scope] = [this.syncEpoch, this.writeSeq, this.accountScopeKey];
    let run: Promise<void> | null = null;
    run = fetchProjectGroupsRpc().then(async (resp) => {
      if (epoch !== this.syncEpoch || startSeq !== this.writeSeq || !Array.isArray(resp?.groups)) return;
      const ms = Number(resp.updated_ms ?? 0);
      const safeMs = Number.isFinite(ms) && ms > 0 ? ms : 0;
      if (resp.groups.length === 0 && safeMs === 0) {
        if (this.groups.length > 0 && !this.migratedScopes.has(scope) && await this.pushToServer() && epoch === this.syncEpoch) this.migratedScopes.add(scope);
        return;
      }
      if (safeMs > 0 && safeMs < this.updatedMs) return;
      this.groups = parseProjectGroupsWire(resp.groups, this.projectsProvider());
      this.updatedMs = safeMs;
      this.migratedScopes.add(scope);
      this.persist();
    }).catch(() => undefined).finally(() => { if (this.refreshInFlight === run) this.refreshInFlight = null; });
    return (this.refreshInFlight = run);
  }

  handleRemoteUpdated(remoteUpdatedMs?: number): void {
    const ms = Number(remoteUpdatedMs ?? 0);
    if (Number.isFinite(ms) && ms > 0 && ms <= this.updatedMs) return;
    void this.refresh(true);
  }

  createGroup(name: string, projectIds?: readonly number[]): ProjectGroupItem | null {
    const trimmed = name.trim();
    if (!trimmed) return null;
    const cleanIds = normalizeProjectIds(projectIds ?? []);
    const claimed = new Set(cleanIds);
    const base = this.groups.map((g) => ({ ...g, projectIds: g.projectIds.filter((pid) => !claimed.has(pid)) }));
    const id = `pg_${Date.now().toString(36)}_${Math.random().toString(36).slice(2, 6)}`;
    const created: ProjectGroupItem = { id, name: trimmed, projectIds: cleanIds, collapsed: false, sortOrder: base.reduce((m, g) => Math.max(m, g.sortOrder), -1) + 1 };
    this.groups = [...base, created];
    this.persist(true);
    return created;
  }

  updateGroup(id: string, patch: { name: string; projectIds: readonly number[] }): boolean {
    const trimmed = patch.name.trim();
    if (!trimmed || !this.groups.some((g) => g.id === id)) return false;
    const cleanIds = normalizeProjectIds(patch.projectIds);
    const claimed = new Set(cleanIds);
    this.groups = this.groups.map((g) => (g.id === id ? { ...g, name: trimmed, projectIds: cleanIds } : { ...g, projectIds: g.projectIds.filter((pid) => !claimed.has(pid)) }));
    this.persist(true);
    return true;
  }

  renameGroup(id: string, name: string): boolean {
    const target = this.groups.find((g) => g.id === id);
    return target ? this.updateGroup(id, { name, projectIds: target.projectIds }) : false;
  }

  deleteGroup(id: string): boolean {
    const next = this.groups.filter((g) => g.id !== id);
    if (next.length === this.groups.length) return false;
    this.groups = next;
    this.persist(true);
    return true;
  }

  toggleCollapsed(id: string): boolean {
    const target = this.groups.find((g) => g.id === id);
    if (!target) return false;
    this.groups = this.groups.map((g) => (g.id === id ? { ...g, collapsed: !target.collapsed } : g));
    this.persist(true);
    return !target.collapsed;
  }

  assignProject(projId: number, groupId: string | null): void {
    if (!Number.isSafeInteger(projId) || projId <= 0) return;
    this.groups = this.groups.map((g) => {
      const without = g.projectIds.filter((pid) => pid !== projId);
      return groupId && g.id === groupId ? { ...g, projectIds: [...without, projId] } : { ...g, projectIds: without };
    });
    this.persist(true);
  }

  reorderGroups(orderedIds: readonly string[]): boolean {
    if (this.groups.length === 0) return false;
    const byId = new Map(this.groups.map((g) => [g.id, g] as const));
    const curSorted = this.sortedGroups;
    const seen = new Set<string>();
    const ordered = [...orderedIds, ...curSorted.map((g) => g.id)].reduce<ProjectGroupItem[]>((acc, id) => {
      const hit = byId.get(id);
      if (hit && !seen.has(hit.id) && seen.add(hit.id)) acc.push(hit);
      return acc;
    }, []);
    if (ordered.length === curSorted.length && ordered.every((g, i) => g.id === curSorted[i]?.id && g.sortOrder === i)) return false;
    this.groups = ordered.map((g, i) => ({ ...g, sortOrder: i }));
    this.persist(true);
    return true;
  }

  moveProjectInGroup(projId: number, targetGroupId: string | null, targetIndex?: number): boolean {
    if (!Number.isSafeInteger(projId) || projId <= 0) return false;
    const target = targetGroupId === null ? null : this.groups.find((g) => g.id === targetGroupId);
    if (targetGroupId !== null && !target) return false;
    const prevGroup = this.groups.find((g) => g.projectIds.includes(projId)) ?? null;
    if (targetGroupId === null && !prevGroup) return false;
    if (target) {
      const without = target.projectIds.filter((pid) => pid !== projId);
      const rawIdx = typeof targetIndex === 'number' && Number.isFinite(targetIndex) ? Math.trunc(targetIndex) : without.length;
      const clampedIdx = Math.max(0, Math.min(without.length, rawIdx));
      if (prevGroup?.id === targetGroupId && prevGroup.projectIds.indexOf(projId) === clampedIdx) return false;
      const nextIds = [...without.slice(0, clampedIdx), projId, ...without.slice(clampedIdx)];
      this.groups = this.groups.map((g) => (g.id === targetGroupId ? { ...g, projectIds: nextIds } : { ...g, projectIds: g.projectIds.filter((pid) => pid !== projId) }));
    } else {
      this.groups = this.groups.map((g) => ({ ...g, projectIds: g.projectIds.filter((pid) => pid !== projId) }));
    }
    this.persist(true);
    return true;
  }

  partition<T>(items: readonly T[], getProjId: (item: T) => number): ProjectGroupPartition<T> {
    const sorted = this.sortedGroups;
    if (sorted.length === 0) return { grouped: [], ungrouped: [...items] };
    const byId = new Map(items.map((item) => [getProjId(item), item] as const));
    const claimed = new Set<number>();
    const grouped = sorted.map((group) => ({
      group,
      items: group.projectIds.reduce<T[]>((acc, pid) => {
        const hit = claimed.has(pid) ? undefined : byId.get(pid);
        if (hit && claimed.add(pid)) acc.push(hit);
        return acc;
      }, []),
    }));
    return { grouped, ungrouped: items.filter((item) => !claimed.has(getProjId(item))) };
  }
}

export const projectGroupsStore = new ProjectGroupsStore();

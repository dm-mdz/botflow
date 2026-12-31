import { rpcClient } from './client';

export interface ProjGroupProjectRef {
  id: number;
  projUid?: string;
}

export interface ProjectGroupItem {
  id: string;
  name: string;
  projectIds: number[];
  projUids?: string[];
  collapsed: boolean;
  sortOrder: number;
}

export interface WireProjectGroup {
  id: string;
  name: string;
  proj_uids: string[];
  project_ids: number[];
  collapsed: boolean;
  sort_order: number;
}

export interface ProjectGroupsWireResp {
  ok?: boolean;
  groups?: WireProjectGroup[];
  updated_ms?: number;
}

const MAX_GROUPS = 64;
const MAX_PROJS_PER_GROUP = 128;

export function normalizeProjectIds(raw: unknown): number[] {
  if (!Array.isArray(raw)) return [];
  const valid = raw.map(Number).filter((n) => Number.isSafeInteger(n) && n > 0);
  return [...new Set(valid)].slice(0, MAX_PROJS_PER_GROUP);
}

export function normalizeProjUids(raw: unknown): string[] {
  if (!Array.isArray(raw)) return [];
  const out: string[] = [];
  const seen = new Set<string>();
  for (const item of raw) {
    if (typeof item !== 'string') continue;
    const trimmed = item.trim();
    if (!trimmed || seen.has(trimmed)) continue;
    seen.add(trimmed);
    out.push(trimmed);
    if (out.length >= MAX_PROJS_PER_GROUP) break;
  }
  return out;
}

export function sortProjectGroups(list: readonly ProjectGroupItem[]): ProjectGroupItem[] {
  return [...list].sort((a, b) => a.sortOrder - b.sortOrder || a.id.localeCompare(b.id));
}

export function serializeProjectGroupsForRpc(
  groups: readonly ProjectGroupItem[],
  projects: readonly ProjGroupProjectRef[],
): WireProjectGroup[] {
  const uidById = new Map<number, string>();
  const knownLocalUids = new Set<string>();
  for (const p of projects) {
    const uid = typeof p.projUid === 'string' ? p.projUid.trim() : '';
    if (p.id > 0 && uid) {
      uidById.set(p.id, uid);
      knownLocalUids.add(uid);
    }
  }
  const claimedUids = new Set<string>();
  const claimedIds = new Set<number>();
  const out: WireProjectGroup[] = [];
  for (const grp of sortProjectGroups(groups)) {
    if (out.length >= MAX_GROUPS) break;
    const id = grp.id.trim();
    const name = grp.name.trim();
    if (!id || !name) continue;
    const projUids: string[] = [];
    const projIds: number[] = [];
    for (const pid of normalizeProjectIds(grp.projectIds)) {
      if (projIds.length >= MAX_PROJS_PER_GROUP || claimedIds.has(pid)) continue;
      const uid = uidById.get(pid);
      if (uid && claimedUids.has(uid)) continue;
      claimedIds.add(pid);
      projIds.push(pid);
      if (uid && projUids.length < MAX_PROJS_PER_GROUP) {
        claimedUids.add(uid);
        projUids.push(uid);
      }
    }
    for (const uid of normalizeProjUids(grp.projUids)) {
      if (projUids.length >= MAX_PROJS_PER_GROUP) break;
      if (knownLocalUids.has(uid) || claimedUids.has(uid)) continue;
      claimedUids.add(uid);
      projUids.push(uid);
    }
    out.push({
      id,
      name,
      proj_uids: projUids,
      project_ids: projIds,
      collapsed: grp.collapsed === true,
      sort_order: Number.isFinite(grp.sortOrder) ? grp.sortOrder : out.length,
    });
  }
  return out;
}

export function parseProjectGroupsWire(
  rawGroups: unknown,
  projects: readonly ProjGroupProjectRef[],
): ProjectGroupItem[] {
  if (!Array.isArray(rawGroups)) return [];
  const idByUid = new Map<string, number>();
  const uidById = new Map<number, string>();
  for (const p of projects) {
    const uid = typeof p.projUid === 'string' ? p.projUid.trim() : '';
    if (p.id > 0 && uid) {
      idByUid.set(uid, p.id);
      uidById.set(p.id, uid);
    }
  }
  const seenGroupIds = new Set<string>();
  const claimedUids = new Set<string>();
  const claimedIds = new Set<number>();
  const out: ProjectGroupItem[] = [];
  for (const [i, rec] of rawGroups.entries()) {
    if (out.length >= MAX_GROUPS) break;
    if (!rec || typeof rec !== 'object') continue;
    const obj = rec as Record<string, unknown>;
    const id = typeof obj.id === 'string' ? obj.id.trim() : '';
    const name = typeof obj.name === 'string' ? obj.name.trim() : '';
    if (!id || !name || seenGroupIds.has(id)) continue;
    seenGroupIds.add(id);
    const wireUids = normalizeProjUids(obj.proj_uids ?? obj.projUids);
    const wireIds = normalizeProjectIds(obj.project_ids ?? obj.projectIds);
    const resolvedUids: string[] = [];
    const resolvedIds: number[] = [];
    for (const uid of wireUids) {
      if (resolvedUids.length >= MAX_PROJS_PER_GROUP || claimedUids.has(uid)) continue;
      claimedUids.add(uid);
      resolvedUids.push(uid);
      const localId = idByUid.get(uid);
      if (localId && !claimedIds.has(localId) && resolvedIds.length < MAX_PROJS_PER_GROUP) {
        claimedIds.add(localId);
        resolvedIds.push(localId);
      }
    }
    if (wireUids.length === 0 || idByUid.size === 0) {
      for (const pid of wireIds) {
        if (resolvedIds.length >= MAX_PROJS_PER_GROUP || claimedIds.has(pid)) continue;
        const localUid = uidById.get(pid);
        claimedIds.add(pid);
        resolvedIds.push(pid);
        if (localUid && !claimedUids.has(localUid) && resolvedUids.length < MAX_PROJS_PER_GROUP) {
          claimedUids.add(localUid);
          resolvedUids.push(localUid);
        }
      }
    }
    const orderRaw = Number(obj.sort_order ?? obj.sortOrder);
    out.push({
      id,
      name,
      projectIds: resolvedIds,
      ...(resolvedUids.length > 0 ? { projUids: resolvedUids } : {}),
      collapsed: obj.collapsed === true,
      sortOrder: Number.isFinite(orderRaw) ? orderRaw : i,
    });
  }
  return sortProjectGroups(out);
}

export function fetchProjectGroupsRpc(): Promise<ProjectGroupsWireResp> {
  return rpcClient.call<ProjectGroupsWireResp>('workspace.proj_groups.get', {});
}

export function saveProjectGroupsRpc(
  groups: readonly WireProjectGroup[],
): Promise<ProjectGroupsWireResp> {
  return rpcClient.call<ProjectGroupsWireResp>('workspace.proj_groups.set', { groups });
}

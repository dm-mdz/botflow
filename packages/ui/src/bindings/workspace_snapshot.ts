import {
  compareProjectOrder,
  normalizeBot,
  normalizeGroup,
  normalizeProject,
  normalizeRole,
  parsePositiveMs,
  type BotGroup,
  type BotItem,
  type BotRole,
  type CreateBotInput,
  type ProjectItem,
  type ProjectStage,
} from './workspace_normalizers';
import { dedupeById } from './workspace_push';

export interface WorkspaceSnapshotState {
  projects: ProjectItem[];
  groups: BotGroup[];
  roles: BotRole[];
  bots: BotItem[];
  bootId: string;
  lastPushSeq: number;
}

export interface ProjectUpdatePatch {
  name?: string;
  description?: string;
  workspacePath?: string;
  stage?: string;
  stages?: ProjectStage[];
  extDirector?: boolean;
  sortOrder?: number;
}

export function mergeWorkspaceSnapshot(
  current: WorkspaceSnapshotState,
  snap: Record<string, unknown>,
  scopedProjId?: number,
): WorkspaceSnapshotState {
  let projects = current.projects;
  let groups = current.groups;
  let roles = current.roles;
  let bots = current.bots;
  const bootId = typeof snap.boot_id === 'string' ? snap.boot_id : current.bootId;
  const lastPushSeq = typeof snap.push_seq === 'number' ? snap.push_seq : current.lastPushSeq;
  const isScoped = typeof scopedProjId === 'number' && scopedProjId > 0;

  if (Array.isArray(snap.projects)) {
    const incoming = dedupeById((snap.projects as Record<string, unknown>[]).map(normalizeProject));
    if (isScoped) {
      const byId = new Map(projects.map((p) => [p.id, p]));
      for (const p of incoming) byId.set(p.id, p);
      projects = Array.from(byId.values()).sort(compareProjectOrder);
    } else {
      projects = incoming.sort(compareProjectOrder);
    }
  }
  if (Array.isArray(snap.groups)) {
    const incoming = dedupeById((snap.groups as Record<string, unknown>[]).map(normalizeGroup));
    groups = isScoped
      ? dedupeById([...groups.filter((g) => g.projId !== scopedProjId), ...incoming])
      : incoming;
  }
  if (Array.isArray(snap.roles)) {
    const incoming = dedupeById((snap.roles as Record<string, unknown>[]).map(normalizeRole));
    roles = isScoped
      ? dedupeById([...roles.filter((r) => r.projId !== scopedProjId), ...incoming])
      : incoming;
  }

  const presenceLastDone = new Map<number, number>();
  if (Array.isArray(snap.presences)) {
    for (const rawP of snap.presences as Record<string, unknown>[]) {
      if (!rawP || typeof rawP !== 'object') continue;
      const bid = Number(rawP.bot_id ?? rawP.botId ?? 0);
      const ts = parsePositiveMs(rawP.last_completed_at_ms ?? rawP.lastCompletedAtMs);
      if (bid > 0 && ts && ts > (presenceLastDone.get(bid) ?? 0)) {
        presenceLastDone.set(bid, ts);
      }
    }
  }

  if (Array.isArray(snap.bots)) {
    const existingPerm = new Map(bots.map((b) => [b.id, b.permMode]));
    const managerIds = new Set(
      projects
        .map((p) => p.managerBotId)
        .filter((id): id is number => typeof id === 'number' && id > 0),
    );
    const incoming = dedupeById(
      (snap.bots as Record<string, unknown>[]).map((raw) => {
        const id = Number(raw.id ?? raw.bot_id ?? 0);
        const norm = normalizeBot(raw, existingPerm.get(id));
        const mergedDone = Math.max(norm.lastCompletedAtMs ?? 0, presenceLastDone.get(norm.id) ?? 0);
        const withDone = mergedDone > 0 ? { ...norm, lastCompletedAtMs: mergedDone } : norm;
        return managerIds.has(withDone.id)
          ? { ...withDone, isManager: true, orgRole: 'worker' as const }
          : withDone;
      }),
    );
    bots = isScoped
      ? dedupeById([...bots.filter((b) => b.projId !== scopedProjId), ...incoming])
      : incoming;
  } else if (presenceLastDone.size > 0 && bots.length > 0) {
    let changed = false;
    const merged = bots.map((b) => {
      const ts = presenceLastDone.get(b.id) ?? 0;
      if (ts > (b.lastCompletedAtMs ?? 0)) {
        changed = true;
        return { ...b, lastCompletedAtMs: ts };
      }
      return b;
    });
    if (changed) bots = merged;
  }

  return { projects, groups, roles, bots, bootId, lastPushSeq };
}

export function buildProjectUpdatePayload(
  cur: ProjectItem,
  projId: number,
  patch: ProjectUpdatePatch,
): { params: Record<string, unknown>; updated: ProjectItem } {
  const nextName = patch.name !== undefined ? patch.name.trim() : cur.name;
  if (!nextName) throw new Error('项目名称不能为空');
  const params: Record<string, unknown> = { id: projId };
  if (patch.name !== undefined) params.name = nextName;
  if (patch.description !== undefined) params.desc = patch.description;
  if (patch.workspacePath !== undefined) params.work_dir = patch.workspacePath;
  if (patch.stage !== undefined) params.stage = patch.stage;
  if (patch.stages !== undefined) params.stages_json = JSON.stringify(patch.stages);
  if (patch.extDirector !== undefined) params.ext_director = patch.extDirector;
  if (patch.sortOrder !== undefined) params.sort_order = patch.sortOrder;

  const updated: ProjectItem = {
    ...cur,
    name: nextName,
    description: patch.description ?? cur.description,
    stage: patch.stage !== undefined ? patch.stage : (cur.stage ?? ''),
    workspacePath: patch.workspacePath ?? cur.workspacePath,
    stages: patch.stages ? [...patch.stages] : cur.stages,
    extDirector: patch.extDirector !== undefined ? patch.extDirector : cur.extDirector,
    sortOrder: patch.sortOrder !== undefined ? patch.sortOrder : cur.sortOrder,
  };
  return { params, updated };
}

export function computeSortOrderDiff<T extends { id: number; sortOrder?: number }>(
  orderedIds: readonly number[],
  lookup: (id: number) => T | undefined,
): { nextOrder: Map<number, number>; changed: Array<{ id: number; sortOrder: number }> } {
  const nextOrder = new Map<number, number>();
  const changed: Array<{ id: number; sortOrder: number }> = [];
  orderedIds.forEach((id, idx) => {
    const item = lookup(id);
    if (!item) return;
    nextOrder.set(id, idx);
    if (item.sortOrder !== idx) {
      changed.push({ id, sortOrder: idx });
    }
  });
  return { nextOrder, changed };
}

export function buildFallbackManagerBot(
  projId: number,
  managerBotId: number,
  dmConvId?: number,
): BotItem {
  return normalizeBot({
    id: managerBotId,
    proj_id: projId,
    name: '一级项目管理',
    role: '一级项目管理',
    vendor: 'claude',
    model: '',
    perm_mode: 'default',
    is_manager: true,
    org_role: 'worker',
    sort_order: -1,
    dm_conv_id: dmConvId,
  });
}

export function buildCreatedBotItem(
  res: Record<string, unknown>,
  input: CreateBotInput,
): { created: BotItem; resolvedRoleId: number | null } {
  const resRoleId = Number(res?.role_id ?? res?.roleId ?? 0);
  const resolvedRoleId =
    resRoleId > 0 ? resRoleId : input.roleId && input.roleId > 0 ? input.roleId : null;
  const created = normalizeBot({
    ...res,
    proj_id: res.proj_id ?? input.projId,
    role_id: resolvedRoleId,
    group_id: res.group_id ?? input.groupId ?? null,
    name: res.name ?? input.name.trim(),
    role: res.role ?? input.role,
    vendor: res.vendor ?? input.vendor,
    model: res.model ?? input.model,
    effort: res.effort ?? input.reasoningTier ?? 'medium',
    perm_mode: res.perm_mode ?? input.permMode,
    service_tier: res.service_tier ?? input.serviceTier ?? '',
    pinned: res.pinned ?? input.pinned ?? false,
    avatar_json: res.avatar_json ?? input.avatarJson,
    dirs: (input.extraDirs ?? []).slice(0, 8),
  });
  return { created, resolvedRoleId };
}

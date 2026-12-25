import { VENDORS, type VendorId } from '../../gen/vendors.gen';
import { workspaceStore, type ProjectItem } from '../../stores/workspace.svelte';
import { parsePlushLookJson, type PlushLook } from '../common/plush-presets';

const VENDOR_SET: ReadonlySet<string> = new Set(VENDORS.map((v) => v.id));

function isVendorId(v: unknown): v is VendorId {
  return typeof v === 'string' && VENDOR_SET.has(v);
}

export interface ExportedBotEntry {
  name: string;
  groupName: string;
  vendor: VendorId;
  model: string;
  role?: string;
  reasoningTier?: string;
  permMode?: string;
  serviceTier?: string;
  extraDirs?: string[];
  isManager?: boolean;
  rolePrompt?: string;
  pinned?: boolean;
  plushLook?: PlushLook;
}

export interface ProjectStructurePayload {
  version: 1;
  projectName: string;
  managerBotName?: string;
  groups: string[];
  bots: ExportedBotEntry[];
}

export interface CopyProjectTeamOptions {
  srcProjId: number;
  name: string;
  workDir?: string;
  copyMemory: boolean;
}

export interface DeepCopyProjectOptions {
  srcProjId: number;
  name: string;
  workDir?: string;
}

export function exportProjectStructure(proj: ProjectItem): ProjectStructurePayload {
  const bots = workspaceStore.botsByProject(proj.id, true);
  const groups = workspaceStore.groupsByProject(proj.id);
  const groupNameById = new Map(groups.map((g) => [g.id, g.name]));
  const mgrBot = proj.managerBotId ? bots.find((b) => b.id === proj.managerBotId) : undefined;
  const groupSet = new Set<string>(groups.map((g) => g.name).filter(Boolean));

  return {
    version: 1,
    projectName: proj.name,
    ...(mgrBot ? { managerBotName: mgrBot.name } : {}),
    groups: Array.from(groupSet),
    bots: bots.map((b) => {
      const look = parsePlushLookJson(b.avatarJson);
      const rolePrompt = b.roleId ? workspaceStore.getRole(b.roleId)?.rolePrompt : undefined;
      const gName = (b.groupId ? groupNameById.get(b.groupId) : undefined) || '默认';
      const isManager = Boolean(b.isManager || (proj.managerBotId != null && b.id === proj.managerBotId));
      return {
        name: b.name,
        groupName: gName,
        vendor: b.vendor,
        model: b.model,
        ...(b.role ? { role: b.role } : {}),
        ...(b.reasoningTier ? { reasoningTier: b.reasoningTier } : {}),
        ...(b.permMode ? { permMode: b.permMode } : {}),
        ...(b.serviceTier ? { serviceTier: b.serviceTier } : {}),
        ...(b.extraDirs.length > 0 ? { extraDirs: [...b.extraDirs] } : {}),
        ...(isManager ? { isManager: true } : {}),
        ...(rolePrompt ? { rolePrompt } : {}),
        ...(b.pinned ? { pinned: true } : {}),
        ...(look ? { plushLook: look } : {}),
      };
    }),
  };
}

export function parseProjectStructureJson(raw: string): ProjectStructurePayload {
  const parsed: unknown = JSON.parse(raw);
  if (!parsed || typeof parsed !== 'object' || Array.isArray(parsed)) {
    throw new Error('JSON 根节点必须为对象');
  }
  const obj = parsed as Record<string, unknown>;
  const rawBots = Array.isArray(obj.bots) ? obj.bots : [];
  if (rawBots.length === 0) {
    throw new Error('人员结构中至少需要包含 1 个 Bot');
  }
  const bots: ExportedBotEntry[] = rawBots
    .filter((item): item is Record<string, unknown> => Boolean(item && typeof item === 'object'))
    .map((item) => {
      const vendor: VendorId = isVendorId(item.vendor) ? item.vendor : 'claude';
      const entry: ExportedBotEntry = {
        name: typeof item.name === 'string' && item.name.trim() ? item.name.trim() : 'Bot',
        groupName:
          typeof item.groupName === 'string' && item.groupName.trim()
            ? item.groupName.trim()
            : '默认',
        vendor,
        model: typeof item.model === 'string' ? item.model : '',
      };
      if (typeof item.role === 'string' && item.role.trim()) {
        entry.role = item.role.trim();
      }
      if (typeof item.reasoningTier === 'string' && item.reasoningTier.trim()) {
        entry.reasoningTier = item.reasoningTier.trim();
      }
      if (typeof item.permMode === 'string' && item.permMode.trim()) {
        entry.permMode = item.permMode.trim();
      }
      if (typeof item.serviceTier === 'string' && item.serviceTier.trim()) {
        entry.serviceTier = item.serviceTier.trim();
      }
      if (Array.isArray(item.extraDirs)) {
        const dirs = item.extraDirs
          .filter((d): d is string => typeof d === 'string' && d.trim().length > 0)
          .map((d) => d.trim())
          .slice(0, 8);
        if (dirs.length > 0) entry.extraDirs = dirs;
      }
      if (item.isManager === true) entry.isManager = true;
      if (typeof item.rolePrompt === 'string' && item.rolePrompt.trim()) {
        entry.rolePrompt = item.rolePrompt;
      }
      if (item.pinned === true) entry.pinned = true;
      if (item.plushLook && typeof item.plushLook === 'object') {
        entry.plushLook = item.plushLook as PlushLook;
      }
      return entry;
    });

  const groups = Array.isArray(obj.groups)
    ? Array.from(
        new Set(
          obj.groups
            .filter((g): g is string => typeof g === 'string')
            .map((g) => g.trim())
            .filter(Boolean),
        ),
      )
    : [];
  return {
    version: 1,
    projectName:
      typeof obj.projectName === 'string' && obj.projectName.trim()
        ? obj.projectName.trim()
        : '导入的项目',
    ...(typeof obj.managerBotName === 'string' && obj.managerBotName.trim()
      ? { managerBotName: obj.managerBotName.trim() }
      : {}),
    groups,
    bots,
  };
}

export async function createProjectFromStructure(
  payload: ProjectStructurePayload,
  overrideName?: string,
): Promise<number> {
  const name = (overrideName ?? '').trim() || payload.projectName || '新建项目';
  const proj = await workspaceStore.createProject({ name, description: '', workspacePath: '' });
  if (!proj.id) {
    throw new Error('后端未返回新建项目 ID');
  }

  const groupIdByName = new Map<string, number>();
  for (const existing of workspaceStore.groupsByProject(proj.id)) {
    if (existing.name && existing.id > 0) {
      groupIdByName.set(existing.name, existing.id);
    }
  }
  const uniqueGroups = Array.from(
    new Set(payload.groups.map((g) => g.trim()).filter((g) => g.length > 0)),
  );
  for (const grpName of uniqueGroups) {
    if (groupIdByName.has(grpName)) continue;
    try {
      const g = await workspaceStore.upsertGroup({ projId: proj.id, name: grpName });
      if (g.id > 0) groupIdByName.set(grpName, g.id);
    } catch {
      let existing = workspaceStore.groupsByProject(proj.id).find((g) => g.name === grpName);
      if (!existing) {
        await workspaceStore.loadSnapshot().catch(() => undefined);
        existing = workspaceStore.groupsByProject(proj.id).find((g) => g.name === grpName);
      }
      if (existing && existing.id > 0) {
        groupIdByName.set(grpName, existing.id);
      }
    }
  }

  let managerEntryIdx = -1;
  if (proj.managerBotId && proj.managerBotId > 0) {
    managerEntryIdx = payload.bots.findIndex((e) => e.isManager === true);
    if (managerEntryIdx < 0 && payload.managerBotName) {
      managerEntryIdx = payload.bots.findIndex((e) => e.name === payload.managerBotName);
    }
    if (managerEntryIdx < 0) {
      const autoMgrName = workspaceStore.getBot(proj.managerBotId)?.name ?? 'Manager';
      managerEntryIdx = payload.bots.findIndex(
        (e) => e.name.trim().toLowerCase() === autoMgrName.trim().toLowerCase(),
      );
    }
  }

  for (let i = 0; i < payload.bots.length; i++) {
    const entry = payload.bots[i]!;
    let roleId: number | null = null;
    if (entry.rolePrompt) {
      const roleRec = await workspaceStore.upsertRole({
        projId: proj.id,
        name: entry.name,
        rolePrompt: entry.rolePrompt,
      });
      roleId = roleRec.id || null;
    }
    const resolvedGroupId = groupIdByName.get(entry.groupName) ?? null;
    const avatarJson = JSON.stringify({
      ...(resolvedGroupId ? { group_id: resolvedGroupId } : {}),
      group_name: entry.groupName,
      pinned: Boolean(entry.pinned),
      ...(entry.plushLook ? { plush: entry.plushLook } : {}),
    });

    if (i === managerEntryIdx && proj.managerBotId && proj.managerBotId > 0) {
      await workspaceStore.updateBot(proj.managerBotId, {
        name: entry.name,
        role: entry.role ?? '管理',
        ...(roleId ? { roleId } : {}),
        groupId: resolvedGroupId,
        vendor: entry.vendor,
        model: entry.model,
        reasoningTier: entry.reasoningTier ?? 'medium',
        permMode: entry.permMode ?? 'default',
        ...(entry.serviceTier !== undefined ? { serviceTier: entry.serviceTier } : {}),
        pinned: Boolean(entry.pinned),
        avatarJson,
      });
      if (entry.extraDirs && entry.extraDirs.length > 0) {
        await workspaceStore.setBotExtraDirs(proj.managerBotId, entry.extraDirs);
      }
      continue;
    }

    await workspaceStore.createBot({
      projId: proj.id,
      name: entry.name,
      role: entry.role ?? '助手',
      roleId,
      groupId: resolvedGroupId,
      vendor: entry.vendor,
      model: entry.model,
      reasoningTier: entry.reasoningTier ?? 'medium',
      permMode: entry.permMode ?? 'default',
      ...(entry.serviceTier !== undefined ? { serviceTier: entry.serviceTier } : {}),
      pinned: Boolean(entry.pinned),
      avatarJson,
      ...(entry.extraDirs && entry.extraDirs.length > 0 ? { extraDirs: entry.extraDirs } : {}),
    });
  }

  await workspaceStore.loadSnapshot().catch(() => undefined);
  await workspaceStore.loadRoles(proj.id).catch(() => undefined);
  return proj.id;
}

export async function copyProjectTeam(opts: CopyProjectTeamOptions): Promise<number> {
  const trimmedName = opts.name.trim();
  if (!trimmedName) throw new Error('请输入新项目名称');
  const created = await workspaceStore.copyProjectTeam({
    srcProjId: opts.srcProjId,
    name: trimmedName,
    workDir: opts.workDir?.trim() ?? '',
    copyMemory: opts.copyMemory,
  });
  await workspaceStore.loadSnapshot().catch(() => undefined);
  if (created.id > 0) {
    await workspaceStore.loadRoles(created.id).catch(() => undefined);
  }
  return created.id;
}

export async function deepCopyProject(opts: DeepCopyProjectOptions): Promise<number> {
  const trimmedName = opts.name.trim();
  if (!trimmedName) throw new Error('请输入新项目名称');
  const created = await workspaceStore.deepCopyProject({
    srcProjId: opts.srcProjId,
    name: trimmedName,
    workDir: opts.workDir?.trim() ?? '',
    copyMemory: true,
  });
  await workspaceStore.loadSnapshot().catch(() => undefined);
  if (created.id > 0) {
    await workspaceStore.loadRoles(created.id).catch(() => undefined);
  }
  return created.id;
}

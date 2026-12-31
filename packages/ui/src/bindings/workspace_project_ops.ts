/**
 * Workspace project-copy, group-upsert, and remote-workspace RPC helpers
 * extracted from workspace.svelte.ts to keep every module <= 500L.
 */
import { rpcClient } from '../rpc/client';
import {
  buildBotUpdateDiffPayload,
  type BotUpdateDiffOptions,
} from '@botflow/core/state/workspace';
import {
  buildUpdateBotParams,
  isProjectDirectorBot,
  normalizeBot,
  normalizeGroup,
  normalizeProject,
  normalizeRole,
  type BotGroup,
  type BotItem,
  type BotOrgRole,
  type BotRole,
  type ProjectItem,
  type RemoteWorkspaceEntry,
} from './workspace_normalizers';
import { buildFallbackManagerBot } from './workspace_snapshot';

export async function fetchProjectRolesRpc(projId: number): Promise<BotRole[]> {
  const res = await rpcClient.call<Record<string, unknown>>('chat.role.list', { proj_id: projId });
  const rawList = Array.isArray(res)
    ? res
    : Array.isArray(res?.roles)
      ? res.roles
      : Array.isArray(res?.items)
        ? res.items
        : [];
  return (rawList as Record<string, unknown>[]).map(normalizeRole);
}

export async function upsertProjectRoleRpc(input: {
  id?: number;
  projId: number;
  name: string;
  rolePrompt: string;
}): Promise<BotRole> {
  const safeName = input.name.trim() || '自定义角色';
  const res = await rpcClient.call<Record<string, unknown>>('chat.role.upsert', {
    ...(input.id ? { id: input.id } : {}),
    proj_id: input.projId,
    name: safeName,
    role_prompt: input.rolePrompt,
  });
  return normalizeRole({
    ...res,
    id: res.id ?? input.id ?? 0,
    proj_id: res.proj_id ?? input.projId,
    name: res.name ?? safeName,
    role_prompt: res.role_prompt ?? input.rolePrompt,
  });
}

export async function updateBotRpcAndApply(
  botId: number,
  cur: BotItem,
  proj: ProjectItem | undefined,
  bots: readonly BotItem[],
  patch: Partial<BotItem>,
  opts?: BotUpdateDiffOptions & { diffOnly?: boolean },
): Promise<BotItem[] | null> {
  const isDirector = isProjectDirectorBot(proj, cur) || cur.isManager;
  if (isDirector && patch.hidden === true) {
    throw new Error('一级项目管理禁止隐藏');
  }
  if (patch.orgRole === 'foreman' && (isDirector || cur.ephemeral)) {
    throw new Error('一级项目管理或临时分身不可设为二级管理');
  }
  const useDiff = Boolean(opts?.diffOnly || opts?.tier1Only);
  let payload: Record<string, unknown>;
  if (useDiff) {
    const diff = buildBotUpdateDiffPayload(botId, cur, patch, opts);
    if (!diff.hasChanges) return null;
    payload = diff.payload;
  } else {
    payload = buildUpdateBotParams(botId, patch);
  }
  await rpcClient.call('chat.bot.update', payload);
  const idx = bots.findIndex((b) => b.id === botId);
  if (idx < 0) return null;
  let nextBot: BotItem = { ...bots[idx], ...patch };
  if (patch.parentBotUid !== undefined) {
    const nextParentUid = patch.parentBotUid.trim();
    const parentMatch = nextParentUid
      ? bots.find((b) => b.projId === cur.projId && b.botUid?.trim() === nextParentUid)
      : undefined;
    nextBot = { ...nextBot, parentBotUid: nextParentUid, parentBotId: parentMatch?.id ?? null };
  }
  const next = bots.slice();
  next[idx] = nextBot;
  return next;
}

export async function syncProjectManagerBotsRpc(
  created: ProjectItem,
  dmConvId: number | undefined,
  existingBots: readonly BotItem[],
): Promise<BotItem[]> {
  let nextBots = [...existingBots];
  let synced = false;
  try {
    const botRes = await rpcClient.call<{ items?: Record<string, unknown>[]; bots?: Record<string, unknown>[] }>(
      'chat.bot.list',
      { proj_id: created.id, include_hidden: true },
    );
    const rawList = Array.isArray(botRes?.items)
      ? botRes.items
      : Array.isArray(botRes?.bots)
        ? botRes.bots
        : [];
    if (rawList.length > 0) {
      const existingPerm = new Map(existingBots.map((b) => [b.id, b.permMode]));
      const nextProjBots = rawList.map((raw) => {
        const norm = normalizeBot(raw, existingPerm.get(Number(raw.id ?? raw.bot_id ?? 0)));
        return norm.id === created.managerBotId
          ? { ...norm, isManager: true, orgRole: 'worker' as BotOrgRole }
          : norm;
      });
      nextBots = [...existingBots.filter((b) => b.projId !== created.id), ...nextProjBots];
      synced = nextProjBots.some((b) => b.id === created.managerBotId);
    }
  } catch (err) {
    // Fallback below ensures Tier-1 Bot is visible even if bot.list fails transiently.
    void err;
  }
  if (!synced && created.managerBotId && !nextBots.some((b) => b.id === created.managerBotId)) {
    nextBots = [...nextBots, buildFallbackManagerBot(created.id, created.managerBotId, dmConvId)];
  }
  return nextBots;
}

export async function copyProjectTeamRpc(input: {
  srcProjId: number;
  name: string;
  workDir: string;
  copyMemory?: boolean;
}): Promise<ProjectItem> {
  const res = await rpcClient.call<Record<string, unknown>>('chat.proj.copy_team', {
    src_id: input.srcProjId,
    name: input.name.trim(),
    work_dir: input.workDir.trim(),
    copy_memory: Boolean(input.copyMemory),
  });
  return normalizeProject({
    ...res,
    name: res.name ?? input.name.trim(),
    work_dir: res.work_dir ?? input.workDir.trim(),
  });
}

export async function deepCopyProjectRpc(input: {
  srcProjId: number;
  name: string;
  workDir: string;
  copyMemory?: boolean;
}): Promise<ProjectItem> {
  const res = await rpcClient.call<Record<string, unknown>>('chat.proj.deep_copy', {
    src_id: input.srcProjId,
    name: input.name.trim(),
    work_dir: input.workDir.trim(),
    copy_memory: input.copyMemory ?? true,
  });
  return normalizeProject({
    ...res,
    name: res.name ?? input.name.trim(),
    work_dir: res.work_dir ?? input.workDir.trim(),
  });
}

export async function upsertGroupRpc(input: {
  id?: number;
  projId: number;
  name: string;
}): Promise<BotGroup> {
  const trimmed = input.name.trim();
  if (!trimmed) {
    throw new Error('分组名称不能为空');
  }
  const res = await rpcClient.call<Record<string, unknown>>('chat.group.upsert', {
    id: input.id ?? 0,
    proj_id: input.projId,
    name: trimmed,
  });
  return normalizeGroup({
    ...res,
    id: res.id ?? input.id ?? Date.now(),
    proj_id: res.proj_id ?? input.projId,
    name: res.name ?? trimmed,
  });
}

export async function fetchRemoteWorkspaceRpc(
  deviceId: string,
  projId: number,
  resolvedUid: string,
): Promise<RemoteWorkspaceEntry> {
  const res = await rpcClient.call<{ local_work_dir?: string; path?: string }>('dev.workspace.get', {
    proj_uid: resolvedUid,
    device_id: deviceId,
  });
  return {
    deviceId,
    projId,
    projUid: resolvedUid,
    path: String(res.local_work_dir ?? res.path ?? ''),
  };
}

export async function saveRemoteWorkspaceRpc(
  deviceId: string,
  projId: number,
  localWorkDir: string,
  resolvedUid: string,
): Promise<RemoteWorkspaceEntry> {
  await rpcClient.call('dev.workspace.set', {
    proj_uid: resolvedUid,
    device_id: deviceId,
    local_work_dir: localWorkDir,
  });
  return { deviceId, projId, projUid: resolvedUid, path: localWorkDir };
}

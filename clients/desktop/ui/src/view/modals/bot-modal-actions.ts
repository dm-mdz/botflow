import type { VendorId } from '../../gen/vendors.gen';
import { rpcClient } from '../../rpc/client';
import { buildLiveVendorCatalogForDevice, catalogStore } from '../../stores/catalog.svelte';
import { clusterStore } from '../../stores/cluster.svelte';
import { workspaceStore, type BotGroup, type BotItem } from '../../stores/workspace.svelte';
import {
  normalizeModelTierSelection,
  type CodexServiceTier,
} from '../chat/composer-selection';
import { parsePlushLookJson, type PlushLook } from '../common/plush-presets';
import { clonePlushLook, defaultPlushLookFor } from '../common/plush-catalog';

export interface BotModalInitDraft {
  name: string;
  role: string;
  targetProjId: number;
  groupId: string;
  vendor: VendorId;
  model: string;
  reasoningTier: string;
  permMode: string;
  serviceTier: CodexServiceTier;
  rolePrompt: string;
  pinned: boolean;
  extraDirs: string[];
  draftLook: PlushLook;
  vaultFillTerm: boolean;
  vaultFillBrowser: boolean;
}

export function buildBotModalInitDraft(
  isEdit: boolean,
  editingBot: BotItem | null,
  initialProjId: number,
): BotModalInitDraft {
  const initVendor: VendorId = isEdit && editingBot ? editingBot.vendor : 'agy';
  const initProj = isEdit && editingBot ? editingBot.projId : initialProjId;
  const vMeta = buildLiveVendorCatalogForDevice(isEdit ? editingBot?.execDeviceId : undefined).find(
    (v) => v.id === initVendor,
  );
  const norm = normalizeModelTierSelection({
    vendor: initVendor,
    model: isEdit && editingBot ? editingBot.model : (vMeta?.defaultModel ?? ''),
    tier: isEdit && editingBot ? editingBot.reasoningTier : (vMeta?.defaultTier ?? 'medium'),
    meta: vMeta,
  });
  const linkedRole =
    isEdit && editingBot?.roleId ? workspaceStore.getRole(editingBot.roleId) : undefined;
  const savedLook = isEdit && editingBot ? parsePlushLookJson(editingBot.avatarJson) : null;
  return {
    name: isEdit && editingBot ? editingBot.name : '',
    role: isEdit && editingBot ? editingBot.role : '',
    targetProjId: initProj,
    groupId: isEdit && editingBot?.groupId ? String(editingBot.groupId) : '',
    vendor: initVendor,
    model: norm.model,
    reasoningTier: norm.tier,
    permMode: catalogStore.resolvePreservedPermMode(
      initVendor,
      isEdit && editingBot ? editingBot.permMode : undefined,
    ),
    serviceTier:
      isEdit && editingBot?.vendor === 'codex'
        ? ((editingBot.serviceTier as CodexServiceTier) ?? '')
        : '',
    rolePrompt: linkedRole?.rolePrompt ?? '',
    pinned: isEdit && editingBot ? Boolean(editingBot.pinned) : false,
    extraDirs: isEdit && editingBot ? [...editingBot.extraDirs] : [],
    draftLook: savedLook
      ? clonePlushLook(savedLook)
      : defaultPlushLookFor(isEdit && editingBot ? editingBot.name : 'Bot', initVendor),
    vaultFillTerm: isEdit && editingBot ? Boolean(editingBot.vaultFillTerm) : false,
    vaultFillBrowser: isEdit && editingBot ? Boolean(editingBot.vaultFillBrowser) : false,
  };
}

export interface SaveBotInput {
  mode: 'create' | 'edit';
  projId: number;
  bot: BotItem | null;
  name: string;
  role: string;
  groupId: string;
  projectGroups: readonly BotGroup[];
  vendor: VendorId;
  model: string;
  reasoningTier?: string;
  fallbackModel: string;
  permMode: string;
  serviceTier?: CodexServiceTier;
  rolePrompt: string;
  pinned: boolean;
  look: PlushLook;
  extraDirs: string[];
  supportsExtraDirs: boolean;
  vaultFillTerm?: boolean;
  vaultFillBrowser?: boolean;
}

export function parsePlushStyleJson(
  rawText: string,
  fallback: PlushLook,
): { ok: true; look: PlushLook } | { ok: false; error: string } {
  try {
    const parsed: unknown = JSON.parse(rawText);
    if (typeof parsed !== 'object' || parsed === null || Array.isArray(parsed)) {
      return { ok: false, error: 'Bot 样式文件必须是 JSON 对象' };
    }
    const obj = parsed as Record<string, unknown>;
    const src =
      typeof obj.plush === 'object' && obj.plush !== null && !Array.isArray(obj.plush)
        ? (obj.plush as Record<string, unknown>)
        : obj;
    return {
      ok: true,
      look: {
        ...fallback,
        ...(typeof src.shape === 'string' ? { shape: src.shape as PlushLook['shape'] } : {}),
        ...(typeof src.color === 'string' ? { color: src.color } : {}),
        ...(typeof src.eyes === 'string' ? { eyes: src.eyes as PlushLook['eyes'] } : {}),
        ...(src.eyewear === null || src.eyewear === 'round' || src.eyewear === 'square'
          ? { eyewear: src.eyewear }
          : {}),
        ...(Array.isArray(src.accessories)
          ? { accessories: src.accessories as PlushLook['accessories'] }
          : {}),
        ...(src.accessoryColors && typeof src.accessoryColors === 'object'
          ? {
              accessoryColors: {
                ...fallback.accessoryColors,
                ...(src.accessoryColors as PlushLook['accessoryColors']),
              },
            }
          : {}),
      },
    };
  } catch {
    return { ok: false, error: 'Bot 样式 JSON 解析失败' };
  }
}

export async function saveBotWithPlush(input: SaveBotInput): Promise<number> {
  const trimmedName = input.name.trim();
  const numGroupId = input.groupId ? Number(input.groupId) : null;
  const selectedGroup =
    numGroupId && Number.isFinite(numGroupId)
      ? input.projectGroups.find((g) => g.id === numGroupId)
      : undefined;

  const avatarJson = JSON.stringify({
    ...(selectedGroup ? { group_id: selectedGroup.id, group_name: selectedGroup.name } : {}),
    pinned: input.pinned,
    plush: input.look,
  });

  let resolvedRoleId: number | null =
    input.mode === 'edit' && input.bot?.roleId ? input.bot.roleId : null;
  const trimmedPrompt = input.rolePrompt.trim();
  if (trimmedPrompt.length > 0) {
    const roleRec = await workspaceStore.upsertRole({
      ...(resolvedRoleId ? { id: resolvedRoleId } : {}),
      projId: input.projId,
      name: trimmedName,
      rolePrompt: trimmedPrompt,
    });
    if (roleRec.id > 0) resolvedRoleId = roleRec.id;
  } else if (input.mode === 'edit' && resolvedRoleId) {
    const roleRec = await workspaceStore.upsertRole({
      id: resolvedRoleId,
      projId: input.projId,
      name: trimmedName,
      rolePrompt: '',
    });
    if (roleRec.id > 0) resolvedRoleId = roleRec.id;
  }

  const resolvedServiceTier: CodexServiceTier =
    input.vendor === 'codex' ? (input.serviceTier ?? '') : '';
  const resolvedModel = input.model.trim() || input.fallbackModel;
  const resolvedTier = input.reasoningTier?.trim() || 'medium';
  const cleanedExtraDirs = input.supportsExtraDirs
    ? input.extraDirs.map((d) => d.trim()).filter(Boolean).slice(0, 8)
    : [];

  if (input.mode === 'create') {
    const created = await workspaceStore.createBot({
      projId: input.projId,
      name: trimmedName,
      role: input.role.trim() || '助手',
      roleId: resolvedRoleId,
      groupId: selectedGroup?.id ?? null,
      vendor: input.vendor,
      model: resolvedModel,
      reasoningTier: resolvedTier,
      permMode: input.permMode || 'default',
      serviceTier: resolvedServiceTier,
      pinned: input.pinned,
      avatarJson,
      extraDirs: cleanedExtraDirs,
      ...(input.vaultFillTerm !== undefined ? { vaultFillTerm: input.vaultFillTerm } : {}),
      ...(input.vaultFillBrowser !== undefined ? { vaultFillBrowser: input.vaultFillBrowser } : {}),
    });
    return created.id;
  }

  if (input.bot) {
    await workspaceStore.updateBot(input.bot.id, {
      name: trimmedName,
      role: input.role.trim(),
      roleId: resolvedRoleId,
      groupId: selectedGroup?.id ?? null,
      vendor: input.vendor,
      model: resolvedModel,
      reasoningTier: resolvedTier,
      permMode: input.permMode || input.bot.permMode,
      serviceTier: resolvedServiceTier,
      pinned: input.pinned,
      avatarJson,
      ...(input.vaultFillTerm !== undefined ? { vaultFillTerm: input.vaultFillTerm } : {}),
      ...(input.vaultFillBrowser !== undefined ? { vaultFillBrowser: input.vaultFillBrowser } : {}),
    });
    if (input.supportsExtraDirs) {
      await workspaceStore.setBotExtraDirs(input.bot.id, cleanedExtraDirs);
    }
    return input.bot.id;
  }
  return 0;
}

export async function deleteBotSafe(bot: BotItem): Promise<void> {
  await workspaceStore.deleteBot(bot.id);
}

export function resolveBotWorkDirTarget(bot: BotItem | null): {
  botUid: string;
  deviceId: string;
  isLocalDevice: boolean;
} {
  const localDev = clusterStore.status.localDeviceId || '';
  const deviceId = bot?.execDeviceId?.trim() || localDev;
  const isLocalDevice = !deviceId || !localDev || deviceId === localDev;
  const botUid = bot?.botUid?.trim() || (bot?.id ? String(bot.id) : '');
  return { botUid, deviceId, isLocalDevice };
}

export async function fetchBotWorkDir(
  bot: BotItem,
): Promise<{ localWorkDir: string; pathExists: boolean }> {
  const { botUid, deviceId } = resolveBotWorkDirTarget(bot);
  if (!botUid) return { localWorkDir: '', pathExists: false };
  const res = await rpcClient.call<{
    local_work_dir?: string;
    path_exists?: boolean;
    exists?: boolean;
  }>('dev.bot_work_dir.get', {
    bot_uid: botUid,
    ...(deviceId ? { device_id: deviceId } : {}),
  });
  return {
    localWorkDir: String(res?.local_work_dir ?? ''),
    pathExists: Boolean(res?.path_exists ?? res?.exists),
  };
}

export async function saveBotWorkDir(
  bot: BotItem | null,
  botId: number,
  localWorkDir: string,
): Promise<{ localWorkDir: string; pathExists: boolean }> {
  const resolvedBot = bot ?? workspaceStore.getBot(botId) ?? null;
  const { botUid, deviceId } = resolveBotWorkDirTarget(resolvedBot);
  const uid = botUid || (botId > 0 ? String(botId) : '');
  if (!uid) return { localWorkDir: '', pathExists: false };
  const res = await rpcClient.call<{
    local_work_dir?: string;
    path_exists?: boolean;
    exists?: boolean;
  }>('dev.bot_work_dir.set', {
    bot_uid: uid,
    ...(deviceId ? { device_id: deviceId } : {}),
    local_work_dir: localWorkDir.trim(),
  });
  return {
    localWorkDir: String(res?.local_work_dir ?? localWorkDir.trim()),
    pathExists: Boolean(res?.path_exists ?? res?.exists),
  };
}

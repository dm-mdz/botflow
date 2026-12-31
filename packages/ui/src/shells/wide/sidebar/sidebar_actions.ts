import { BF_ERRORS } from '@botflow/core/protocol';
import { t } from '../../../lib/i18n/index.svelte';
import { isRpcError } from '../../../bindings/actions/rpc_error_helper';
import { chatStore, type ConversationItem } from '../../../bindings/chat.svelte';
import { workspaceStore, type BotItem, type ProjectItem } from '../../../bindings/workspace.svelte';

export async function deleteBotFromSidebar(
  bot: BotItem,
  onError?: (msg: string) => void,
): Promise<boolean> {
  try {
    await workspaceStore.deleteBot(bot.id);
    return true;
  } catch (err) {
    onError?.(err instanceof Error ? err.message : `删除 Bot「${bot.name}」失败`);
    return false;
  }
}

export async function renameProjectGroup(
  projId: number,
  oldName: string,
  newName: string,
): Promise<void> {
  const trimmed = newName.trim();
  if (!trimmed || trimmed === oldName) return;
  for (const grp of workspaceStore.groupsByProject(projId)) {
    if (grp.name === oldName) {
      await workspaceStore.upsertGroup({ id: grp.id, projId, name: trimmed }).catch(() => undefined);
    }
  }
}

export async function deleteProjectGroup(
  projId: number,
  groupName: string,
  onError?: (msg: string) => void,
): Promise<boolean> {
  const matched = workspaceStore.groupsByProject(projId).filter((grp) => grp.name === groupName);
  try {
    await Promise.all(matched.map((grp) => workspaceStore.deleteGroup(grp.id)));
    return true;
  } catch (err) {
    onError?.(err instanceof Error ? err.message : `删除分组「${groupName}」失败`);
    return false;
  }
}

export async function dissolveGroupConv(
  conv: ConversationItem,
  onError?: (msg: string) => void,
): Promise<boolean> {
  try {
    await chatStore.dissolveConversation(conv.id);
    return true;
  } catch (err) {
    onError?.(err instanceof Error ? err.message : `解散群聊「${conv.title}」失败`);
    return false;
  }
}

export async function forkSingleBot(bot: BotItem): Promise<BotItem> {
  const created = await workspaceStore.createBot({
    projId: bot.projId,
    name: `${bot.name}（分叉）`,
    role: bot.role,
    roleId: null,
    groupId: bot.groupId,
    vendor: bot.vendor,
    model: bot.model,
    reasoningTier: bot.reasoningTier,
    permMode: bot.permMode,
    serviceTier: bot.serviceTier,
    avatarJson: bot.avatarJson,
    extraDirs: bot.extraDirs,
    forkFromBotId: bot.id,
  });
  await workspaceStore.loadRoles(bot.projId).catch(() => undefined);
  return created;
}

export async function archiveSidebarProject(
  proj: ProjectItem,
  archived: boolean,
): Promise<string | null> {
  try {
    await workspaceStore.archiveProject(proj.id, archived);
    return null;
  } catch (err) {
    const fallback = archived ? t('归档项目失败') : t('恢复项目失败');
    return err instanceof Error ? err.message : fallback;
  }
}

export async function forkSidebarBot(target: BotItem): Promise<string | null> {
  try {
    await forkSingleBot(target);
    return null;
  } catch (err) {
    return err instanceof Error ? err.message : t('分叉 Bot 失败');
  }
}

export async function spawnSidebarWorker(target: BotItem): Promise<string | null> {
  try {
    await workspaceStore.spawnWorker(target);
    return null;
  } catch (err) {
    if (isRpcError(err) && err.code === BF_ERRORS.BF_CHAT_E_WORKER_QUOTA) {
      return t('当前项目活跃临时分身已达上限 7 个，请先收缩其他分身后再派生');
    }
    return err instanceof Error && err.message ? err.message : t('派生临时分身失败');
  }
}

export async function retireSidebarWorker(target: BotItem): Promise<string | null> {
  try {
    await workspaceStore.retireWorker(target.id, 'manual_ui');
    return null;
  } catch (err) {
    if (isRpcError(err) && err.code === BF_ERRORS.BF_CHAT_E_WORKER_BUSY) {
      return t('该分身仍在执行中或有待发消息，请等待完成后再收缩');
    }
    return err instanceof Error && err.message ? err.message : t('归档收缩失败');
  }
}

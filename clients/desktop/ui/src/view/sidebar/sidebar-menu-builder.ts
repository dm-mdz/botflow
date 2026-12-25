import { copyTextToClipboard } from '../../lib/clipboard';
import { t } from '../../lib/i18n/index.svelte';
import { chatStore, type ConversationItem } from '../../stores/chat.svelte';
import { isHumanDirectConv } from '../../stores/chat_conv_ops';
import {
  isForemanBot,
  isProjectDirectorBot,
  resolveParentForemanUid,
} from '../../stores/org-role-policy';
import { tasksStore } from '../../stores/tasks.svelte';
import {
  workspaceStore,
  type BotItem,
  type BotOrgRole,
} from '../../stores/workspace.svelte';
import type { ContextMenuItem } from '../common/context-menu-types';
import {
  deleteBotFromSidebar,
  deleteProjectGroup,
  dissolveGroupConv,
  renameProjectGroup,
} from './sidebar-actions';

export { deleteBotFromSidebar, deleteProjectGroup, dissolveGroupConv, renameProjectGroup };

export function buildQuickAddMenuItems(
  projId: number | null,
  onCreateBot?: (projId: number | null) => void,
  onCreateGroup?: (projId: number | null) => void,
): ContextMenuItem[] {
  return [
    {
      id: 'quick-add-bot',
      label: t('新建 Bot'),
      icon: 'bot',
      onClick: () => onCreateBot?.(projId),
    },
    {
      id: 'quick-add-group',
      label: t('新建分组 / 群聊'),
      icon: 'users',
      onClick: () => onCreateGroup?.(projId),
    },
  ];
}

export function attachSidebarResize(
  ev: PointerEvent,
  startWidth: number,
  onResize: (w: number) => void,
  onDone: () => void,
): void {
  ev.preventDefault();
  const startX = ev.clientX;
  const onMove = (m: PointerEvent): void => onResize(startWidth + (m.clientX - startX));
  const onUp = (): void => {
    window.removeEventListener('pointermove', onMove);
    window.removeEventListener('pointerup', onUp);
    onDone();
  };
  window.addEventListener('pointermove', onMove);
  window.addEventListener('pointerup', onUp);
}

export interface SidebarBotBuckets {
  allBots: BotItem[];
  managerBot: BotItem | null;
  hiddenBots: BotItem[];
  pinnedBots: BotItem[];
  regularBots: BotItem[];
  groupNames: string[];
}

const EMPTY_BUCKETS: SidebarBotBuckets = {
  allBots: [],
  managerBot: null,
  hiddenBots: [],
  pinnedBots: [],
  regularBots: [],
  groupNames: [],
};

export function resolveBotGroupName(projId: number, bot: BotItem): string {
  if (bot.groupId) {
    const grp = workspaceStore.groupsByProject(projId).find((g) => g.id === bot.groupId);
    if (grp?.name) return grp.name;
  }
  return '默认';
}

export function findDirectConvId(projId: number, botId: number): number | null {
  const bot = workspaceStore.getBot(botId);
  if (bot?.dmConvId && bot.dmConvId > 0) {
    const direct = chatStore.getConversation(bot.dmConvId);
    if (!direct || isHumanDirectConv(direct)) return bot.dmConvId;
  }
  const conv = chatStore
    .conversationsByProject(projId)
    .find((c) => isHumanDirectConv(c) && c.memberBotIds.includes(botId));
  return conv?.id ?? null;
}

export function markBotAndConvRead(projId: number, botId: number): void {
  const convId = findDirectConvId(projId, botId);
  if (convId && convId > 0) chatStore.markConversationRead(convId);
}

export async function moveBotToGroup(
  projId: number,
  bot: BotItem,
  targetGroupName: string,
): Promise<void> {
  if (targetGroupName === '默认') {
    await workspaceStore.updateBot(bot.id, { groupId: null }).catch(() => undefined);
    return;
  }
  let grp = workspaceStore.groupsByProject(projId).find((g) => g.name === targetGroupName);
  if (!grp) {
    grp = await workspaceStore.upsertGroup({ projId, name: targetGroupName }).catch(() => undefined);
  }
  if (grp) {
    await workspaceStore.updateBot(bot.id, { groupId: grp.id }).catch(() => undefined);
  }
}

export interface BotMenuContext {
  projId: number;
  bot: BotItem;
  isManager: boolean;
  groupNames: readonly string[];
  onCreateGroup?: (projId: number | null) => void;
  onEditBot?: (bot: BotItem) => void;
  onForkBot?: (bot: BotItem) => void;
  onSpawnWorker?: (bot: BotItem) => void;
  onRetireWorker?: (bot: BotItem) => void;
  onSwitchSession?: (bot: BotItem) => void;
  onSetOrgRole?: (bot: BotItem, nextRole: BotOrgRole) => void;
  onRequestPause: (bot: BotItem) => void;
  onError?: (msg: string) => void;
}

export function resolveBotParentForemanUid(
  bot: BotItem,
  foremen: readonly BotItem[],
): string {
  return resolveParentForemanUid(bot, foremen);
}

export function buildBotMenuItems(ctx: BotMenuContext): ContextMenuItem[] {
  const { projId, bot, isManager, groupNames } = ctx;
  const proj = workspaceStore.getProject(projId);
  const isEphemeral = Boolean(bot.ephemeral);
  const isDirector = proj?.managerBotId
    ? isProjectDirectorBot(proj, bot)
    : Boolean(isManager && !isEphemeral);
  const isForeman = !isDirector && isForemanBot(proj, bot);
  const pinned = bot.pinned;
  const paused = tasksStore.isScopePaused('bot', bot.id);
  const currentGroupName = resolveBotGroupName(projId, bot);
  const moveChoices = Array.from(new Set(['默认', ...groupNames]));

  const foremen = !isDirector && !isForeman && !isEphemeral
    ? workspaceStore
        .botsByProject(projId, false)
        .filter((b) => isForemanBot(proj, b))
        .sort((a, b) => a.sortOrder - b.sortOrder || a.id - b.id)
    : [];
  const currentParentUid = resolveBotParentForemanUid(bot, foremen);
  const foremanMoveItems: ContextMenuItem[] =
    foremen.length > 0
      ? [
          ...foremen.map((f) => ({
            id: `move-to-foreman-${f.id}`,
            label: t('归属：{name}', { name: f.name }),
            checked: Boolean(f.botUid?.trim() && currentParentUid === f.botUid.trim()),
            onClick: () => {
              const uid = f.botUid?.trim() ?? '';
              if (!uid) return;
              void workspaceStore.updateBot(bot.id, { parentBotUid: uid }).catch((err) => {
                ctx.onError?.(err instanceof Error ? err.message : t('更新归属失败'));
              });
            },
          })),
          {
            id: 'move-to-project-direct',
            label: t('项目直属'),
            checked: currentParentUid === '',
            onClick: () => {
              const patch: Partial<BotItem> =
                bot.groupId !== null ? { parentBotUid: '', groupId: null } : { parentBotUid: '' };
              void workspaceStore.updateBot(bot.id, patch).catch((err) => {
                ctx.onError?.(err instanceof Error ? err.message : t('更新归属失败'));
              });
            },
          },
          { id: 'move-foreman-div', divider: true },
        ]
      : [];

  const moveChildren: ContextMenuItem[] = [
    ...foremanMoveItems,
    ...moveChoices.map((gname) => ({
      id: `move-to-${gname}`,
      label: gname === '默认' ? t('默认') : gname,
      checked: currentGroupName === gname,
      onClick: () => void moveBotToGroup(projId, bot, gname),
    })),
    { id: 'move-div', divider: true },
    {
      id: 'move-new-group',
      label: t('+ 新建分组…'),
      onClick: () => ctx.onCreateGroup?.(projId),
    },
  ];

  const tailItems: ContextMenuItem[] = isDirector
    ? []
    : isEphemeral
      ? [
          { id: 'div-2', divider: true },
          {
            id: 'retire-worker',
            label: t('归档收缩'),
            icon: 'archive',
            onClick: () => ctx.onRetireWorker?.(bot),
          },
          {
            id: 'delete-bot',
            label: t('删除'),
            icon: 'trash',
            danger: true,
            onClick: () => void deleteBotFromSidebar(bot, ctx.onError),
          },
        ]
      : [
          { id: 'div-2', divider: true },
          {
            id: 'hide-bot',
            label: t('从侧栏隐藏'),
            icon: 'eye-off',
            onClick: () => {
              void workspaceStore.updateBot(bot.id, { hidden: true }).catch((err) => {
                ctx.onError?.(err instanceof Error ? err.message : '隐藏 Bot 失败');
              });
            },
          },
          {
            id: 'delete-bot',
            label: t('删除'),
            icon: 'trash',
            danger: true,
            onClick: () => void deleteBotFromSidebar(bot, ctx.onError),
          },
        ];

  return [
    {
      id: 'toggle-pin',
      label: pinned ? t('取消置顶') : t('置顶'),
      icon: 'pin',
      onClick: () => {
        void workspaceStore.updateBot(bot.id, { pinned: !pinned }).catch((err) => {
          ctx.onError?.(err instanceof Error ? err.message : '置顶更新失败');
        });
      },
    },
    ...(!isDirector
      ? [{ id: 'move-to', label: t('移至'), icon: 'layers' as const, children: moveChildren }]
      : []),
    {
      id: 'mark-read',
      label: t('标为已读'),
      icon: 'check',
      onClick: () => markBotAndConvRead(projId, bot.id),
    },
    {
      id: 'new-group',
      label: t('新建群聊'),
      icon: 'users',
      onClick: () => ctx.onCreateGroup?.(projId),
    },
    { id: 'div-1', divider: true },
    { id: 'edit-bot', label: t('修改 Bot'), icon: 'pencil', onClick: () => ctx.onEditBot?.(bot) },
    {
      id: 'switch-session',
      label: t('更换 Session'),
      icon: 'refresh',
      onClick: () => ctx.onSwitchSession?.(bot),
    },
    { id: 'fork-bot', label: t('分叉 Bot'), icon: 'copy', onClick: () => ctx.onForkBot?.(bot) },
    ...(!isEphemeral
      ? [
          {
            id: 'spawn-worker',
            label: t('派生临时分身'),
            icon: 'bot' as const,
            onClick: () => ctx.onSpawnWorker?.(bot),
          },
        ]
      : []),
    paused
      ? {
          id: 'resume-bot',
          label: t('恢复'),
          icon: 'sparkles',
          onClick: () => void tasksStore.resumeScope('bot', bot.id).catch(() => undefined),
        }
      : {
          id: 'pause-bot',
          label: t('暂停…'),
          icon: 'pause',
          onClick: () => ctx.onRequestPause(bot),
        },
    ...(!isDirector && !isEphemeral
      ? [
          {
            id: 'toggle-foreman',
            label: isForeman ? t('取消二级管理') : t('设为二级管理'),
            icon: 'shield' as const,
            checked: isForeman,
            onClick: () => {
              const nextRole: BotOrgRole = isForeman ? 'worker' : 'foreman';
              if (ctx.onSetOrgRole) {
                ctx.onSetOrgRole(bot, nextRole);
              } else {
                void workspaceStore.setBotOrgRole(bot.id, nextRole).catch((err) => {
                  ctx.onError?.(err instanceof Error ? err.message : t('更新二级管理角色失败'));
                });
              }
            },
          },
        ]
      : []),
    {
      id: 'copy-conv-id',
      label: t('复制对话ID'),
      icon: 'copy',
      onClick: () => {
        const cid = findDirectConvId(projId, bot.id) ?? bot.id;
        void copyTextToClipboard(String(cid));
      },
    },
    ...tailItems,
  ];
}

export function buildGroupConvMenuItems(
  conv: ConversationItem,
  _groupNames: readonly string[],
  onOpenGroupInfo: (conv: ConversationItem) => void,
  onError?: (msg: string) => void,
): ContextMenuItem[] {
  const pinned = conv.pinned;
  return [
    {
      id: 'conv-pin',
      label: pinned ? t('取消置顶') : t('置顶'),
      onClick: () => {
        void chatStore.updateConversation(conv.id, { pinned: !pinned }).catch(() => undefined);
      },
    },
    {
      id: 'conv-read',
      label: t('已读'),
      onClick: () => chatStore.markConversationRead(conv.id),
    },
    { id: 'conv-members', label: t('管理群成员'), onClick: () => onOpenGroupInfo(conv) },
    { id: 'conv-rename', label: t('重命名群聊'), onClick: () => onOpenGroupInfo(conv) },
    {
      id: 'conv-copy-id',
      label: t('复制群聊ID'),
      onClick: () => void copyTextToClipboard(String(conv.id)),
    },
    { id: 'div-conv', divider: true },
    {
      id: 'conv-dissolve',
      label: t('解散群聊'),
      danger: true,
      onClick: () => void dissolveGroupConv(conv, onError),
    },
  ];
}

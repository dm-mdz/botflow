import { untrack } from 'svelte';
import type { VendorId } from '../../gen/vendors.gen';
import { chatStore, type ConversationItem, type MessageDeliveryMode } from '../../stores/chat.svelte';
import { formatRpcError, isPrimaryUnreachableError } from '../../rpc/error-format';
import { controlPrimaryRedirector } from '../../stores/control_primary_redirector.svelte';
import { presenceStore } from '../../stores/presence.svelte';
import { routerStore, type WorkbenchTab } from '../../stores/router.svelte';
import { streamStore } from '../../stores/stream.svelte';
import { tasksStore } from '../../stores/tasks.svelte';
import { workspaceStore, type BotItem } from '../../stores/workspace.svelte';
import {
  buildUnifiedBotTimeline,
  findConvMember,
  resolveConvPeerMember,
  resolveBotPerspectiveBadge,
  resolveCrossProjectSenderName,
  pickOldestLoadMoreConvIds,
  type BotPerspectiveBadge,
} from './bot-perspective-timeline';
import {
  hasBotModelSelectionChanges,
  sendConvMessage,
  syncBotModelSelection,
} from './chat-actions';
import {
  buildConvTimeline,
  type ChatTimelineMsg,
} from './chat-timeline-merge';
import type { ComposerAttachmentItem } from './composer-attachments';

export {
  buildUnifiedBotTimeline,
  findConvMember,
  pickOldestLoadMoreConvIds,
  resolveBotPerspectiveBadge,
  resolveConvPeerMember,
  resolveCrossProjectSenderName,
  type BotPerspectiveBadge,
};

export type ChatPerspective = 'dialog' | 'bot' | 'session';

export interface ChatPaneSendPayload {
  convId: number;
  text: string;
  vendor: VendorId;
  model: string;
  tier: string;
  approvalMode?: string;
  deliveryMode?: MessageDeliveryMode;
  attachments?: readonly ComposerAttachmentItem[];
  senderType?: 'human' | 'bot';
  senderBotId?: number;
  senderName?: string;
}

export interface ResolvedSendTarget {
  convId: number;
  targetBotId?: number;
  senderType: 'human' | 'bot';
  senderBotId?: number;
  senderName?: string;
}

export interface ChatPaneProps {
  projId?: number;
  convId?: number;
  paneVisible?: boolean;
  workbenchOpen?: boolean;
  activeWorkbenchTab?: WorkbenchTab | null;
  onToggleWorkbench?: () => void;
  onOpenWorkbenchTab?: (tab: WorkbenchTab) => void;
  onOpenAccountSettings?: () => void;
  onOpenExternal?: (url: string) => void;
  onSelectConv?: (convId: number) => void;
  onCreateDirect?: () => void;
  onCreateGroup?: () => void;
  onSendMessage?: (payload: ChatPaneSendPayload) => void | Promise<void>;
}

export interface SwitcherConvRow {
  conv: ConversationItem;
  displayName: string;
  avatarKind: 'me' | 'bot' | 'group';
  peerBot: BotItem | null;
  previewText: string;
  dateLabel: string;
  sortTs: number;
}

export function isBotToBotConv(conv: ConversationItem | null | undefined): boolean {
  if (!conv || conv.isGroup) return false;
  if (conv.kind === 'dm_bot') return true;
  return conv.memberBotIds.length >= 2;
}

export function isHumanToBotConv(conv: ConversationItem | null | undefined): boolean {
  if (!conv) return false;
  return !conv.isGroup && !isBotToBotConv(conv);
}

/**
 * Resolves the primary Bot for a direct conversation even when C11 `chat.conv.list`
 * omits `member_bot_ids` on direct conversations.
 */
export function resolveDirectBotForConv(
  conv: ConversationItem | null | undefined,
  projId: number,
  selectedBotId?: number,
): BotItem | null {
  if (conv?.isGroup) return null;
  if (conv && conv.memberBotIds.length > 0) {
    const byMember = workspaceStore.getBot(conv.memberBotIds[0]!);
    if (byMember) return byMember;
  }
  const projBots = workspaceStore.botsByProject(projId, true);
  if (conv) {
    const byDmConv = projBots.find((b) => b.dmConvId === conv.id);
    if (byDmConv) return byDmConv;
  }
  if (selectedBotId && selectedBotId > 0) {
    const bySel = workspaceStore.getBot(selectedBotId);
    if (bySel && (projId <= 0 || bySel.projId === projId)) return bySel;
  }
  if (conv?.title) {
    const target = conv.title.trim().toLowerCase();
    const byTitle = projBots.find((b) => b.name.trim().toLowerCase() === target);
    if (byTitle) return byTitle;
  }
  return projBots[0] ?? null;
}

export function listBotConvs(_projId: number, botId: number): ConversationItem[] {
  const bot = workspaceStore.getBot(botId);
  return chatStore
    .conversationsForBot(botId, true, {
      ...(bot?.dmConvId ? { dmConvId: bot.dmConvId } : {}),
      ...(bot?.name ? { botName: bot.name } : {}),
    })
    .filter((c) => {
      if (!c.dissolved) return true;
      if ((c.lastSeq ?? 0) > 0) return true;
      // BF-667 F1: Zero reactive reads of chatStore.messagesByConv inside listBotConvs!
      return untrack(() => chatStore.getMessages(c.id).length > 0);
    })
    .sort((a, b) => (b.lastMsgMs ?? 0) - (a.lastMsgMs ?? 0) || b.id - a.id);
}

export function formatConvDisplayName(conv: ConversationItem, anchorBot: BotItem | null): string {
  if (conv.isGroup) return conv.title;
  if (isBotToBotConv(conv) && anchorBot) {
    const peerId = conv.memberBotIds.find((id) => id !== anchorBot.id);
    const peer = peerId ? workspaceStore.getBot(peerId) : null;
    if (peer) return peer.name;
    const peerMember =
      (peerId ? findConvMember(conv, peerId) : null) ??
      resolveConvPeerMember(conv, anchorBot.id);
    if (peerMember?.name) {
      return conv.crossProject && peerMember.projName
        ? `${peerMember.name} · ${peerMember.projName}`
        : peerMember.name;
    }
  }
  if (isHumanToBotConv(conv)) {
    const botName =
      anchorBot?.name ??
      (conv.memberBotIds[0] ? workspaceStore.getBot(conv.memberBotIds[0])?.name : undefined) ??
      conv.title;
    return `我与${botName}`;
  }
  return conv.title;
}

function formatShortDate(ms: number): string {
  if (!ms || ms <= 0) return '';
  const d = new Date(ms);
  return `${d.getMonth() + 1}/${d.getDate()}`;
}

export function buildSwitcherConvRows(
  convs: readonly ConversationItem[],
  anchorBot: BotItem | null,
): SwitcherConvRow[] {
  const rows = convs
    .filter((c) => !c.dissolved)
    .map((conv): SwitcherConvRow => {
      const msgs = chatStore.getMessages(conv.id);
      const lastMsg = msgs.length > 0 ? msgs[msgs.length - 1] : null;
      const peerId =
        isBotToBotConv(conv) && anchorBot
          ? conv.memberBotIds.find((id) => id !== anchorBot.id)
          : undefined;
      const peerBot = peerId ? (workspaceStore.getBot(peerId) ?? null) : null;
      const avatarKind: 'me' | 'bot' | 'group' = conv.isGroup
        ? 'group'
        : isBotToBotConv(conv)
          ? 'bot'
          : 'me';
      let previewText = '暂无消息';
      if (lastMsg) {
        const sender =
          lastMsg.senderRole === 'user'
            ? '我'
            : resolveCrossProjectSenderName(lastMsg.senderBotId, conv, lastMsg.senderName);
        const snippet = lastMsg.content.replace(/\s+/g, ' ').trim();
        const combined = snippet ? `${sender}: ${snippet}` : sender;
        previewText = combined.length > 44 ? `${combined.slice(0, 44)}…` : combined;
      }
      const sortTs = lastMsg?.createdAtMs ?? conv.lastMsgMs ?? 0;
      return {
        conv,
        displayName: formatConvDisplayName(conv, anchorBot),
        avatarKind,
        peerBot,
        previewText,
        dateLabel: formatShortDate(sortTs),
        sortTs,
      };
    });
  return rows.sort((a, b) => b.sortTs - a.sortTs || b.conv.id - a.conv.id);
}

export function listSwitcherConvs(projId: number, botId: number | null): ConversationItem[] {
  const base = botId
    ? listBotConvs(projId, botId)
    : chatStore.conversationsByProject(projId, false);
  return base.filter((c) => !c.dissolved).slice(0, botId ? 20 : 8);
}

export const BOT_PERSPECTIVE_INITIAL_RENDER_WINDOW = 160;
export const BOT_PERSPECTIVE_RENDER_WINDOW_STEP = 160;

export interface BotPerspectiveRenderWindow {
  visible: ChatTimelineMsg[];
  windowOffset: number;
  hiddenCount: number;
}

export function sliceBotPerspectiveRenderWindow(
  messages: readonly ChatTimelineMsg[],
  limit: number,
): BotPerspectiveRenderWindow {
  const safeLimit = Math.max(1, Math.floor(limit));
  if (messages.length <= safeLimit) {
    return { visible: [...messages], windowOffset: 0, hiddenCount: 0 };
  }
  const windowOffset = messages.length - safeLimit;
  return {
    visible: messages.slice(windowOffset),
    windowOffset,
    hiddenCount: windowOffset,
  };
}

export function buildBotPerspectiveMessages(
  convs: readonly ConversationItem[],
  _fallbackBotId?: number,
): ChatTimelineMsg[] {
  if (convs.length === 0) return [];
  const convTimelines = convs.map((c) =>
    buildConvTimeline(chatStore.getMessages(c.id), streamStore.get(c.id)),
  );
  return buildUnifiedBotTimeline(convTimelines);
}

export function shouldAlignMessageRight(
  msg: Pick<ChatTimelineMsg, 'senderRole' | 'senderBotId'>,
  opts: {
    perspective: ChatPerspective;
    perspectiveBotId: number | null;
    conv?: ConversationItem | null;
  },
): boolean {
  if (opts.perspective === 'bot' && opts.perspectiveBotId) {
    if (msg.senderRole !== 'assistant') return false;
    if (msg.senderBotId === opts.perspectiveBotId) return true;
    // P2-1 strict boundary: missing senderBotId aligns right ONLY in human-to-bot convs,
    // NEVER in dm_bot or named_group where another Bot could be the sender.
    return !msg.senderBotId && isHumanToBotConv(opts.conv);
  }
  if (opts.perspective === 'session' && opts.perspectiveBotId) {
    if (isHumanToBotConv(opts.conv)) return msg.senderRole === 'user';
    return msg.senderRole === 'assistant' && msg.senderBotId === opts.perspectiveBotId;
  }
  return msg.senderRole === 'user';
}

export function resolvePerspectiveSendTarget(opts: {
  perspective: ChatPerspective;
  conv: ConversationItem | null;
  anchorBot: BotItem | null;
  fallbackBot: BotItem | null;
}): ResolvedSendTarget {
  const { conv, anchorBot, fallbackBot, perspective } = opts;
  const convId = conv?.id ?? 0;
  if (anchorBot && conv && (perspective === 'session' || perspective === 'bot') && (isBotToBotConv(conv) || conv.isGroup)) {
    const peerId = isBotToBotConv(conv) ? conv.memberBotIds.find((id) => id !== anchorBot.id) : undefined;
    return { convId, ...(peerId ? { targetBotId: peerId } : {}), senderType: 'bot', senderBotId: anchorBot.id, senderName: anchorBot.name };
  }
  const targetBotId = isHumanToBotConv(conv) ? (conv?.memberBotIds[0] ?? fallbackBot?.id) : undefined;
  return { convId, ...(targetBotId ? { targetBotId } : {}), senderType: 'human' };
}

export function formatSessionComposerPlaceholder(
  perspective: ChatPerspective,
  targetConv: ConversationItem | null,
  anchorBot: BotItem | null,
): string | undefined {
  if (!targetConv) return undefined;
  if (perspective === 'session' || perspective === 'bot') {
    if (isBotToBotConv(targetConv) && anchorBot) {
      return `以 ${anchorBot.name} 身份发送到 ${formatConvDisplayName(targetConv, anchorBot)}…`;
    }
    if (targetConv.isGroup) {
      return anchorBot
        ? `以 ${anchorBot.name} 身份发送到 ${targetConv.title}…`
        : `发送到 ${targetConv.title}，@ 提及 Bot…`;
    }
  }
  return undefined;
}

export function formatPerspectiveIndicator(
  perspective: ChatPerspective,
  anchorBot: BotItem | null,
  sessionLabel: string,
): string {
  if (!anchorBot) return '';
  if (perspective === 'bot') return '按时间汇总';
  if (perspective === 'session') return sessionLabel;
  return `我与${anchorBot.name}`;
}

export async function openOrCreatePeerBotConv(
  projId: number,
  anchorBot: BotItem,
  peerBot: BotItem,
): Promise<number> {
  const existing = chatStore
    .conversationsByProject(projId, false)
    .find(
      (c) =>
        isBotToBotConv(c) &&
        c.memberBotIds.length === 2 &&
        c.memberBotIds.includes(anchorBot.id) &&
        c.memberBotIds.includes(peerBot.id),
    );
  if (existing) return existing.id;

  const title = `${anchorBot.name} ↔ ${peerBot.name}`;
  try {
    const created = await chatStore.createConversation({
      projId,
      title,
      isGroup: false,
      memberBotIds: [anchorBot.id, peerBot.id],
    });
    return created.id;
  } catch {
    return routerStore.convId;
  }
}

export async function copyTranscriptNotice(
  messages: readonly ChatTimelineMsg[],
  botName: string,
): Promise<string> {
  const text = messages
    .map((m) => `[${m.senderRole === 'user' ? '我' : m.senderName || botName}] ${m.content}`)
    .join('\n\n');
  try {
    await navigator.clipboard?.writeText(text);
    return `已复制 ${messages.length} 条对话内容到剪贴板。`;
  } catch {
    return `已整理 ${messages.length} 条对话内容。`;
  }
}

export async function toggleBotPauseRpc(
  bot: BotItem | null,
  nextPaused: boolean,
): Promise<string> {
  if (bot) {
    if (nextPaused) {
      await tasksStore.pauseScope('bot', bot.id).catch(() => undefined);
    } else {
      await tasksStore.resumeScope('bot', bot.id).catch(() => undefined);
    }
  }
  return nextPaused
    ? `已暂停 ${bot?.name ?? '当前 Bot'} 的新任务派发。`
    : `已恢复 ${bot?.name ?? '当前 Bot'} 的任务执行。`;
}

export async function dispatchChatComposerSend(opts: {
  projId: number;
  conv: ConversationItem | null;
  primaryBot: BotItem | null;
  perspective?: ChatPerspective;
  anchorBot?: BotItem | null;
  payload: ChatPaneSendPayload;
  onSendMessage?: (payload: ChatPaneSendPayload) => void | Promise<void>;
}): Promise<{ ok: boolean; error: string | null; primaryUnreachable?: boolean }> {
  const resolved = resolvePerspectiveSendTarget({
    perspective: opts.perspective ?? 'dialog',
    conv: opts.conv,
    anchorBot: opts.anchorBot ?? null,
    fallbackBot: opts.primaryBot,
  });
  const effectivePayload: ChatPaneSendPayload = {
    ...opts.payload,
    convId: resolved.convId || opts.payload.convId,
    senderType: opts.payload.senderType ?? resolved.senderType,
    ...(opts.payload.senderBotId ?? resolved.senderBotId
      ? { senderBotId: opts.payload.senderBotId ?? resolved.senderBotId }
      : {}),
    ...(opts.payload.senderName ?? resolved.senderName
      ? { senderName: opts.payload.senderName ?? resolved.senderName }
      : {}),
  };
  if (opts.onSendMessage) {
    await opts.onSendMessage(effectivePayload);
    return { ok: true, error: null };
  }
  let preStartedOptimistic = false;
  try {
    const modelSel = {
      ...effectivePayload,
      permMode: effectivePayload.approvalMode,
    };
    const needsModelSync = hasBotModelSelectionChanges(opts.primaryBot, modelSel);
    if (needsModelSync) {
      const targetBotId = resolved.targetBotId ?? opts.primaryBot?.id ?? 0;
      const isSlash = /^\/[a-zA-Z0-9_-]+/.test(effectivePayload.text.trim()) &&
        !(effectivePayload.attachments && effectivePayload.attachments.length > 0);
      const alreadyBusy =
        streamStore.getHot(effectivePayload.convId)?.active === true ||
        (targetBotId > 0 && presenceStore.isBusy(targetBotId)) ||
        effectivePayload.deliveryMode === 'steer' ||
        effectivePayload.deliveryMode === 'queue';
      if (!isSlash && !alreadyBusy && effectivePayload.convId > 0 && targetBotId > 0) {
        preStartedOptimistic = streamStore.beginOptimisticSend(effectivePayload.convId, {
          botId: targetBotId,
        });
      }
      await syncBotModelSelection(opts.primaryBot, modelSel);
    }
    await sendConvMessage({
      ...effectivePayload,
      projId: opts.projId,
      ...(resolved.targetBotId ? { botId: resolved.targetBotId } : {}),
      ...(preStartedOptimistic ? { adoptOptimistic: true } : {}),
    });
    return { ok: true, error: null };
  } catch (err) {
    if (preStartedOptimistic && streamStore.getHot(effectivePayload.convId)?.optimistic) {
      streamStore.clearOptimistic(effectivePayload.convId);
    }
    const primaryUnreachable = isPrimaryUnreachableError(err, {
      followerAttached: controlPrimaryRedirector.isFollowerAttached,
    });
    if (primaryUnreachable) {
      void controlPrimaryRedirector.triggerUrgentRedirect('send_err');
    }
    return {
      ok: false,
      error: formatRpcError(err, '发送失败（当前未连接核心）'),
      primaryUnreachable,
    };
  }
}

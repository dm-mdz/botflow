import { untrack } from 'svelte';
import type { VendorId } from '@botflow/core/protocol';
import { fetchBotTimelineRpc, formatRpcError, isPrimaryUnreachableError, type BotTimelineListParams } from '../../bindings/actions/chat_rpc_actions';
import { chatStore, type ChatMessage, type ConvMemberInfo, type ConversationItem, type MessageDeliveryMode } from '../../bindings/chat.svelte';
import { normalizeChatMessage } from '../../bindings/chat_normalizers';
import { controlPrimaryRedirector } from '../../bindings/control_primary_redirector.svelte';
import { presenceStore } from '../../bindings/presence.svelte';
import { routerStore, type WorkbenchTab } from '../../bindings/router.svelte';
import { streamStore } from '../../bindings/stream.svelte';
import { tasksStore } from '../../bindings/tasks.svelte';
import { workspaceStore, type BotItem } from '../../bindings/workspace.svelte';
import { hasBotModelSelectionChanges, sendConvMessage, syncBotModelSelection } from './chat_actions';
import { buildConvTimeline, toTimelineMsg, type ChatTimelineMsg } from './chat_timeline_merge';
import type { ComposerAttachmentItem } from './composer_attachments';

export type ChatPerspective = 'dialog' | 'bot' | 'session';
export interface BotTimelineCursor { before_ts_ms: number; before_msg_id: number; }
export interface BotTimelineConvMeta { title: string; kind: string; isGroup: boolean; crossProject?: boolean; peerProjName?: string; }
export interface BotTimelinePage { items: ChatTimelineMsg[]; hasMore: boolean; nextCursor: BotTimelineCursor | null; convMeta: Record<number, BotTimelineConvMeta>; }
export interface BotPerspectiveBadge { label: string; crossProjectName?: string; }
export interface BotPerspectiveRenderWindow { visible: ChatTimelineMsg[]; windowOffset: number; hiddenCount: number; }
export interface ChatPaneSendPayload {
  convId: number; text: string; vendor: VendorId; model: string; tier: string; approvalMode?: string;
  deliveryMode?: MessageDeliveryMode; attachments?: readonly ComposerAttachmentItem[]; senderType?: 'human' | 'bot'; senderBotId?: number; senderName?: string;
}
export interface ResolvedSendTarget { convId: number; targetBotId?: number; senderType: 'human' | 'bot'; senderBotId?: number; senderName?: string; }
export interface ChatPaneProps {
  projId?: number; convId?: number; paneVisible?: boolean; workbenchOpen?: boolean; activeWorkbenchTab?: WorkbenchTab | null;
  onToggleWorkbench?: () => void; onOpenWorkbenchTab?: (tab: WorkbenchTab) => void; onOpenAccountSettings?: () => void; onOpenExternal?: (url: string) => void;
  onSelectConv?: (convId: number) => void; onCreateDirect?: () => void; onCreateGroup?: () => void; onSendMessage?: (payload: ChatPaneSendPayload) => void | Promise<void>;
}
export interface SwitcherConvRow { conv: ConversationItem; displayName: string; avatarKind: 'me' | 'bot' | 'group'; peerBot: BotItem | null; previewText: string; dateLabel: string; sortTs: number; }
export const BOT_PERSPECTIVE_INITIAL_RENDER_WINDOW = 160;
export const BOT_PERSPECTIVE_RENDER_WINDOW_STEP = 160;

export const isBotToBotConv = (c: ConversationItem | null | undefined): boolean => Boolean(c && !c.isGroup && (c.kind === 'dm_bot' || c.memberBotIds.length >= 2));
export const isHumanToBotConv = (c: ConversationItem | null | undefined): boolean => Boolean(c && !c.isGroup && !isBotToBotConv(c));
export const findConvMember = (conv: ConversationItem | null | undefined, botId: number | undefined): ConvMemberInfo | null =>
  (!conv?.members || !botId || botId <= 0 ? null : conv.members.find((m) => m.botId === botId) ?? null);
export const resolveConvPeerMember = (conv: ConversationItem | null | undefined, anchorBotId: number | null | undefined): ConvMemberInfo | null =>
  (!conv?.members?.length ? null : anchorBotId && anchorBotId > 0 ? conv.members.find((m) => m.botId !== anchorBotId) ?? null : conv.members[0] ?? null);
export function resolveCrossProjectSenderName(botId: number | undefined, conv: ConversationItem | null | undefined, rawSenderName?: string): string {
  const cleanRaw = rawSenderName?.trim() ?? '';
  if (cleanRaw && cleanRaw !== 'Bot') return cleanRaw;
  return (botId && botId > 0 ? workspaceStore.getBot(botId)?.name?.trim() || findConvMember(conv, botId)?.name?.trim() : '') || cleanRaw || 'Bot';
}
export function resolveBotPerspectiveBadge(opts: { srcConv: ConversationItem | null | undefined; anchorBot: BotItem | null; alignRight: boolean; isEn?: boolean; convMeta?: BotTimelineConvMeta }): BotPerspectiveBadge | undefined {
  const { srcConv, anchorBot, alignRight, isEn = false, convMeta } = opts;
  if (!srcConv && !convMeta) return undefined;
  let targetName = srcConv?.title || convMeta?.title || '';
  let crossProjectName = convMeta?.crossProject ? convMeta.peerProjName : undefined;
  if (srcConv?.isGroup || convMeta?.isGroup) targetName = targetName || (isEn ? 'Group' : '群聊');
  else if (srcConv && isBotToBotConv(srcConv) && anchorBot) {
    const peerId = srcConv.memberBotIds.find((id) => id !== anchorBot.id);
    const pm = (peerId ? findConvMember(srcConv, peerId) : null) ?? resolveConvPeerMember(srcConv, anchorBot.id);
    targetName = (peerId ? workspaceStore.getBot(peerId)?.name : undefined) || pm?.name || targetName;
    if (srcConv.crossProject || pm?.crossProject) crossProjectName = pm?.projName?.trim() || crossProjectName;
  } else if ((srcConv && isHumanToBotConv(srcConv)) || convMeta?.kind === 'dm_human') targetName = isEn ? 'Me' : '我';
  const label = alignRight ? (isEn ? `Reply to ${targetName}` : `回复 给 ${targetName}`) : (isEn ? `From ${targetName}` : `来自 ${targetName}`);
  return { label, ...(crossProjectName ? { crossProjectName } : {}) };
}
export async function fetchBotTimelinePage(opts: { projId: number; botId: number; convKinds?: string[]; cursor?: BotTimelineCursor | null; limit?: number }): Promise<BotTimelinePage> {
  const params: BotTimelineListParams = { proj_id: opts.projId, bot_id: opts.botId, limit: opts.limit ?? 50, ...(opts.convKinds?.length ? { conv_kinds: opts.convKinds } : {}), ...(opts.cursor ? opts.cursor : {}) };
  const res = await fetchBotTimelineRpc(params);
  const convMeta: Record<number, BotTimelineConvMeta> = {};
  for (const [k, raw] of Object.entries(res?.conv_meta ?? {})) {
    const cid = Number(k);
    if (cid > 0 && raw) convMeta[cid] = { title: String(raw.title ?? ''), kind: String(raw.kind ?? ''), isGroup: Boolean(raw.is_group), ...(raw.cross_project ? { crossProject: true } : {}), ...(typeof raw.peer_proj_name === 'string' && raw.peer_proj_name ? { peerProjName: raw.peer_proj_name } : {}) };
  }
  const items = (Array.isArray(res?.items) ? res.items : []).map((raw) => {
    const cid = Number(raw.conv_id ?? 0), kind = String(raw.conv_kind ?? '');
    if (cid > 0 && !convMeta[cid] && (raw.conv_title || kind)) convMeta[cid] = { title: String(raw.conv_title ?? ''), kind, isGroup: kind === 'group' || kind === 'named_group' };
    return toTimelineMsg(normalizeChatMessage(raw, cid), streamStore.get(cid));
  });
  const nc = res?.next_cursor;
  return { items, hasMore: Boolean(res?.has_more), nextCursor: nc && typeof nc.before_ts_ms === 'number' && typeof nc.before_msg_id === 'number' ? nc : null, convMeta };
}
export function buildUnifiedBotTimeline(convTimelines: readonly (readonly ChatTimelineMsg[])[]): ChatTimelineMsg[] {
  if (convTimelines.length <= 1) return convTimelines[0] ? [...convTimelines[0]] : [];
  const entries: Array<{ msg: ChatTimelineMsg; anchorMs: number; hasId: number; idRank: number; convId: number; idx: number }> = [];
  for (const msgs of convTimelines) {
    let prevMs = 0, prevHas = 0, prevId = 0;
    for (let i = 0; i < msgs.length; i += 1) {
      const m = msgs[i]!, rawMs = m.createdAtMs > 0 ? m.createdAtMs : m.startedAt && m.startedAt > 0 ? m.startedAt : i > 0 ? prevMs + 1 : Number.MAX_SAFE_INTEGER;
      const hasId = m.id > 0 ? 0 : 1, idRank = m.id > 0 ? m.id : Number.MAX_SAFE_INTEGER;
      const anchorMs = i === 0 || rawMs > prevMs ? rawMs : (hasId < prevHas || (hasId === prevHas && idRank < prevId)) && prevMs < Number.MAX_SAFE_INTEGER ? prevMs + 1 : prevMs;
      entries.push({ msg: m, anchorMs, hasId, idRank, convId: m.convId, idx: i });
      prevMs = anchorMs;
      prevHas = hasId;
      prevId = idRank;
    }
  }
  entries.sort((a, b) => (a.anchorMs - b.anchorMs) || (a.hasId - b.hasId) || (a.idRank - b.idRank) || (a.convId - b.convId) || (a.idx - b.idx));
  return entries.map((e) => e.msg);
}
export function pickOldestLoadMoreConvIds(botConvs: readonly ConversationItem[], combinedMessages: readonly Pick<ChatTimelineMsg, 'convId'>[], hasMoreFn: (convId: number) => boolean, maxCount = 2): number[] {
  const cap = Math.max(1, maxCount), eligible = botConvs.filter((c) => hasMoreFn(c.id)), eligibleSet = new Set(eligible.map((c) => c.id)), picked: number[] = [];
  for (const m of combinedMessages) {
    if (eligibleSet.has(m.convId) && !picked.includes(m.convId)) picked.push(m.convId);
    if (picked.length >= cap) return picked;
  }
  for (const c of eligible.filter((x) => !picked.includes(x.id)).sort((a, b) => (a.lastMsgMs ?? 0) - (b.lastMsgMs ?? 0) || a.id - b.id)) {
    picked.push(c.id);
    if (picked.length >= cap) break;
  }
  return picked;
}
export function resolveDirectBotForConv(conv: ConversationItem | null | undefined, projId: number, selectedBotId?: number): BotItem | null {
  if (conv?.isGroup) return null;
  const byMember = conv?.memberBotIds.length ? workspaceStore.getBot(conv.memberBotIds[0]!) : null;
  if (byMember) return byMember;
  const projBots = workspaceStore.botsByProject(projId, true);
  const byDm = conv ? projBots.find((b) => b.dmConvId === conv.id) : undefined;
  if (byDm) return byDm;
  const bySel = selectedBotId && selectedBotId > 0 ? workspaceStore.getBot(selectedBotId) : null;
  if (bySel && (projId <= 0 || bySel.projId === projId)) return bySel;
  const target = conv?.title?.trim().toLowerCase();
  return (target ? projBots.find((b) => b.name.trim().toLowerCase() === target) : undefined) ?? projBots[0] ?? null;
}
export function listBotConvs(projId: number, botId: number): ConversationItem[] {
  const bot = workspaceStore.getBot(botId), sp = projId || (bot?.projId ?? 0);
  return chatStore.conversationsForBot(botId, true, { ...(bot?.dmConvId ? { dmConvId: bot.dmConvId } : {}), ...(bot?.name ? { botName: bot.name } : {}) })
    .filter((c) => !(sp > 0 && c.projId > 0 && c.projId !== sp && !c.memberBotIds.length && !c.members?.length && c.id !== bot?.dmConvId) && (!c.dissolved || (c.lastSeq ?? 0) > 0 || untrack(() => chatStore.getMessages(c.id).length > 0)))
    .sort((a, b) => (b.lastMsgMs ?? 0) - (a.lastMsgMs ?? 0) || b.id - a.id);
}
export function formatConvDisplayName(conv: ConversationItem, anchorBot: BotItem | null): string {
  if (conv.isGroup) return conv.title;
  if (isBotToBotConv(conv) && anchorBot) {
    const peerId = conv.memberBotIds.find((id) => id !== anchorBot.id), peer = peerId ? workspaceStore.getBot(peerId) : null;
    if (peer) return peer.name;
    const pm = (peerId ? findConvMember(conv, peerId) : null) ?? resolveConvPeerMember(conv, anchorBot.id);
    if (pm?.name) return conv.crossProject && pm.projName ? `${pm.name} · ${pm.projName}` : pm.name;
  }
  return isHumanToBotConv(conv) ? `我与${anchorBot?.name ?? (conv.memberBotIds[0] ? workspaceStore.getBot(conv.memberBotIds[0])?.name : undefined) ?? conv.title}` : conv.title;
}
function switcherDedupeKey(c: ConversationItem, displayName: string, anchorBot: BotItem | null): string | null {
  if (c.isGroup) return null;
  if (!isBotToBotConv(c)) return anchorBot ? `h:${anchorBot.id}` : `hb:${c.memberBotIds[0] ?? c.members?.[0]?.botId ?? displayName}`;
  const pair = [...new Set((c.memberBotIds.length ? c.memberBotIds : (c.members ?? []).map((m) => m.botId)).filter((id) => id > 0))].sort((a, b) => a - b);
  return pair.length >= 2 ? `b:${pair.join(':')}` : `bn:${displayName}`;
}
export function buildSwitcherConvRows(convs: readonly ConversationItem[], anchorBot: BotItem | null, selectedConvId?: number | null): SwitcherConvRow[] {
  const seen = new Set<number>(), rank = (c: ConversationItem): number => (selectedConvId && c.id === selectedConvId ? 2 : 0) + (anchorBot?.dmConvId && c.id === anchorBot.dmConvId ? 1 : 0);
  const rows = convs.filter((c) => !c.dissolved && !seen.has(c.id) && Boolean(seen.add(c.id))).map((conv) => {
    const msgs = chatStore.getMessages(conv.id), lastMsg = msgs[msgs.length - 1] ?? null;
    const peerId = isBotToBotConv(conv) && anchorBot ? conv.memberBotIds.find((id) => id !== anchorBot.id) : undefined, displayName = formatConvDisplayName(conv, anchorBot);
    const sortTs = lastMsg?.createdAtMs ?? conv.lastMsgMs ?? 0, d = sortTs > 0 ? new Date(sortTs) : null;
    const combined = lastMsg ? [lastMsg.senderRole === 'user' ? '我' : resolveCrossProjectSenderName(lastMsg.senderBotId, conv, lastMsg.senderName), lastMsg.content.replace(/\s+/g, ' ').trim()].filter(Boolean).join(': ') : '';
    const row: SwitcherConvRow = { conv, displayName, avatarKind: conv.isGroup ? 'group' : isBotToBotConv(conv) ? 'bot' : 'me', peerBot: peerId ? (workspaceStore.getBot(peerId) ?? null) : null, previewText: !lastMsg ? '暂无消息' : combined.length > 44 ? `${combined.slice(0, 44)}…` : combined, dateLabel: d ? `${d.getMonth() + 1}/${d.getDate()}` : '', sortTs };
    return { row, isEmpty: msgs.length === 0 && (conv.lastSeq ?? 0) === 0, key: switcherDedupeKey(conv, displayName, anchorBot) };
  });
  const keepKey = new Set(rows.filter((x) => !x.isEmpty && x.key).map((x) => x.key!));
  return rows.sort((a, b) => (rank(b.row.conv) - rank(a.row.conv)) || (b.row.sortTs - a.row.sortTs) || (b.row.conv.id - a.row.conv.id))
    .filter((x) => !x.isEmpty || !x.key || ((selectedConvId && x.row.conv.id === selectedConvId) ? Boolean(keepKey.add(x.key)) : (!keepKey.has(x.key) && Boolean(keepKey.add(x.key)))))
    .map((x) => x.row).sort((a, b) => b.sortTs - a.sortTs || b.conv.id - a.conv.id);
}
export const listSwitcherConvs = (projId: number, botId: number | null): ConversationItem[] =>
  buildSwitcherConvRows((botId ? listBotConvs(projId, botId) : chatStore.conversationsByProject(projId, false)).filter((c) => !c.dissolved), botId ? (workspaceStore.getBot(botId) ?? null) : null, routerStore.convId).map((r) => r.conv).slice(0, botId ? 20 : 8);
export function sliceBotPerspectiveRenderWindow(messages: readonly ChatTimelineMsg[], limit: number): BotPerspectiveRenderWindow {
  const safeLimit = Math.max(1, Math.floor(limit)), windowOffset = Math.max(0, messages.length - safeLimit);
  return windowOffset === 0 ? { visible: [...messages], windowOffset: 0, hiddenCount: 0 } : { visible: messages.slice(windowOffset), windowOffset, hiddenCount: windowOffset };
}
export const buildBotPerspectiveMessages = (convs: readonly ConversationItem[], _fallbackBotId?: number): ChatTimelineMsg[] =>
  (convs.length === 0 ? [] : buildUnifiedBotTimeline(convs.map((c) => buildConvTimeline(chatStore.getMessages(c.id), streamStore.get(c.id)))));
export function shouldAlignMessageRight(msg: Pick<ChatTimelineMsg, 'senderRole' | 'senderBotId'>, opts: { perspective: ChatPerspective; perspectiveBotId: number | null; conv?: ConversationItem | null }): boolean {
  if (opts.perspective === 'bot' && opts.perspectiveBotId) return msg.senderRole === 'assistant' && (msg.senderBotId === opts.perspectiveBotId || (!msg.senderBotId && isHumanToBotConv(opts.conv)));
  if (opts.perspective === 'session' && opts.perspectiveBotId) return isHumanToBotConv(opts.conv) ? msg.senderRole === 'user' : msg.senderRole === 'assistant' && msg.senderBotId === opts.perspectiveBotId;
  return msg.senderRole === 'user';
}
export function resolvePerspectiveSendTarget(opts: { perspective: ChatPerspective; conv: ConversationItem | null; anchorBot: BotItem | null; fallbackBot: BotItem | null }): ResolvedSendTarget {
  const { conv, anchorBot, fallbackBot, perspective } = opts, convId = conv?.id ?? 0;
  if (anchorBot && conv && (perspective === 'session' || perspective === 'bot') && (isBotToBotConv(conv) || conv.isGroup)) {
    const peerId = isBotToBotConv(conv) ? conv.memberBotIds.find((id) => id !== anchorBot.id) : undefined;
    return { convId, ...(peerId ? { targetBotId: peerId } : {}), senderType: 'bot', senderBotId: anchorBot.id, senderName: anchorBot.name };
  }
  const targetBotId = isHumanToBotConv(conv) ? (conv?.memberBotIds[0] ?? fallbackBot?.id) : undefined;
  return { convId, ...(targetBotId ? { targetBotId } : {}), senderType: 'human' };
}
export const formatSessionComposerPlaceholder = (perspective: ChatPerspective, targetConv: ConversationItem | null, anchorBot: BotItem | null): string | undefined =>
  (!targetConv || (perspective !== 'session' && perspective !== 'bot') ? undefined
    : isBotToBotConv(targetConv) && anchorBot ? `以 ${anchorBot.name} 身份发送到 ${formatConvDisplayName(targetConv, anchorBot)}…`
    : targetConv.isGroup ? (anchorBot ? `以 ${anchorBot.name} 身份发送到 ${targetConv.title}…` : `发送到 ${targetConv.title}，@ 提及 Bot…`) : undefined);
export const formatPerspectiveIndicator = (perspective: ChatPerspective, anchorBot: BotItem | null, sessionLabel: string): string =>
  (!anchorBot ? '' : perspective === 'bot' ? '按时间汇总' : perspective === 'session' ? sessionLabel : `我与${anchorBot.name}`);
export async function openOrCreatePeerBotConv(projId: number, anchorBot: BotItem, peerBot: BotItem): Promise<number> {
  const existing = chatStore.conversationsByProject(projId, false).find((c) => isBotToBotConv(c) && c.memberBotIds.length === 2 && c.memberBotIds.includes(anchorBot.id) && c.memberBotIds.includes(peerBot.id));
  if (existing) return existing.id;
  try { return (await chatStore.createConversation({ projId, title: `${anchorBot.name} ↔ ${peerBot.name}`, isGroup: false, memberBotIds: [anchorBot.id, peerBot.id] })).id; } catch { return routerStore.convId; }
}
export async function copyTranscriptNotice(messages: readonly ChatTimelineMsg[], botName: string): Promise<string> {
  try {
    await navigator.clipboard?.writeText(messages.map((m) => `[${m.senderRole === 'user' ? '我' : m.senderName || botName}] ${m.content}`).join('\n\n'));
    return `已复制 ${messages.length} 条对话内容到剪贴板。`;
  } catch { return `已整理 ${messages.length} 条对话内容。`; }
}
export async function toggleBotPauseRpc(bot: BotItem | null, nextPaused: boolean): Promise<string> {
  if (bot) await (nextPaused ? tasksStore.pauseScope('bot', bot.id) : tasksStore.resumeScope('bot', bot.id)).catch(() => undefined);
  return nextPaused ? `已暂停 ${bot?.name ?? '当前 Bot'} 的新任务派发。` : `已恢复 ${bot?.name ?? '当前 Bot'} 的任务执行。`;
}
export async function dispatchChatComposerSend(opts: {
  projId: number; conv: ConversationItem | null; primaryBot: BotItem | null; perspective?: ChatPerspective;
  anchorBot?: BotItem | null; payload: ChatPaneSendPayload; onSendMessage?: (payload: ChatPaneSendPayload) => void | Promise<void>;
}): Promise<{ ok: boolean; error: string | null; primaryUnreachable?: boolean }> {
  const resolved = resolvePerspectiveSendTarget({ perspective: opts.perspective ?? 'dialog', conv: opts.conv, anchorBot: opts.anchorBot ?? null, fallbackBot: opts.primaryBot });
  const effectivePayload: ChatPaneSendPayload = { ...opts.payload, convId: resolved.convId || opts.payload.convId, senderType: opts.payload.senderType ?? resolved.senderType, ...(opts.payload.senderBotId ?? resolved.senderBotId ? { senderBotId: opts.payload.senderBotId ?? resolved.senderBotId } : {}), ...(opts.payload.senderName ?? resolved.senderName ? { senderName: opts.payload.senderName ?? resolved.senderName } : {}) };
  if (opts.onSendMessage) {
    await opts.onSendMessage(effectivePayload);
    return { ok: true, error: null };
  }
  let preStarted = false;
  try {
    const modelSel = { ...effectivePayload, permMode: effectivePayload.approvalMode };
    if (hasBotModelSelectionChanges(opts.primaryBot, modelSel)) {
      const targetBotId = resolved.targetBotId ?? opts.primaryBot?.id ?? 0;
      const isSlash = /^\/[a-zA-Z0-9_-]+/.test(effectivePayload.text.trim()) && !effectivePayload.attachments?.length;
      const busy = streamStore.getHot(effectivePayload.convId)?.active === true || (targetBotId > 0 && presenceStore.isBusy(targetBotId)) || effectivePayload.deliveryMode === 'steer' || effectivePayload.deliveryMode === 'queue';
      if (!isSlash && !busy && effectivePayload.convId > 0 && targetBotId > 0) preStarted = streamStore.beginOptimisticSend(effectivePayload.convId, { botId: targetBotId });
      await syncBotModelSelection(opts.primaryBot, modelSel);
    }
    await sendConvMessage({ ...effectivePayload, projId: opts.projId, ...(resolved.targetBotId ? { botId: resolved.targetBotId } : {}), ...(preStarted ? { adoptOptimistic: true } : {}) });
    return { ok: true, error: null };
  } catch (err) {
    if (preStarted && streamStore.getHot(effectivePayload.convId)?.optimistic) streamStore.clearOptimistic(effectivePayload.convId);
    const primaryUnreachable = isPrimaryUnreachableError(err, { followerAttached: controlPrimaryRedirector.isFollowerAttached });
    if (primaryUnreachable) void controlPrimaryRedirector.triggerUrgentRedirect('send_err');
    return { ok: false, error: formatRpcError(err, '发送失败（当前未连接核心）'), primaryUnreachable };
  }
}
export function groupBotTimelineByConv(items: readonly ChatMessage[]): Array<{ convId: number; list: ChatMessage[] }> {
  const byConv = new Map<number, ChatMessage[]>();
  for (const m of items) {
    if (m.convId <= 0) continue;
    const arr = byConv.get(m.convId);
    if (arr) arr.push(m);
    else byConv.set(m.convId, [m]);
  }
  return Array.from(byConv.entries()).map(([convId, list]) => ({ convId, list }));
}
export async function hydrateBotTimeline5938(opts: {
  projId: number; botId: number; ttlMs: number; isStale: () => boolean; activeConvs: readonly ConversationItem[];
  getCachedCount: (cid: number) => number; hasActiveStream: (cid: number) => boolean;
  loadHistoryFallback: (cid: number, limit: number, ttlMs: number) => Promise<void>;
}): Promise<void> {
  const page = await fetchBotTimelinePage({ projId: opts.projId, botId: opts.botId, limit: 50 }).catch(() => null);
  if (opts.isStale()) return;
  if (page) {
    if (page.items.length > 0) {
      const grouped = groupBotTimelineByConv(page.items);
      chatStore.setConvMessagesBatch(grouped.map((g) => ({ convId: g.convId, list: g.list })));
      chatStore.markRecentBotConvs(grouped.map((g) => g.convId));
    }
    return;
  }
  const active = opts.activeConvs.filter((c) => c.id > 0 && (c.lastSeq !== 0 || opts.getCachedCount(c.id) > 0 || opts.hasActiveStream(c.id))).slice(0, 16);
  await Promise.all(active.map((c) => opts.loadHistoryFallback(c.id, c.kind === 'dm_human' ? 100 : 40, opts.ttlMs).catch(() => undefined)));
}

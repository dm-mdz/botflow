import { BF_ERRORS, type RpcMethodName } from '../gen/rpc.gen';
import { generateClientMsgId } from '../lib/format';
import { rpcClient, RpcError } from '../rpc/client';
import { formatRpcError } from '../rpc/error-format';
import { pushRouter, TOPICS } from '../rpc/push_router';
import {
  cancelActiveTurnRpc,
  computeSendBaseline,
  createConversationRpc,
  dispatchMonotonicMarkRead,
  dissolveConversationRpc,
  execWithdrawQueuedRpc,
  fetchProjectConversationsRpc,
  resetConvOpsForHostSwitch,
  resolveConvReadSeq,
  resolveDirectConvIdInList,
  resolveTargetBotIdForSend,
  updateConversationRpc,
} from './chat_conv_ops';
import {
  DEFAULT_HISTORY_PAGE_LIMIT,
  execSendChatMessageRpc,
  fetchChatHistoryPage,
  findOldestPositiveConvSeq,
  mergeOlderHistoryPage,
  resolveLatestHistoryHasMore,
  resolveTerminalStreamMatchFromHistory,
  searchChatHistoryRpc,
} from './chat_history';
import {
  mergeConversationItems,
  normalizeConv,
  type ChatMessage,
  type ChatMessageCardMeta,
  type ChatPerspective,
  type ConvMemberInfo,
  type ConversationItem,
  type MessageDeliveryMode,
  type MessageLifecycleStatus,
  type MessageQueueState,
  type SlashCommandItem,
} from './chat_normalizers';
import {
  applyDispatchedBatchToPipe,
  applyRequeuedBatchToPipe,
  normalizeSendMessageAck,
  projectQueuedMessages,
} from './chat_ordered_pipe';
import {
  buildProtectedConvSet,
  commitConvMessagesBatch,
  evictColdConvHistories,
  omitConvKeys,
  touchConvLru,
  trimRecentBotConvs,
  type BatchConvMessagesEntry,
} from './chat_lru';
import { dispatchChatMessagePush } from './chat_push_ops';
import {
  buildInitialSlashCommands,
  ensureCoreSlashCommands,
  isLegacySlashCommandsNotice,
  mergeHarnessSlashCommands,
  parseAcpCommandsPayload,
  parseSlashListResponse,
  runSlashCommandRpc,
} from './chat_slash_helpers';
import {
  applyStreamingDeltaToList,
  applyStreamingToolToList,
  ensureStreamingMessageInList,
  finalizeStreamingMsgInList,
  findStreamingMessageInList,
  hydrateStreamingSnapshotInList,
  insertOptimisticPlaceholderInList,
  isUnpersistedStreamingPlaceholder,
  mergeHistoryWithLiveStreamingInList,
  removeOptimisticPlaceholderInList,
  upsertMessageAbsorbingPlaceholdersInList,
} from './chat_stream_sink';
import { draftsStore } from './drafts.svelte';
import { presenceStore } from './presence.svelte';
import { routerStore } from './router.svelte';
import { streamStore } from './stream.svelte';
import type { PendingStreamEvent } from './stream_batcher';
import type { StreamToolStepLike } from './stream_metrics';
import { registerStreamMessageSink } from './stream_sink';
import type { ResumeMessagePayload } from './stream_transitions';
import { SyncRefreshScheduler } from './sync_refresh_coordinator';

export { execWithdrawQueuedRpc };
export type {
  ChatMessage, ChatMessageCardMeta, ChatPerspective, ConvMemberInfo, ConversationItem,
  MessageDeliveryMode, MessageLifecycleStatus, MessageQueueState, SlashCommandItem,
};

class ChatStore {
  conversations = $state<ConversationItem[]>([]);
  messagesByConv = $state<Record<number, ChatMessage[]>>({});
  queuedByConv = $state<Record<number, ChatMessage[]>>({});
  hasMoreByConv = $state<Record<number, boolean>>({});
  loadingOlderByConv = $state<Record<number, boolean>>({});
  lastTurnStatusByConv = $state<Record<number, string>>({});
  searchResults = $state<ChatMessage[]>([]);
  searchQuery = $state<string>('');
  slashCommands = $state<SlashCommandItem[]>(buildInitialSlashCommands());
  vendorNoticeByConv = $state<Record<number, string | null>>({});
  withdrawError = $state<string | null>(null);
  promoteError = $state<string | null>(null);
  promotingMsgIds = $state<Record<number, boolean>>({});
  private perspectiveByConv = $state<Record<number, ChatPerspective>>({});
  private unsubMsg: (() => void) | null = null;
  private unsubConv: (() => void) | null = null;
  private unsubBot: (() => void) | null = null;
  private syncReloadNeedsHistory = false;
  private pendingSendByConv = new Set<number>();
  private recentBotConvIds = new Set<number>();
  private convLruOrder: number[] = [];
  private historyInvalidateListeners = new Set<(evicted: readonly number[] | 'all') => void>();
  private syncScheduler = new SyncRefreshScheduler({
    initialDebounceMs: 800,
    minCooldownMs: 4000,
    run: async () => {
      const needHistory = this.syncReloadNeedsHistory;
      this.syncReloadNeedsHistory = false;
      const convs = routerStore.projId > 0 ? await this.loadConversations(routerStore.projId).catch(() => []) : [];
      const curConvId = routerStore.convId;
      const keepCurrent = curConvId > 0 && convs.find((c) => c.id === curConvId)?.dissolved !== true;
      const activeConvId = keepCurrent ? curConvId : (convs.find((c) => !c.dissolved)?.id ?? 0);
      if (activeConvId > 0 && (needHistory || !keepCurrent)) {
        if (routerStore.convId !== activeConvId) routerStore.convId = activeConvId;
        await this.loadHistory(activeConvId).catch(() => []);
      }
    },
  });

  private scheduleSyncReload(reloadHistory = false): void {
    if (reloadHistory) this.syncReloadNeedsHistory = true;
    this.syncScheduler.schedule();
  }
  setDocumentHidden(hidden: boolean): void { this.syncScheduler.setHidden(hidden); }
  clearPendingSyncReload(): void { this.syncScheduler.cancelPending(); this.syncReloadNeedsHistory = false; }
  hasCachedHistory(convId: number): boolean { return Object.prototype.hasOwnProperty.call(this.messagesByConv, convId); }
  onHistoryCacheInvalidate(cb: (evicted: readonly number[] | 'all') => void): () => void {
    this.historyInvalidateListeners.add(cb);
    return () => { this.historyInvalidateListeners.delete(cb); };
  }

  init(): void {
    this.slashCommands = ensureCoreSlashCommands(this.slashCommands);
    if (!this.unsubMsg) {
      this.unsubMsg = pushRouter.onTopic(TOPICS.TOPIC_MSG, (payload) => this.ingestMessagePush(payload));
    }
    if (!this.unsubConv) {
      this.unsubConv = pushRouter.onTopic(TOPICS.TOPIC_CONV, (payload) => {
        if (payload.event === 'sync' || payload.action === 'sync') {
          this.scheduleSyncReload(false);
          return;
        }
        const raw = (payload.conv ?? payload) as Record<string, unknown> | undefined;
        const convId = Number(raw?.id ?? raw?.conv_id ?? 0);
        const projId = Number(raw?.proj_id ?? raw?.projId ?? 0);
        if (convId > 0 && projId > 0 && raw) this.upsertConversation(normalizeConv(raw, projId));
        else if (convId > 0 && projId <= 0) this.scheduleSyncReload(false);
      });
    }
    if (!this.unsubBot) {
      this.unsubBot = pushRouter.onTopic(TOPICS.TOPIC_BOT, (payload) => {
        this.ingestSlashCommandsPush(payload);
      });
    }
  }

  private ingestSlashCommandsPush(payload: Record<string, unknown>): boolean {
    const cmds = parseAcpCommandsPayload(payload);
    if (cmds) {
      this.slashCommands = mergeHarnessSlashCommands(this.slashCommands, cmds);
      return true;
    }
    if (isLegacySlashCommandsNotice(payload)) {
      const botId = Number(payload.bot_id ?? payload.botId ?? 0);
      if (botId > 0) void this.loadSlashCommands(routerStore.projId, routerStore.convId, botId);
      return true;
    }
    return false;
  }

  getPerspective(convId: number): ChatPerspective { return this.perspectiveByConv[convId] ?? 'conv'; }
  setPerspective(convId: number, mode: ChatPerspective): void { this.perspectiveByConv = { ...this.perspectiveByConv, [convId]: mode }; }
  getConversation(convId: number): ConversationItem | undefined { return this.conversations.find((c) => c.id === convId); }
  conversationsByProject(projId: number, includeDissolved = false): ConversationItem[] {
    return this.conversations.filter((c) => c.projId === projId && (includeDissolved || !c.dissolved));
  }
  conversationsForBot(
    botId: number,
    includeDissolved = true,
    opts?: { dmConvId?: number; botName?: string },
  ): ConversationItem[] {
    if (botId <= 0) return [];
    const lowerName = opts?.botName?.trim().toLowerCase() ?? '';
    return this.conversations.filter((c) => {
      if (!includeDissolved && c.dissolved) return false;
      return (
        c.memberBotIds.includes(botId) ||
        Boolean(c.members?.some((m) => m.botId === botId)) ||
        (opts?.dmConvId !== undefined && opts.dmConvId > 0 && c.id === opts.dmConvId) ||
        (!c.isGroup && Boolean(lowerName) && c.title.trim().toLowerCase() === lowerName)
      );
    });
  }
  getMessages(convId: number): ChatMessage[] { return this.messagesByConv[convId] ?? []; }
  getQueuedMessages(convId: number): ChatMessage[] { return this.queuedByConv[convId] ?? []; }
  hasMoreHistory(convId: number): boolean { return Boolean(this.hasMoreByConv[convId]); }
  isLoadingOlder(convId: number): boolean { return Boolean(this.loadingOlderByConv[convId]); }
  getLastTurnStatus(convId: number): string { return this.lastTurnStatusByConv[convId] ?? ''; }

  getStreamingMessage(convId: number, activeMsgId?: number, turnId?: number): ChatMessage | null {
    return findStreamingMessageInList(this.messagesByConv[convId] ?? [], activeMsgId, turnId);
  }

  markRecentBotConvs(ids: readonly number[]): void {
    this.recentBotConvIds = trimRecentBotConvs(this.recentBotConvIds, ids);
  }
  private setConvMessages(convId: number, list: ChatMessage[]): void {
    this.setConvMessagesBatch([{ convId, list }]);
  }
  setConvMessagesBatch(entries: readonly BatchConvMessagesEntry[]): void {
    const res = commitConvMessagesBatch(
      { messagesByConv: this.messagesByConv, queuedByConv: this.queuedByConv, hasMoreByConv: this.hasMoreByConv, lastTurnStatusByConv: this.lastTurnStatusByConv, convLruOrder: this.convLruOrder },
      entries, projectQueuedMessages, () => ({
        activeConvId: routerStore.convId, visibleConvIds: streamStore.visibleConvIds, streamsByConv: streamStore.byConv,
        pendingSendByConv: this.pendingSendByConv, loadingOlderByConv: this.loadingOlderByConv,
        conversations: this.conversations, recentBotConvIds: this.recentBotConvIds, getDraft: (cid) => draftsStore.get(cid),
      }),
    );
    if (!res) return;
    this.messagesByConv = res.messagesByConv;
    this.queuedByConv = res.queuedByConv;
    if (res.hasMoreByConv) this.hasMoreByConv = res.hasMoreByConv;
    if (res.lastTurnStatusByConv) this.lastTurnStatusByConv = res.lastTurnStatusByConv;
    this.convLruOrder = res.convLruOrder;
    if (res.evictedIds.length > 0) for (const cb of this.historyInvalidateListeners) cb(res.evictedIds);
  }

  beginOptimisticPlaceholder(convId: number, botId: number, now?: number): void {
    this.setConvMessages(convId, insertOptimisticPlaceholderInList(this.messagesByConv[convId] ?? [], { convId, botId, now }));
  }

  removeOptimisticPlaceholder(convId: number): void {
    const cur = this.messagesByConv[convId];
    if (!cur || cur.length === 0) return;
    const next = removeOptimisticPlaceholderInList(cur, convId);
    if (next.length !== cur.length) this.setConvMessages(convId, next);
  }

  clearStreamingPlaceholder(convId: number): void {
    const cur = this.messagesByConv[convId];
    if (!cur || cur.length === 0) return;
    const next = cur.filter(
      (m) =>
        !isUnpersistedStreamingPlaceholder(m, convId) &&
        !(m.senderRole === 'assistant' && m.msgStatus === 'streaming' && m.id <= 0),
    );
    if (next.length !== cur.length) this.setConvMessages(convId, next);
  }

  ensureStreamingMessage(opts: { convId: number; msgId: number; msgUid?: string; convSeq: number; turnId: number; turnUid?: string; botId: number; now?: number }): void {
    this.setConvMessages(opts.convId, ensureStreamingMessageInList(this.messagesByConv[opts.convId] ?? [], opts));
  }

  applyStreamingDelta(opts: { convId: number; msgId: number; msgUid?: string; convSeq: number; turnId: number; turnUid?: string; botId: number; events: readonly PendingStreamEvent[]; now?: number }): void {
    this.setConvMessages(opts.convId, applyStreamingDeltaToList(this.messagesByConv[opts.convId] ?? [], opts));
  }

  applyStreamingTool(opts: { convId: number; msgId: number; msgUid?: string; convSeq: number; turnId: number; turnUid?: string; botId: number; tool: StreamToolStepLike; blockSeq?: number; now?: number }): void {
    this.setConvMessages(opts.convId, applyStreamingToolToList(this.messagesByConv[opts.convId] ?? [], opts));
  }

  finalizeStreamingMsg(
    convId: number,
    opts: { msgId: number; msgUid?: string; convSeq?: number; turnId: number; turnUid?: string; botId?: number; msgStatus: MessageLifecycleStatus; finishedAtMs?: number; elapsedMs?: number; isSegment?: boolean; cancelled?: boolean; abortReason?: string; errorCode?: string; errorMessage?: string },
  ): void {
    this.setConvMessages(convId, finalizeStreamingMsgInList(this.messagesByConv[convId] ?? [], { convId, ...opts }));
  }

  hydrateStreamingSnapshot(snap: ResumeMessagePayload): void {
    this.setConvMessages(snap.convId, hydrateStreamingSnapshotInList(this.messagesByConv[snap.convId] ?? [], snap));
  }

  removeMessage(convId: number, msgId: number): void {
    if (msgId <= 0) return;
    const cur = this.messagesByConv[convId];
    if (!cur) return;
    const next = cur.filter((m) => m.id !== msgId);
    if (next.length !== cur.length) this.setConvMessages(convId, next);
  }

  upsertConversation(conv: ConversationItem): void {
    const idx = this.conversations.findIndex((c) => c.id === conv.id);
    if (idx >= 0) this.conversations[idx] = mergeConversationItems(this.conversations[idx], conv);
    else this.conversations = [...this.conversations, conv];
  }

  resolveDirectConvId(botId: number, projId: number, botDmConvId?: number, botName?: string): number {
    return resolveDirectConvIdInList(this.conversations, botId, projId, botDmConvId, botName);
  }

  async loadConversations(projId: number, includeDissolved = false): Promise<ConversationItem[]> {
    const res = await fetchProjectConversationsRpc(projId, includeDissolved, () => this.conversations);
    if (!res.stale) this.conversations = res.all;
    return res.projList;
  }

  async createConversation(input: {
    projId: number;
    title: string;
    isGroup: boolean;
    memberBotIds: number[];
  }): Promise<ConversationItem> {
    const created = await createConversationRpc(input);
    this.upsertConversation(created);
    return created;
  }

  async updateConversation(
    convId: number,
    patch: { title?: string; pinned?: boolean; memberBotIds?: number[] },
  ): Promise<void> {
    await updateConversationRpc(convId, patch);
    const cur = this.getConversation(convId);
    if (cur) {
      this.upsertConversation({
        ...cur,
        title: patch.title !== undefined ? patch.title.trim() : cur.title,
        pinned: patch.pinned !== undefined ? patch.pinned : cur.pinned,
        memberBotIds: patch.memberBotIds ?? cur.memberBotIds,
      });
    }
  }

  async dissolveConversation(convId: number): Promise<void> {
    await dissolveConversationRpc(convId);
    const cur = this.getConversation(convId);
    if (cur) this.upsertConversation({ ...cur, dissolved: true });
  }

  async loadSlashCommands(projId: number, convId: number, botId: number): Promise<SlashCommandItem[]> {
    try {
      const res = await rpcClient.call<{ items?: Array<Record<string, unknown>> }>('chat.slash.list', {
        proj_id: projId,
        conv_id: convId,
        bot_id: botId,
      });
      const parsed = parseSlashListResponse(res.items);
      if (parsed) {
        this.slashCommands = parsed;
        return parsed;
      }
    } catch {
      // keep fallback commands when offline
    }
    return this.slashCommands;
  }

  async execSlashCommand(input: {
    projId: number;
    convId: number;
    botId: number;
    cmd: string;
    args: string;
  }): Promise<{ ok: boolean; output?: string }> {
    const { ok, output, resetTokens } = await runSlashCommandRpc(input);
    if (output) this.vendorNoticeByConv = { ...this.vendorNoticeByConv, [input.convId]: output };
    if (resetTokens !== null) streamStore.applyCompactionReset(input.convId, resetTokens);
    draftsStore.clear(input.convId);
    return { ok, output };
  }

  private isConvActivelyViewed(convId: number): boolean {
    return (
      routerStore.activePane === 'chat' &&
      routerStore.convId === convId &&
      (typeof document === 'undefined' || !document.hidden)
    );
  }

  markConversationRead(convId: number, explicitSeq?: number): void {
    if (convId <= 0) return;
    const conv = this.getConversation(convId);
    if (conv && (conv.unreadCount ?? 0) > 0) this.upsertConversation({ ...conv, unreadCount: 0 });
    if (conv?.kind === 'dm_bot') return;
    const seq = resolveConvReadSeq(conv, this.messagesByConv[convId] ?? [], explicitSeq);
    if (seq > 0) dispatchMonotonicMarkRead(convId, seq);
  }

  upsertMessage(msg: ChatMessage, opts?: { explicitStatus?: boolean }): void {
    const list = upsertMessageAbsorbingPlaceholdersInList(this.messagesByConv[msg.convId] ?? [], msg, opts);
    this.setConvMessages(msg.convId, list);
    if (msg.convSeq > 0 && this.isConvActivelyViewed(msg.convId)) {
      this.markConversationRead(msg.convId, msg.convSeq);
    }
  }

  private applyDispatchedBatch(convId: number, fedMsgIds: readonly number[], fedTurnId: number, fedTurnUid = ''): void {
    this.setConvMessages(convId, applyDispatchedBatchToPipe(this.messagesByConv[convId] ?? [], fedMsgIds, fedTurnId, fedTurnUid));
  }
  private applyRequeuedBatch(convId: number, msgIds: readonly number[]): void {
    this.setConvMessages(convId, applyRequeuedBatchToPipe(this.messagesByConv[convId] ?? [], msgIds));
  }

  ingestMessagePush(payload: Record<string, unknown>): void {
    dispatchChatMessagePush(payload, {
      scheduleSyncReload: (reloadHistory) => this.scheduleSyncReload(reloadHistory),
      ingestSlashCommandsPush: (p) => this.ingestSlashCommandsPush(p),
      getMessages: (convId) => this.getMessages(convId),
      removeMessage: (convId, msgId) => this.removeMessage(convId, msgId),
      removeOptimisticPlaceholder: (convId) => this.removeOptimisticPlaceholder(convId),
      upsertMessage: (msg, opts) => this.upsertMessage(msg, opts),
      applyDispatchedBatch: (convId, fedIds, fedTurnId, fedTurnUid) => this.applyDispatchedBatch(convId, fedIds, fedTurnId, fedTurnUid),
      applyRequeuedBatch: (convId, msgIds) => this.applyRequeuedBatch(convId, msgIds),
      hasPendingSend: (convId) => this.pendingSendByConv.has(convId),
      isVisibleConv: (convId) => streamStore.isVisibleConv(convId),
      reloadHistory: (convId) => void this.loadHistory(convId).catch(() => {}),
    });
  }

  async loadHistory(convId: number, limit?: number): Promise<ChatMessage[]> {
    const pageLimit = limit && limit > 0 ? limit : DEFAULT_HISTORY_PAGE_LIMIT;
    const page = await fetchChatHistoryPage(convId, { limit: pageLimit });
    // BF-643-N3 + BF-722: Merge live streaming & already-paginated older messages BEFORE settling hot turn.
    const hotBeforeSettle = streamStore.getHot(convId);
    const prevExisting = this.messagesByConv[convId] ?? [];
    const prevHasMore = Object.prototype.hasOwnProperty.call(this.hasMoreByConv, convId)
      ? this.hasMoreByConv[convId]
      : undefined;
    const nextItems = mergeHistoryWithLiveStreamingInList(prevExisting, page.items, hotBeforeSettle);
    this.setConvMessages(convId, nextItems);
    const settleTarget = resolveTerminalStreamMatchFromHistory(page, hotBeforeSettle);
    if (settleTarget) {
      streamStore.finishConv(convId, {
        finalMsgId: settleTarget.id,
        turnId: settleTarget.turnId,
        turnUid: settleTarget.turnUid,
        msgStatus: settleTarget.msgStatus,
      });
    }
    const nextHasMore = resolveLatestHistoryHasMore({
      existing: prevExisting, prevHasMore, fetched: page.items, merged: nextItems,
      pageHasMore: page.hasMore, rawCount: page.rawCount, pageLimit,
    });
    this.hasMoreByConv = { ...this.hasMoreByConv, [convId]: nextHasMore };
    if (page.lastTurnStatus !== null) {
      this.lastTurnStatusByConv = { ...this.lastTurnStatusByConv, [convId]: page.lastTurnStatus };
    }
    if (this.isConvActivelyViewed(convId)) this.markConversationRead(convId);
    return nextItems;
  }

  async loadOlderHistory(convId: number, limit = DEFAULT_HISTORY_PAGE_LIMIT): Promise<number> {
    if (this.loadingOlderByConv[convId]) return 0;
    const existing = this.messagesByConv[convId] ?? [];
    const beforeSeq = findOldestPositiveConvSeq(existing);
    if (beforeSeq <= 0) {
      this.hasMoreByConv = { ...this.hasMoreByConv, [convId]: false };
      return 0;
    }
    this.loadingOlderByConv = { ...this.loadingOlderByConv, [convId]: true };
    try {
      const page = await fetchChatHistoryPage(convId, { limit, beforeSeq });
      const { merged, addedCount } = mergeOlderHistoryPage(this.messagesByConv[convId] ?? existing, page.items);
      this.setConvMessages(convId, merged);
      const pageHasMore = typeof page.hasMore === 'boolean' ? page.hasMore : page.rawCount >= limit;
      this.hasMoreByConv = { ...this.hasMoreByConv, [convId]: pageHasMore && addedCount > 0 };
      return addedCount;
    } finally {
      this.loadingOlderByConv = { ...this.loadingOlderByConv, [convId]: false };
    }
  }

  async sendMessage(
    convId: number,
    content: string,
    opts?: {
      botId?: number;
      senderType?: 'human' | 'bot';
      senderBotId?: number;
      senderName?: string;
      replyToMsgId?: number;
      attachments?: Array<Record<string, unknown>>;
      deliveryMode?: MessageDeliveryMode;
      adoptOptimistic?: boolean;
    },
  ): Promise<ChatMessage> {
    const trimmed = content.trim();
    const hasAtt = Boolean(opts?.attachments && opts.attachments.length > 0);
    if (!trimmed && !hasAtt) throw new Error('消息内容不能为空');
    const clientMsgId = generateClientMsgId();
    const { baselineMsgId, baselineConvSeq } = computeSendBaseline(this.messagesByConv[convId] ?? []);
    const conv = this.getConversation(convId);
    const resolvedBotId = resolveTargetBotIdForSend(conv?.memberBotIds ?? [], opts);
    const skipGroupZeroBotOptimistic = conv?.isGroup === true && resolvedBotId <= 0;
    // BF-643-N3: Insert optimistic user bubble immediately & skip beginOptimisticSend when conv/bot already busy!
    const isBotSender = opts?.senderType === 'bot' && Boolean(opts?.senderBotId && opts.senderBotId > 0);
    const optimisticMsg: ChatMessage = {
      id: 0,
      convId,
      convSeq: 0,
      clientMsgId,
      senderRole: isBotSender ? 'assistant' : 'user',
      ...(isBotSender ? { senderBotId: opts!.senderBotId } : {}),
      senderName: isBotSender ? (opts?.senderName || 'Bot') : '我',
      content: trimmed,
      ...(opts?.replyToMsgId ? { replyToMsgId: opts.replyToMsgId } : {}),
      ...(opts?.deliveryMode === 'steer' ? { steered: true } : {}),
      queueState: opts?.deliveryMode === 'queue' ? 'QUEUED' : 'SENT',
      msgStatus: 'done',
      status: opts?.deliveryMode === 'queue' ? 'QUEUED' : 'SENT',
      createdAtMs: Date.now(),
    };
    this.upsertMessage(optimisticMsg, { explicitStatus: opts?.deliveryMode === 'queue' });

    const adoptedOptimistic =
      opts?.adoptOptimistic === true && streamStore.getHot(convId)?.optimistic === true;
    const alreadyBusy =
      (!adoptedOptimistic && streamStore.getHot(convId)?.active === true) ||
      (resolvedBotId > 0 && presenceStore.isBusy(resolvedBotId)) ||
      opts?.deliveryMode === 'steer' || opts?.deliveryMode === 'queue';
    let startedOptimistic = false;
    if (adoptedOptimistic) {
      streamStore.updateOptimisticSend(convId, { baselineMsgId, baselineConvSeq });
      startedOptimistic = true;
    } else if (!alreadyBusy && !skipGroupZeroBotOptimistic) {
      startedOptimistic = streamStore.beginOptimisticSend(convId, {
        botId: resolvedBotId,
        baselineMsgId,
        baselineConvSeq,
      });
    }
    this.pendingSendByConv.add(convId);
    try {
      const res = await execSendChatMessageRpc({ convId, clientMsgId, trimmed, opts });
      const { sent, explicitStatus } = normalizeSendMessageAck({
        convId,
        clientMsgId,
        trimmed,
        senderType: opts?.senderType,
        senderBotId: opts?.senderBotId,
        senderName: opts?.senderName,
        replyToMsgId: opts?.replyToMsgId,
        attachments: hasAtt ? opts!.attachments : undefined,
        existingList: this.messagesByConv[convId] ?? [],
        activeStream: streamStore.getHot(convId),
        res,
      });
      this.upsertMessage(sent, { explicitStatus });
      if (startedOptimistic && streamStore.getHot(convId)?.optimistic) {
        if (res.exec_device_offline === true || (sent.queueState ?? sent.status) === 'QUEUED') {
          streamStore.clearOptimistic(convId);
        } else {
          streamStore.updateOptimisticSend(convId, {
            turnId: res.turn_id,
            baselineMsgId: Math.max(baselineMsgId, sent.id),
            baselineConvSeq: Math.max(baselineConvSeq, sent.convSeq),
          });
        }
      }
      if (res.exec_device_offline !== true && (sent.queueState ?? sent.status) !== 'QUEUED') {
        streamStore.schedulePostSendProbe(convId, {
          turnId: res.turn_id,
          hasNewReply: () =>
            sent.id > 0 &&
            (this.messagesByConv[convId] ?? []).some(
              (m) =>
                m.senderRole === 'assistant' &&
                !m.isTurnTrace &&
                m.msgKind !== 'turn_trace' &&
                m.id > sent.id,
            ),
          onFallbackReload: () => this.loadHistory(convId),
        });
      }
      draftsStore.clear(convId);
      return sent;
    } catch (err) {
      // Remove unpersisted optimistic message on transport/RPC error.
      const curList = this.messagesByConv[convId] ?? [];
      const cleaned = curList.filter((m) => !(m.id <= 0 && m.clientMsgId === clientMsgId));
      if (cleaned.length !== curList.length) this.setConvMessages(convId, cleaned);
      if (startedOptimistic) streamStore.clearOptimistic(convId);
      throw err;
    } finally {
      this.pendingSendByConv.delete(convId);
    }
  }

  async withdrawQueuedMessage(convId: number, msg: ChatMessage): Promise<boolean> {
    this.withdrawError = null;
    const res = await execWithdrawQueuedRpc(convId, msg, () => {
      this.upsertMessage({ ...msg, queueState: 'WITHDRAWN', status: 'WITHDRAWN' }, { explicitStatus: true });
    });
    this.withdrawError = res.error;
    return res.ok;
  }
  async promoteQueuedMessage(convId: number, msg: ChatMessage): Promise<boolean> {
    if (msg.id <= 0 || this.promotingMsgIds[msg.id]) return false;
    this.promoteError = null;
    this.promotingMsgIds = { ...this.promotingMsgIds, [msg.id]: true };
    try {
      const res = await execPromoteQueuedRpc(convId, msg, {
        convUid: this.getConversation(convId)?.convUid,
        onAlreadyDispatched: () => void this.loadHistory(convId).catch(() => undefined),
      });
      this.promoteError = res.error;
      return res.ok;
    } finally {
      const { [msg.id]: _drop, ...rest } = this.promotingMsgIds;
      this.promotingMsgIds = rest;
    }
  }

  async searchHistory(convId: number, query: string): Promise<ChatMessage[]> {
    this.searchQuery = query;
    const trimmed = query.trim();
    if (!trimmed) { this.searchResults = []; return []; }
    const sorted = await searchChatHistoryRpc(convId, trimmed, this.messagesByConv[convId] ?? []);
    this.searchResults = sorted;
    return sorted;
  }

  clearSearch(): void { this.searchQuery = ''; this.searchResults = []; }

  resetForHostSwitch(): void {
    this.syncScheduler.reset();
    this.syncReloadNeedsHistory = false;
    this.pendingSendByConv.clear();
    this.recentBotConvIds.clear();
    this.convLruOrder = [];
    resetConvOpsForHostSwitch();
    this.conversations = []; this.messagesByConv = {}; this.queuedByConv = {};
    this.hasMoreByConv = {}; this.loadingOlderByConv = {}; this.lastTurnStatusByConv = {};
    this.searchResults = []; this.searchQuery = ''; this.vendorNoticeByConv = {};
    this.withdrawError = null; this.promoteError = null; this.promotingMsgIds = {};
    for (const cb of this.historyInvalidateListeners) cb('all');
  }

  async stopActiveTurn(convId: number, botId: number, botUid = ''): Promise<void> {
    const hot = streamStore.getHot(convId);
    const effectiveBotId = botId > 0 ? botId : (hot?.botId ?? 0);
    const turnId = hot?.turnId ?? 0;
    if (effectiveBotId <= 0) { streamStore.finishConv(convId, { cancelled: true }); return; }
    try {
      const res = await cancelActiveTurnRpc(convId, effectiveBotId, turnId, hot?.turnUid ?? '', botUid);
      const noBackendTurn = turnId <= 0 || res?.cancelled === 0 || res?.cancelled === false || res?.active === false || res?.ok === false;
      if (noBackendTurn) streamStore.finishConv(convId, { cancelled: true });
    } catch {
      if (turnId <= 0) streamStore.finishConv(convId, { cancelled: true });
      else throw new Error('停止生成失败');
    }
  }
}

export const CHAT_MSG_PROMOTE_METHOD = 'chat.msg.promote';
export const CHAT_MSG_PROMOTE_LINK_ID = 5937;
const ERR_PROMOTE_EXEC_OFFLINE = BF_ERRORS.BF_CHAT_E_EXEC_OFFLINE ?? -207003;
const ERR_PROMOTE_ALREADY_DISPATCHED = BF_ERRORS.BF_CHAT_E_ALREADY_DISPATCHED ?? -207011;

export interface PromoteQueuedResult {
  ok: boolean;
  action?: 'dispatched' | 'steered' | 'interrupted';
  alreadyDispatched?: boolean;
  error: string | null;
}

export async function execPromoteQueuedRpc(
  convId: number,
  msg: ChatMessage,
  opts?: { convUid?: string; onAlreadyDispatched?: () => void },
): Promise<PromoteQueuedResult> {
  const params: Record<string, unknown> = {
    conv_id: convId,
    msg_id: msg.id,
    ...(opts?.convUid?.trim() ? { conv_uid: opts.convUid.trim() } : {}),
    ...(msg.msgUid?.trim() ? { msg_uid: msg.msgUid.trim() } : {}),
  };
  try {
    const res = await rpcClient.call<{
      ok?: boolean;
      action?: 'dispatched' | 'steered' | 'interrupted';
      msg_id?: number;
      conv_id?: number;
    }>(CHAT_MSG_PROMOTE_METHOD as RpcMethodName, params);
    return { ok: res?.ok !== false, action: res?.action, error: null };
  } catch (err) {
    if (err instanceof RpcError) {
      if (err.code === ERR_PROMOTE_EXEC_OFFLINE || err.code === -207003) {
        return { ok: false, error: '执行设备离线，消息保留在待发队列' };
      }
      if (err.code === ERR_PROMOTE_ALREADY_DISPATCHED || err.code === -207011) {
        opts?.onAlreadyDispatched?.();
        return { ok: false, alreadyDispatched: true, error: 'AI 已开始处理' };
      }
    }
    return { ok: false, error: formatRpcError(err, '插队发送失败') };
  }
}

export const chatStore = new ChatStore();
registerStreamMessageSink(chatStore);

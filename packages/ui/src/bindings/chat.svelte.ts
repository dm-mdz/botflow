import { rpcClient } from '../rpc/client';
import { getHostPlatform, hostBridge, type MemoryPressureLevel } from '../rpc/host_bridge';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { createConversationRpc, DEFAULT_HISTORY_PAGE_LIMIT, discoverProjectDissolvedConvs, dispatchMonotonicMarkRead, dissolveConversationRpc, fetchProjectConversationsRpc, filterConversationsForBot, getConvListHostGeneration, isHumanDirectConv, isStrictDmHumanConv, resolveConvReadSeq, resolveDirectConvIdInList, searchChatHistoryRpc, updateConversationRpc } from './chat_history';
import { getAdaptiveConvLruLimit, trimRecentBotConvs, type BatchConvMessagesEntry } from './chat_lru';
import { mergeConversationItems, normalizeConv, type ChatMessage, type ChatMessageCardMeta, type ChatPerspective, type ConvMemberInfo, type ConversationItem, type MessageDeliveryMode, type MessageLifecycleStatus, type MessageQueueState, type SlashCommandItem } from './chat_normalizers';
import { cancelActiveTurnRpc, CHAT_MSG_PROMOTE_LINK_ID, CHAT_MSG_PROMOTE_METHOD, execPromoteQueuedRpc, execWithdrawQueuedRpc, runStopActiveTurnFlow, type PromoteQueuedResult } from './chat_send_actions';
import { buildInitialSlashCommands, ensureCoreSlashCommands, isLegacySlashCommandsNotice, mergeHarnessSlashCommands, parseAcpCommandsPayload, parseSlashListResponse, runSlashCommandRpc } from './chat_slash_helpers';
import { applyConvMessagesBatchUpdate, applyMemoryPressureEviction, dispatchChatMessagePush, pruneConvMessagesLocal, resetChatStoreForHostSwitch, runChatStoreLoadHistory, runChatStoreSendMessage, runLoadOlderHistoryFlow, runPromoteQueuedAction, type ChatCacheState, type ChatProtectedContext } from './chat_store_reset';
import { applyDispatchedBatchToPipe, applyRequeuedBatchToPipe, applyStreamingDeltaToList, applyStreamingToolToList, compareOrderedChatMessages, ensureStreamingMessageInList, finalizeAllStreamingRowsInList, finalizeStreamingMsgInList, findStreamingMessageInList, hydrateStreamingSnapshotInList, insertOptimisticPlaceholderInList, isNonOfflineDirectInterruptOrSteer, isUnpersistedStreamingPlaceholder, mergeHistoryWithLiveStreamingInList, projectQueuedMessages, removeOptimisticPlaceholderInList, upsertMessageAbsorbingPlaceholdersInList, upsertOrderedMessage } from './chat_stream_merge';
import { draftsStore } from './drafts.svelte';
import { routerStore } from './router.svelte';
import { streamStore } from './stream.svelte';
import type { PendingStreamEvent } from './stream_batcher';
import { registerStreamMessageSink, type ResumeMessagePayload, type StreamToolStepLike } from './stream_turn_helpers';
import { SyncRefreshScheduler } from './sync_refresh_coordinator';

export { CHAT_MSG_PROMOTE_LINK_ID, CHAT_MSG_PROMOTE_METHOD, compareOrderedChatMessages, discoverProjectDissolvedConvs, execPromoteQueuedRpc, execWithdrawQueuedRpc, getConvListHostGeneration, isHumanDirectConv, isNonOfflineDirectInterruptOrSteer, isStrictDmHumanConv, mergeHistoryWithLiveStreamingInList, projectQueuedMessages, upsertOrderedMessage };
export type { ChatMessage, ChatMessageCardMeta, ChatPerspective, ConvMemberInfo, ConversationItem, MessageDeliveryMode, MessageLifecycleStatus, MessageQueueState, PromoteQueuedResult, SlashCommandItem };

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
  private memoryPressureUnsub: (() => void) | null = null;
  private syncReloadNeedsHistory = false;
  private pendingSendByConv = new Set<number>();
  private pendingQueueReconcileInFlight = new Set<number>();
  private pendingQueueReconcileAt = new Map<number, number>();
  private recentBotConvIds = new Set<number>();
  private convLruOrder: number[] = [];
  private historyInvalidateListeners = new Set<(evicted: readonly number[] | 'all') => void>();
  private syncScheduler = new SyncRefreshScheduler({
    initialDebounceMs: 800, minCooldownMs: 4000,
    run: async () => {
      const needHistory = this.syncReloadNeedsHistory;
      this.syncReloadNeedsHistory = false;
      const convs = routerStore.projId > 0 ? await this.loadConversations(routerStore.projId).catch(() => []) : [];
      const keep = routerStore.convId > 0 && convs.find((c) => c.id === routerStore.convId)?.dissolved !== true;
      const activeId = keep ? routerStore.convId : (convs.find((c) => !c.dissolved)?.id ?? 0);
      if (activeId > 0 && (needHistory || !keep)) {
        if (routerStore.convId !== activeId) routerStore.convId = activeId;
        await this.loadHistory(activeId).catch(() => []);
      }
    },
  });
  private scheduleSyncReload(h = false): void {
    if (h) this.syncReloadNeedsHistory = true;
    this.syncScheduler.schedule();
  }
  setDocumentHidden(hidden: boolean): void { this.syncScheduler.setHidden(hidden); }
  clearPendingSyncReload(): void {
    this.syncScheduler.cancelPending();
    this.syncReloadNeedsHistory = false;
  }
  hasCachedHistory(cid: number): boolean { return Object.prototype.hasOwnProperty.call(this.messagesByConv, cid); }
  onHistoryCacheInvalidate(cb: (evicted: readonly number[] | 'all') => void): () => void {
    this.historyInvalidateListeners.add(cb);
    return () => { this.historyInvalidateListeners.delete(cb); };
  }
  init(): void {
    this.slashCommands = ensureCoreSlashCommands(this.slashCommands);
    if (!this.unsubMsg) this.unsubMsg = pushRouter.onTopic(TOPICS.TOPIC_MSG, (p) => this.ingestMessagePush(p));
    if (!this.unsubConv) this.unsubConv = pushRouter.onTopic(TOPICS.TOPIC_CONV, (p) => this.onConvPush(p));
    if (!this.unsubBot) this.unsubBot = pushRouter.onTopic(TOPICS.TOPIC_BOT, (p) => this.ingestSlashCommandsPush(p));
  }
  private onConvPush(p: Record<string, unknown>): void {
    if (p.event === 'sync' || p.action === 'sync') return this.scheduleSyncReload(false);
    const raw = (p.conv ?? p) as Record<string, unknown> | undefined;
    const cid = Number(raw?.id ?? raw?.conv_id ?? 0);
    const pid = Number(raw?.proj_id ?? raw?.projId ?? 0);
    if (cid > 0 && pid > 0 && raw) this.upsertConversation(normalizeConv(raw, pid));
    else if (cid > 0) this.scheduleSyncReload(false);
  }
  private ingestSlashCommandsPush(payload: Record<string, unknown>): boolean {
    const cmds = parseAcpCommandsPayload(payload);
    if (cmds) {
      this.slashCommands = mergeHarnessSlashCommands(this.slashCommands, cmds);
      return true;
    }
    if (!isLegacySlashCommandsNotice(payload)) return false;
    const bid = Number(payload.bot_id ?? payload.botId ?? 0);
    if (bid > 0) void this.loadSlashCommands(routerStore.projId, routerStore.convId, bid);
    return true;
  }
  getPerspective(cid: number): ChatPerspective { return this.perspectiveByConv[cid] ?? 'conv'; }
  setPerspective(cid: number, mode: ChatPerspective): void { this.perspectiveByConv = { ...this.perspectiveByConv, [cid]: mode }; }
  getConversation(cid: number): ConversationItem | undefined { return this.conversations.find((c) => c.id === cid); }
  conversationsByProject(pid: number, inc = false): ConversationItem[] { return this.conversations.filter((c) => c.projId === pid && (inc || !c.dissolved)); }
  conversationsForBot(bid: number, inc = true, opts?: { dmConvId?: number; botName?: string }): ConversationItem[] { return filterConversationsForBot(this.conversations, bid, inc, opts); }
  getMessages(cid: number): ChatMessage[] { return this.messagesByConv[cid] ?? []; }
  getQueuedMessages(cid: number): ChatMessage[] { return this.queuedByConv[cid] ?? []; }
  hasMoreHistory(cid: number): boolean { return Boolean(this.hasMoreByConv[cid]); }
  isLoadingOlder(cid: number): boolean { return Boolean(this.loadingOlderByConv[cid]); }
  getLastTurnStatus(cid: number): string { return this.lastTurnStatusByConv[cid] ?? ''; }
  getStreamingMessage(cid: number, mid?: number, tid?: number): ChatMessage | null { return findStreamingMessageInList(this.messagesByConv[cid] ?? [], mid, tid); }
  markRecentBotConvs(ids: readonly number[]): void { this.recentBotConvIds = trimRecentBotConvs(this.recentBotConvIds, ids); }
  resolveDirectConvId(bid: number, pid: number, dmId?: number, _botName?: string): number { return resolveDirectConvIdInList(this.conversations, bid, pid, dmId); }
  private setConvMessages(cid: number, list: ChatMessage[]): void { this.setConvMessagesBatch([{ convId: cid, list }]); }
  private getCacheState(): ChatCacheState { return { messagesByConv: this.messagesByConv, queuedByConv: this.queuedByConv, hasMoreByConv: this.hasMoreByConv, lastTurnStatusByConv: this.lastTurnStatusByConv, convLruOrder: this.convLruOrder }; }
  private getProtectedCtx(): ChatProtectedContext { return { activeConvId: routerStore.convId, visibleConvIds: streamStore.visibleConvIds, streamsByConv: streamStore.byConv, pendingSendByConv: this.pendingSendByConv, loadingOlderByConv: this.loadingOlderByConv, conversations: this.conversations, recentBotConvIds: this.recentBotConvIds, getDraft: (cid) => draftsStore.get(cid) }; }
  private commitCacheState(next: ChatCacheState, evictedIds: readonly number[]): void {
    Object.assign(this, next);
    if (evictedIds.length > 0) for (const cb of this.historyInvalidateListeners) cb(evictedIds);
  }
  handleMemoryPressure(level: MemoryPressureLevel = 'warning'): number[] {
    const { next, evictedIds } = applyMemoryPressureEviction(this.getCacheState(), this.getProtectedCtx(), level, getAdaptiveConvLruLimit(getHostPlatform()));
    if (evictedIds.length > 0) this.commitCacheState(next, evictedIds);
    if (level === 'critical' && routerStore.convId > 0) this.pruneOnBottomRepin(routerStore.convId);
    return evictedIds;
  }
  pruneOnBottomRepin(cid: number, maxKeep?: number): boolean {
    const pruned = pruneConvMessagesLocal(this.messagesByConv, this.hasMoreByConv, cid, maxKeep);
    return pruned ? (Object.assign(this, pruned), true) : false;
  }
  setConvMessagesBatch(entries: readonly BatchConvMessagesEntry[]): void {
    if (!this.memoryPressureUnsub) this.memoryPressureUnsub = hostBridge.onMemoryPressure?.((lvl) => this.handleMemoryPressure(lvl)) ?? null;
    const res = applyConvMessagesBatchUpdate(this.getCacheState(), entries, () => this.getProtectedCtx(), getAdaptiveConvLruLimit(getHostPlatform()));
    if (res) this.commitCacheState(res.next, res.evictedIds);
  }
  beginOptimisticPlaceholder(cid: number, botId: number, now?: number): void { this.setConvMessages(cid, insertOptimisticPlaceholderInList(this.messagesByConv[cid] ?? [], { convId: cid, botId, now })); }
  removeOptimisticPlaceholder(cid: number): void {
    const cur = this.messagesByConv[cid];
    if (cur?.length) this.setConvMessages(cid, removeOptimisticPlaceholderInList(cur, cid));
  }
  clearStreamingPlaceholder(cid: number): void {
    const cur = this.messagesByConv[cid];
    if (cur?.length) this.setConvMessages(cid, cur.filter((m) => !isUnpersistedStreamingPlaceholder(m, cid) && !(m.senderRole === 'assistant' && m.msgStatus === 'streaming' && m.id <= 0)));
  }
  ensureStreamingMessage(o: { convId: number; msgId: number; msgUid?: string; convSeq: number; turnId: number; turnUid?: string; botId: number; now?: number }): void { this.setConvMessages(o.convId, ensureStreamingMessageInList(this.messagesByConv[o.convId] ?? [], o)); }
  applyStreamingDelta(o: { convId: number; msgId: number; msgUid?: string; convSeq: number; turnId: number; turnUid?: string; botId: number; events: readonly PendingStreamEvent[]; now?: number }): void { this.setConvMessages(o.convId, applyStreamingDeltaToList(this.messagesByConv[o.convId] ?? [], o)); }
  applyStreamingTool(o: { convId: number; msgId: number; msgUid?: string; convSeq: number; turnId: number; turnUid?: string; botId: number; tool: StreamToolStepLike; blockSeq?: number; now?: number }): void { this.setConvMessages(o.convId, applyStreamingToolToList(this.messagesByConv[o.convId] ?? [], o)); }
  finalizeStreamingMsg(cid: number, o: { msgId: number; msgUid?: string; convSeq?: number; turnId: number; turnUid?: string; botId?: number; msgStatus: MessageLifecycleStatus; finishedAtMs?: number; elapsedMs?: number; isSegment?: boolean; cancelled?: boolean; abortReason?: string; errorCode?: string; errorMessage?: string }): void { this.setConvMessages(cid, finalizeStreamingMsgInList(this.messagesByConv[cid] ?? [], { convId: cid, ...o })); }
  finalizeAllStreamingRows(cid: number, status: 'done' | 'cancelled' | 'error' = 'done'): void {
    const cur = this.messagesByConv[cid];
    const res = cur?.length ? finalizeAllStreamingRowsInList(cur, status) : null;
    if (res?.changed) this.setConvMessages(cid, res.list);
  }
  hydrateStreamingSnapshot(snap: ResumeMessagePayload): void { this.setConvMessages(snap.convId, hydrateStreamingSnapshotInList(this.messagesByConv[snap.convId] ?? [], snap)); }
  removeMessage(cid: number, mid: number): void {
    const cur = mid > 0 ? this.messagesByConv[cid] : undefined;
    if (cur && cur.some((m) => m.id === mid)) this.setConvMessages(cid, cur.filter((m) => m.id !== mid));
  }
  upsertConversation(conv: ConversationItem): void {
    const idx = this.conversations.findIndex((c) => c.id === conv.id);
    this.conversations = idx >= 0 ? this.conversations.map((c, i) => (i === idx ? mergeConversationItems(c, conv) : c)) : [...this.conversations, conv];
  }
  async loadConversations(pid: number, inc = false): Promise<ConversationItem[]> {
    const res = await fetchProjectConversationsRpc(pid, inc, () => this.conversations);
    if (!res.stale) this.conversations = res.all;
    return res.projList;
  }
  async createConversation(input: { projId: number; title: string; isGroup: boolean; memberBotIds: number[] }): Promise<ConversationItem> {
    const created = await createConversationRpc(input);
    this.upsertConversation(created);
    return created;
  }
  async updateConversation(cid: number, patch: { title?: string; pinned?: boolean; memberBotIds?: number[] }): Promise<void> {
    await updateConversationRpc(cid, patch);
    const cur = this.getConversation(cid);
    if (cur) this.upsertConversation({ ...cur, title: patch.title !== undefined ? patch.title.trim() : cur.title, pinned: patch.pinned ?? cur.pinned, memberBotIds: patch.memberBotIds ?? cur.memberBotIds });
  }
  async dissolveConversation(cid: number): Promise<void> {
    await dissolveConversationRpc(cid);
    const cur = this.getConversation(cid);
    if (cur) this.upsertConversation({ ...cur, dissolved: true });
  }
  async loadSlashCommands(projId: number, convId: number, botId: number): Promise<SlashCommandItem[]> {
    const res = await rpcClient.call<{ items?: Array<Record<string, unknown>> }>('chat.slash.list', { proj_id: projId, conv_id: convId, bot_id: botId }).catch(() => null);
    const parsed = res ? parseSlashListResponse(res.items) : null;
    if (parsed) this.slashCommands = parsed;
    return this.slashCommands;
  }
  async execSlashCommand(input: { projId: number; convId: number; botId: number; cmd: string; args: string }): Promise<{ ok: boolean; output?: string }> {
    const { ok, output, resetTokens } = await runSlashCommandRpc(input);
    if (output) this.vendorNoticeByConv = { ...this.vendorNoticeByConv, [input.convId]: output };
    if (resetTokens !== null) streamStore.applyCompactionReset(input.convId, resetTokens);
    draftsStore.clear(input.convId);
    return { ok, output };
  }
  private isConvActivelyViewed(cid: number): boolean { return routerStore.activePane === 'chat' && routerStore.convId === cid && (typeof document === 'undefined' || !document.hidden); }
  markConversationRead(cid: number, explicitSeq?: number): void {
    if (cid <= 0) return;
    const conv = this.getConversation(cid);
    if (conv && (conv.unreadCount ?? 0) > 0) this.upsertConversation({ ...conv, unreadCount: 0 });
    if (conv?.kind === 'dm_bot') return;
    const seq = resolveConvReadSeq(conv, this.messagesByConv[cid] ?? [], explicitSeq);
    if (seq > 0) dispatchMonotonicMarkRead(cid, seq);
  }
  upsertMessage(msg: ChatMessage, opts?: { explicitStatus?: boolean }): void {
    this.setConvMessages(msg.convId, upsertMessageAbsorbingPlaceholdersInList(this.messagesByConv[msg.convId] ?? [], msg, opts));
    if (msg.convSeq > 0 && this.isConvActivelyViewed(msg.convId)) this.markConversationRead(msg.convId, msg.convSeq);
  }
  ingestMessagePush(payload: Record<string, unknown>): void {
    const raw = (payload.message ?? payload.msg ?? payload) as Record<string, unknown>;
    const repCid = Number(raw.convId ?? raw.conv_id ?? payload.convId ?? payload.conv_id ?? 0);
    const curMid = Number(raw.id ?? raw.msg_id ?? payload.id ?? payload.msg_id ?? 0);
    const repMid = Number(payload.replaced_msg_id ?? payload.replacedMsgId ?? raw.replaced_msg_id ?? raw.replacedMsgId ?? 0);
    if (repCid > 0 && repMid > 0 && repMid !== curMid) { this.removeMessage(repCid, repMid); streamStore.unbindDeletedMsg(repCid, repMid); }
    dispatchChatMessagePush(payload, {
      scheduleSyncReload: (h) => this.scheduleSyncReload(h), ingestSlashCommandsPush: (p) => this.ingestSlashCommandsPush(p),
      getMessages: (cid) => this.getMessages(cid), removeMessage: (cid, mid) => this.removeMessage(cid, mid),
      removeOptimisticPlaceholder: (cid) => this.removeOptimisticPlaceholder(cid), upsertMessage: (m, o) => this.upsertMessage(m, o),
      applyDispatchedBatch: (cid, ids, tid, tuid) => this.setConvMessages(cid, applyDispatchedBatchToPipe(this.messagesByConv[cid] ?? [], ids, tid, tuid)),
      applyRequeuedBatch: (cid, ids) => this.setConvMessages(cid, applyRequeuedBatchToPipe(this.messagesByConv[cid] ?? [], ids)),
      hasPendingSend: (cid) => this.pendingSendByConv.has(cid), isVisibleConv: (cid) => streamStore.isVisibleConv(cid), reloadHistory: (cid) => void this.loadHistory(cid).catch(() => {}),
      reconcilePendingQueueIfNeeded: (cid) => this.onTurnFinishedWithPendingQueue(cid),
    });
  }
  onTurnFinishedWithPendingQueue(cid: number): void {
    if (cid <= 0 || this.pendingQueueReconcileInFlight.has(cid)) return;
    const queued = this.queuedByConv[cid];
    if (!queued || !queued.some((m) => m.execDeviceOffline !== true)) return;
    const now = Date.now();
    if (now - (this.pendingQueueReconcileAt.get(cid) ?? 0) < 1500) return;
    this.pendingQueueReconcileAt.set(cid, now);
    this.pendingQueueReconcileInFlight.add(cid);
    void this.loadHistory(cid).catch(() => undefined).finally(() => { this.pendingQueueReconcileInFlight.delete(cid); });
  }
  loadHistory(cid: number, limit?: number): Promise<ChatMessage[]> {
    return runChatStoreLoadHistory(cid, limit, {
      getExistingMessages: (id) => this.messagesByConv[id] ?? [], getPrevHasMore: (id) => (Object.prototype.hasOwnProperty.call(this.hasMoreByConv, id) ? this.hasMoreByConv[id] : undefined),
      commitHistory: (id, items, more, st) => {
        this.setConvMessages(id, items);
        this.hasMoreByConv = { ...this.hasMoreByConv, [id]: more };
        if (st !== null) this.lastTurnStatusByConv = { ...this.lastTurnStatusByConv, [id]: st };
        if (this.isConvActivelyViewed(id)) this.markConversationRead(id);
      },
    });
  }
  loadOlderHistory(cid: number, limit = DEFAULT_HISTORY_PAGE_LIMIT): Promise<number> { return runLoadOlderHistoryFlow(cid, limit, { isLoading: (id) => Boolean(this.loadingOlderByConv[id]), setLoading: (id, v) => { this.loadingOlderByConv = { ...this.loadingOlderByConv, [id]: v }; }, getMessages: (id) => this.messagesByConv[id] ?? [], setMessages: (id, list) => this.setConvMessages(id, list), setHasMore: (id, v) => { this.hasMoreByConv = { ...this.hasMoreByConv, [id]: v }; } }); }
  sendMessage(cid: number, content: string, opts?: Parameters<typeof runChatStoreSendMessage>[2]): Promise<ChatMessage> { return runChatStoreSendMessage(cid, content, opts, { getMessages: (id) => this.messagesByConv[id] ?? [], setMessages: (id, list) => this.setConvMessages(id, list), upsertMessage: (m, o) => this.upsertMessage(m, o), getConvMeta: (id) => this.getConversation(id), addPendingSend: (id) => { this.pendingSendByConv.add(id); }, deletePendingSend: (id) => { this.pendingSendByConv.delete(id); }, clearDraft: (id) => draftsStore.clear(id) }); }
  async withdrawQueuedMessage(cid: number, msg: ChatMessage): Promise<boolean> {
    this.withdrawError = null;
    const res = await execWithdrawQueuedRpc(cid, msg, () => this.upsertMessage({ ...msg, queueState: 'WITHDRAWN', status: 'WITHDRAWN', canWithdraw: false, canPromote: false }, { explicitStatus: true }), {
      onAlreadyDispatched: () => {
        this.upsertMessage({ ...msg, queueState: 'DISPATCHED', status: 'DISPATCHED', canWithdraw: false, canPromote: false }, { explicitStatus: true });
        void this.loadHistory(cid).catch(() => undefined);
      },
    });
    this.withdrawError = res.error;
    return res.ok;
  }
  promoteQueuedMessage(cid: number, msg: ChatMessage): Promise<boolean> { return runPromoteQueuedAction(cid, msg, { isPromoting: (id) => Boolean(this.promotingMsgIds[id]), setPromoting: (id, a) => { this.promotingMsgIds = a ? { ...this.promotingMsgIds, [id]: true } : Object.fromEntries(Object.entries(this.promotingMsgIds).filter(([k]) => Number(k) !== id)); }, setPromoteError: (err) => { this.promoteError = err; }, getConvUid: (id) => this.getConversation(id)?.convUid, reloadHistory: (id) => void this.loadHistory(id).catch(() => undefined), execPromote: execPromoteQueuedRpc }); }
  async searchHistory(cid: number, query: string): Promise<ChatMessage[]> {
    this.searchQuery = query;
    this.searchResults = query.trim() ? await searchChatHistoryRpc(cid, query.trim(), this.messagesByConv[cid] ?? []) : [];
    return this.searchResults;
  }
  clearSearch(): void {
    this.searchQuery = '';
    this.searchResults = [];
  }
  resetForHostSwitch(): void { resetChatStoreForHostSwitch({ resetSyncScheduler: () => this.syncScheduler.reset(), clearSyncReloadFlag: () => { this.syncReloadNeedsHistory = false; }, clearTransientCollections: () => { this.pendingSendByConv.clear(); this.pendingQueueReconcileInFlight.clear(); this.pendingQueueReconcileAt.clear(); this.recentBotConvIds.clear(); this.convLruOrder = []; }, applyEmptyState: (empty) => Object.assign(this, empty), notifyHistoryReset: () => { for (const cb of this.historyInvalidateListeners) cb('all'); } }); }
  stopActiveTurn(cid: number, botId: number, botUid = ''): Promise<void> { return runStopActiveTurnFlow(cid, botId, botUid, { getHot: (id) => streamStore.getHot(id), finishCancelled: (id) => streamStore.finishConv(id, { cancelled: true }), cancelActiveTurnRpc }); }
}

export const chatStore = new ChatStore();
registerStreamMessageSink(chatStore);

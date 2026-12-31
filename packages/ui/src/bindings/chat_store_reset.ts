import { generateClientMsgId } from '../lib/format';
import type { MemoryPressureLevel } from '../rpc/host_bridge';
import { computeSendBaseline, consumeLastServerQueuedIds, DEFAULT_HISTORY_PAGE_LIMIT, execSendChatMessageRpc, fetchChatHistoryPage, findOldestPositiveConvSeq, mergeOlderHistoryPage, resetConvOpsForHostSwitch, resolveLatestHistoryHasMore, resolveTargetBotIdForSend, resolveTerminalStreamMatchFromHistory } from './chat_history';
import { buildProtectedConvSet, commitConvMessagesBatch, evictColdConvHistories, omitConvKeys, pruneConvMessagesOnRepin, type BatchConvMessagesEntry } from './chat_lru';
import { hasMessagePayloadBody, isSegmentAssistantPush, normalizeChatMessage, normalizeMsgLifecycleStatus, type ChatMessage, type ConversationItem } from './chat_normalizers';
import { runLoadHistoryFlow, runSendMessageFlow } from './chat_send_actions';
import { cleanIdentity, hasConflictingPositiveIds, matchesMessageKey, mergeHistoryWithLiveStreamingInList, projectQueuedMessages } from './chat_stream_merge';
import type { ConvDraft } from './drafts.svelte';
import { presenceStore } from './presence.svelte';
import { streamStore } from './stream.svelte';
import type { TurnStreamState } from './stream_types';

export interface ChatCacheState { messagesByConv: Record<number, ChatMessage[]>; queuedByConv: Record<number, ChatMessage[]>; hasMoreByConv: Record<number, boolean>; lastTurnStatusByConv: Record<number, string>; convLruOrder: number[]; }
export interface ChatProtectedContext { activeConvId: number; visibleConvIds: ReadonlySet<number>; streamsByConv: Record<number, TurnStreamState>; pendingSendByConv: ReadonlySet<number>; loadingOlderByConv: Record<number, boolean>; conversations: readonly ConversationItem[]; recentBotConvIds: ReadonlySet<number>; getDraft: (cid: number) => ConvDraft | null | undefined; }

export interface ChatMessagePushHost {
  scheduleSyncReload(reloadHistory: boolean): void;
  ingestSlashCommandsPush(payload: Record<string, unknown>): boolean;
  getMessages(convId: number): ChatMessage[];
  removeMessage(convId: number, msgId: number): void;
  removeOptimisticPlaceholder(convId: number): void;
  upsertMessage(msg: ChatMessage, opts?: { explicitStatus?: boolean }): void;
  applyDispatchedBatch(convId: number, fedIds: readonly number[], fedTurnId: number, fedTurnUid?: string): void;
  applyRequeuedBatch?(convId: number, msgIds: readonly number[]): void;
  hasPendingSend(convId: number): boolean;
  isVisibleConv?: (convId: number) => boolean;
  reloadHistory(convId: number): void;
  reconcilePendingQueueIfNeeded?(convId: number): void;
}

export function findExistingMessageForPush(existingList: readonly ChatMessage[], rawMsg: Record<string, unknown>, msgId: number, convSeq: number): ChatMessage | undefined {
  const uid = cleanIdentity(rawMsg.msgUid ?? rawMsg.msg_uid);
  const cid = cleanIdentity(rawMsg.clientMsgId ?? rawMsg.client_msg_id);
  return existingList.find((m) => matchesMessageKey(m, uid, cid)) ?? existingList.find((m) => !hasConflictingPositiveIds(m.id, msgId) && ((msgId > 0 && m.id === msgId) || (convSeq > 0 && m.convSeq === convSeq)));
}

function isBootResumeBreaker(rawMsg: Record<string, unknown>, payload: Record<string, unknown>): boolean {
  for (const src of [rawMsg.card_json, rawMsg.cardJson, rawMsg.card, payload.card_json, payload.cardJson, payload.card]) {
    if (typeof src === 'string' && src.includes('boot_resume_breaker')) return true;
    if (src && typeof src === 'object' && (src as { reason?: unknown }).reason === 'boot_resume_breaker') return true;
  }
  return false;
}

function settleBootBreaker(convId: number, host: ChatMessagePushHost, envSeq: number, envMsgId: number): void {
  const hot = streamStore.getHot(convId);
  const older = Boolean(hot?.active) && ((envSeq > 0 && Boolean(hot?.activeConvSeq) && envSeq < hot!.activeConvSeq!) || (envMsgId > 0 && Boolean(hot?.activeMsgId) && envMsgId < hot!.activeMsgId!));
  if (older) return;
  if (hot?.active) {
    streamStore.finishConv(convId, { ...(hot.activeMsgId ? { finalMsgId: hot.activeMsgId } : {}), ...(hot.turnId ? { turnId: hot.turnId } : {}), ...(hot.turnUid ? { turnUid: hot.turnUid } : {}), msgStatus: 'interrupted' });
  }
  const msgs = host.getMessages(convId);
  const botId = hot?.botId || ([...msgs].reverse().find((m) => m.senderRole === 'assistant' && m.senderBotId)?.senderBotId ?? 0);
  if (botId > 0) presenceStore.clearLocalBusy(botId, convId);
  if (hot?.active || msgs.some((m) => m.senderRole === 'assistant' && m.msgStatus === 'streaming')) host.reloadHistory(convId);
}

export function dispatchChatMessagePush(payload: Record<string, unknown>, host: ChatMessagePushHost): void {
  if (payload.event === 'sync' || payload.action === 'sync') {
    host.scheduleSyncReload(true);
    return;
  }
  if (host.ingestSlashCommandsPush(payload)) return;
  const rawMsg = (payload.message ?? payload.msg ?? payload) as Record<string, unknown>;
  const convId = Number(rawMsg.convId ?? rawMsg.conv_id ?? 0);
  const msgId = Number(rawMsg.id ?? rawMsg.msg_id ?? 0);
  const convSeq = Number(rawMsg.convSeq ?? rawMsg.conv_seq ?? 0);
  const event = String(payload.event ?? rawMsg.event ?? payload.kind ?? rawMsg.kind ?? '');
  if (!convId) return;
  if (event === 'msg_deleted') {
    if (msgId > 0) {
      host.removeMessage(convId, msgId);
      streamStore.unbindDeletedMsg(convId, msgId);
    }
    return;
  }
  const existingList = host.getMessages(convId);
  const existing = findExistingMessageForPush(existingList, rawMsg, msgId, convSeq);
  if (event === 'msg_dispatched') {
    const idSet = new Set<number>();
    for (const rawList of [payload.fed_msg_ids, rawMsg.fed_msg_ids, payload.msg_ids, rawMsg.msg_ids, payload.dispatched_msg_ids, rawMsg.dispatched_msg_ids]) {
      if (Array.isArray(rawList)) for (const n of rawList) if (Number.isFinite(Number(n)) && Number(n) > 0) idSet.add(Number(n));
    }
    if (msgId > 0) idSet.add(msgId);
    const firstId = Number(payload.first_msg_id ?? rawMsg.first_msg_id ?? 0);
    const lastId = Number(payload.last_msg_id ?? rawMsg.last_msg_id ?? 0);
    if (firstId > 0 && lastId >= firstId) {
      for (const m of existingList) if (m.id >= firstId && m.id <= lastId && m.senderRole === 'user') idSet.add(m.id);
    }
    const rawCids = payload.client_msg_ids ?? rawMsg.client_msg_ids;
    if (Array.isArray(rawCids)) {
      const cids = new Set(rawCids.map(cleanIdentity).filter(Boolean));
      for (const m of existingList) if (m.id > 0 && cids.has(cleanIdentity(m.clientMsgId))) idSet.add(m.id);
    }
    const fedTurnId = Number(payload.fed_turn_id ?? payload.turn_id ?? rawMsg.fed_turn_id ?? rawMsg.turn_id ?? 0);
    const fedTurnUid = String(payload.fed_turn_uid ?? payload.turn_uid ?? rawMsg.fed_turn_uid ?? rawMsg.turn_uid ?? '').trim();
    if (idSet.size === 0 && (fedTurnId > 0 || fedTurnUid)) {
      for (const m of existingList) {
        if (m.id > 0 && m.senderRole === 'user' && ((fedTurnId > 0 && m.fedTurnId === fedTurnId) || (fedTurnUid && cleanIdentity(m.fedTurnUid) === fedTurnUid))) idSet.add(m.id);
      }
    }
    if (idSet.size > 0) host.applyDispatchedBatch(convId, Array.from(idSet), fedTurnId, fedTurnUid);
    return;
  }
  if (event === 'msg_requeued') {
    const rawIds = payload.msg_ids ?? rawMsg.msg_ids ?? payload.fed_msg_ids ?? rawMsg.fed_msg_ids;
    const ids = Array.isArray(rawIds) ? rawIds.map(Number).filter((n) => Number.isFinite(n) && n > 0) : (msgId > 0 ? [msgId] : []);
    if (ids.length > 0) host.applyRequeuedBatch?.(convId, ids);
    return;
  }
  if (event === 'msg_withdrawn') {
    if (existing) host.upsertMessage({ ...existing, queueState: 'WITHDRAWN', status: 'WITHDRAWN', canWithdraw: false, canPromote: false }, { explicitStatus: true });
    return;
  }
  if (event === 'msg_updated') {
    const body = rawMsg.body_text ?? rawMsg.bodyText ?? rawMsg.content ?? rawMsg.text;
    const settled = existing ? normalizeChatMessage({ ...rawMsg, ...(typeof body === 'string' ? { content: body } : {}) }, convId, existing) : (hasMessagePayloadBody(rawMsg) ? normalizeChatMessage(rawMsg, convId) : null);
    if (settled) {
      host.upsertMessage(settled, { explicitStatus: existing ? (rawMsg.effective_queue_state !== undefined || rawMsg.queue_state !== undefined) : false });
      if (settled.senderRole === 'assistant' && settled.msgStatus !== 'streaming' && !settled.isSegment && !settled.isTurnTrace && settled.msgKind !== 'turn_trace' && !isSegmentAssistantPush(payload, rawMsg)) {
        streamStore.finishConv(convId, { finalMsgId: settled.id > 0 ? settled.id : undefined, turnId: settled.turnId, turnUid: settled.turnUid, msgStatus: settled.msgStatus });
        if (settled.msgKind !== 'subbot_reply' && !settled.cancelled) host.reconcilePendingQueueIfNeeded?.(convId);
      }
    }
    return;
  }
  if (payload.kind === 'compaction' || rawMsg.kind === 'compaction') {
    if (existing) host.upsertMessage(normalizeChatMessage(rawMsg, convId, existing));
    return;
  }
  const rawLife = normalizeMsgLifecycleStatus(rawMsg.msg_status ?? rawMsg.msgStatus ?? rawMsg.status, 'done');
  if ((event === 'msg.streaming_created' || (event === 'msg_created' && rawLife === 'streaming')) && msgId > 0) {
    const turnId = Number(rawMsg.turn_id ?? rawMsg.turnId ?? 0);
    const turnUid = String(rawMsg.turn_uid ?? rawMsg.turnUid ?? '').trim();
    const msgUid = String(rawMsg.msg_uid ?? rawMsg.msgUid ?? '').trim();
    const botId = Number(rawMsg.sender_bot_id ?? rawMsg.senderBotId ?? rawMsg.bot_id ?? rawMsg.botId ?? 0);
    if (event === 'msg.streaming_created') host.removeOptimisticPlaceholder(convId);
    host.upsertMessage(normalizeChatMessage({ ...rawMsg, senderRole: rawMsg.senderRole ?? rawMsg.sender_type ?? 'assistant', msgStatus: 'streaming' }, convId, existing), { explicitStatus: false });
    streamStore.bindActiveMsgId(convId, msgId, turnId, convSeq, msgUid, turnUid);
    if (botId > 0 && !streamStore.getHot(convId)?.active) streamStore.ensureStreamingStateForMsg?.(convId, msgId, turnId, botId, convSeq, msgUid, turnUid);
    return;
  }
  const hasExplicitQueue =
    rawMsg.effective_queue_state !== undefined ||
    rawMsg.effectiveQueueState !== undefined ||
    rawMsg.queue_state !== undefined ||
    rawMsg.queueState !== undefined ||
    rawMsg.exec_device_offline === true ||
    rawMsg.execDeviceOffline === true ||
    rawMsg.actual_delivery_mode !== undefined ||
    rawMsg.actualDeliveryMode !== undefined;
  if (!hasMessagePayloadBody(rawMsg)) {
    if (existing) host.upsertMessage(normalizeChatMessage(rawMsg, convId, existing), { explicitStatus: rawMsg.status !== undefined || hasExplicitQueue });
    else if (event === 'msg_created' && !host.hasPendingSend(convId) && (host.isVisibleConv ? host.isVisibleConv(convId) : true)) host.reloadHistory(convId);
    if (isBootResumeBreaker(rawMsg, payload)) settleBootBreaker(convId, host, Number.isFinite(convSeq) ? convSeq : 0, Number.isFinite(msgId) ? msgId : 0);
    return;
  }
  if (!Number.isFinite(convSeq)) return;
  const norm = normalizeChatMessage(rawMsg, convId, existing);
  host.upsertMessage(norm, { explicitStatus: hasExplicitQueue });
  if (norm.senderRole === 'system' && isBootResumeBreaker(rawMsg, payload)) {
    settleBootBreaker(convId, host, convSeq, msgId);
    return;
  }
  const hot = streamStore.getHot(convId);
  const staleOpt = Boolean(hot?.optimistic && ((hot.baselineConvSeq && norm.convSeq > 0 && norm.convSeq <= hot.baselineConvSeq) || (hot.baselineMsgId && norm.id > 0 && norm.id <= hot.baselineMsgId)));
  if (norm.senderRole === 'assistant' && norm.msgStatus !== 'streaming' && norm.content.trim().length > 0 && !norm.isSegment && !norm.isTurnTrace && norm.msgKind !== 'turn_trace' && !isSegmentAssistantPush(payload, rawMsg) && !staleOpt) {
    streamStore.finishConv(convId, { finalMsgId: norm.id > 0 ? norm.id : undefined, turnId: norm.turnId, turnUid: norm.turnUid, msgStatus: norm.msgStatus });
    if (norm.msgKind !== 'subbot_reply' && !norm.cancelled) host.reconcilePendingQueueIfNeeded?.(convId);
  }
}

export function applyMemoryPressureEviction(state: ChatCacheState, ctx: ChatProtectedContext, level: MemoryPressureLevel, adaptiveLimit: number): { next: ChatCacheState; evictedIds: number[] } {
  const cachedConvIds = Object.keys(state.messagesByConv).map(Number).filter((id) => id > 0);
  const target = level === 'critical' ? 0 : Math.max(2, Math.floor(adaptiveLimit / 2));
  const protectedIds = buildProtectedConvSet({ ...ctx, queuedByConv: state.queuedByConv, cachedConvIds, recentBotConvIds: level === 'critical' ? undefined : ctx.recentBotConvIds });
  const { nextOrder, evictedIds } = evictColdConvHistories(state.convLruOrder, cachedConvIds, protectedIds, target);
  if (evictedIds.length === 0) return { next: state, evictedIds: [] };
  return { next: { messagesByConv: omitConvKeys(state.messagesByConv, evictedIds), queuedByConv: omitConvKeys(state.queuedByConv, evictedIds), hasMoreByConv: omitConvKeys(state.hasMoreByConv, evictedIds), lastTurnStatusByConv: omitConvKeys(state.lastTurnStatusByConv, evictedIds), convLruOrder: nextOrder }, evictedIds };
}

export function applyConvMessagesBatchUpdate(state: ChatCacheState, entries: readonly BatchConvMessagesEntry[], getCtx: () => ChatProtectedContext, adaptiveLimit: number): { next: ChatCacheState; evictedIds: number[] } | null {
  const res = commitConvMessagesBatch(state, entries, projectQueuedMessages, getCtx, adaptiveLimit);
  if (!res) return null;
  return { next: { messagesByConv: res.messagesByConv, queuedByConv: res.queuedByConv, hasMoreByConv: res.hasMoreByConv ?? state.hasMoreByConv, lastTurnStatusByConv: res.lastTurnStatusByConv ?? state.lastTurnStatusByConv, convLruOrder: res.convLruOrder }, evictedIds: res.evictedIds };
}

export function pruneConvMessagesLocal(messagesByConv: Record<number, ChatMessage[]>, hasMoreByConv: Record<number, boolean>, convId: number, maxKeep?: number): { messagesByConv: Record<number, ChatMessage[]>; hasMoreByConv: Record<number, boolean> } | null {
  const cur = messagesByConv[convId];
  if (!cur || cur.length === 0) return null;
  const { next, pruned } = pruneConvMessagesOnRepin(cur, maxKeep);
  return pruned ? { messagesByConv: { ...messagesByConv, [convId]: next }, hasMoreByConv: { ...hasMoreByConv, [convId]: true } } : null;
}

export async function runLoadOlderHistoryFlow(convId: number, limit: number, deps: { isLoading(cid: number): boolean; setLoading(cid: number, v: boolean): void; getMessages(cid: number): ChatMessage[]; setMessages(cid: number, list: ChatMessage[]): void; setHasMore(cid: number, v: boolean): void }): Promise<number> {
  if (deps.isLoading(convId)) return 0;
  const existing = deps.getMessages(convId);
  const beforeSeq = findOldestPositiveConvSeq(existing);
  if (beforeSeq <= 0) {
    deps.setHasMore(convId, false);
    return 0;
  }
  deps.setLoading(convId, true);
  try {
    const page = await fetchChatHistoryPage(convId, { limit, beforeSeq });
    const { merged, addedCount } = mergeOlderHistoryPage(deps.getMessages(convId) || existing, page.items);
    deps.setMessages(convId, merged);
    const more = typeof page.hasMore === 'boolean' ? page.hasMore : page.rawCount >= limit;
    deps.setHasMore(convId, more && addedCount > 0);
    return addedCount;
  } finally {
    deps.setLoading(convId, false);
  }
}

export function resetChatStoreForHostSwitch(ops: {
  resetSyncScheduler: () => void;
  clearSyncReloadFlag: () => void;
  clearTransientCollections: () => void;
  applyEmptyState: (e: Record<string, unknown>) => void;
  notifyHistoryReset: () => void;
}): void {
  ops.resetSyncScheduler();
  ops.clearSyncReloadFlag();
  ops.clearTransientCollections();
  resetConvOpsForHostSwitch();
  ops.applyEmptyState({ conversations: [], messagesByConv: {}, queuedByConv: {}, hasMoreByConv: {}, loadingOlderByConv: {}, lastTurnStatusByConv: {}, searchResults: [], searchQuery: '', vendorNoticeByConv: {}, withdrawError: null, promoteError: null, promotingMsgIds: {} });
  ops.notifyHistoryReset();
}

export async function runPromoteQueuedAction(
  convId: number,
  msg: ChatMessage,
  deps: { isPromoting: (id: number) => boolean; setPromoting: (id: number, a: boolean) => void; setPromoteError: (e: string | null) => void; getConvUid: (cid: number) => string | undefined; reloadHistory: (cid: number) => void; execPromote: (cid: number, m: ChatMessage, o: { convUid?: string; onAlreadyDispatched: () => void }) => Promise<{ ok: boolean; error: string | null }> },
): Promise<boolean> {
  if (msg.id <= 0 || deps.isPromoting(msg.id)) return false;
  deps.setPromoteError(null);
  deps.setPromoting(msg.id, true);
  try {
    const res = await deps.execPromote(convId, msg, { convUid: deps.getConvUid(convId), onAlreadyDispatched: () => deps.reloadHistory(convId) });
    deps.setPromoteError(res.error);
    return res.ok;
  } finally {
    deps.setPromoting(msg.id, false);
  }
}

export function runChatStoreLoadHistory(
  convId: number,
  limit: number | undefined,
  deps: { getExistingMessages: (cid: number) => ChatMessage[]; getPrevHasMore: (cid: number) => boolean | undefined; commitHistory: (cid: number, next: ChatMessage[], more: boolean, st: string | null) => void },
): Promise<ChatMessage[]> {
  return runLoadHistoryFlow(convId, limit, {
    defaultPageLimit: DEFAULT_HISTORY_PAGE_LIMIT,
    fetchChatHistoryPage: (cid, o) => fetchChatHistoryPage(cid, o),
    getHotStream: (cid) => streamStore.getHot(cid),
    getExistingMessages: deps.getExistingMessages,
    getPrevHasMore: deps.getPrevHasMore,
    mergeHistoryWithLiveStreaming: (ex, f, h) => mergeHistoryWithLiveStreamingInList(ex, f, h as Parameters<typeof mergeHistoryWithLiveStreamingInList>[2], consumeLastServerQueuedIds(convId)),
    resolveTerminalStreamMatch: (p, h) => resolveTerminalStreamMatchFromHistory(p as Parameters<typeof resolveTerminalStreamMatchFromHistory>[0], h as Parameters<typeof resolveTerminalStreamMatchFromHistory>[1]),
    finishStreamConv: (cid, o) => streamStore.finishConv(cid, o as Parameters<typeof streamStore.finishConv>[1]),
    resolveLatestHasMore: (a) => resolveLatestHistoryHasMore(a as Parameters<typeof resolveLatestHistoryHasMore>[0]),
    commitHistory: deps.commitHistory,
  });
}

export function runChatStoreSendMessage(
  convId: number,
  content: string,
  opts: Parameters<typeof runSendMessageFlow>[2],
  host: Parameters<typeof runSendMessageFlow>[3],
): Promise<ChatMessage> {
  return runSendMessageFlow(convId, content, opts, host, {
    generateClientMsgId,
    computeSendBaseline,
    resolveTargetBotIdForSend,
    execSendChatMessageRpc: (a) => execSendChatMessageRpc(a as Parameters<typeof execSendChatMessageRpc>[0]),
    isBotBusy: (bid) => presenceStore.isBusy(bid),
    getHotStream: (cid) => streamStore.getHot(cid),
    beginOptimisticSend: (cid, o) => streamStore.beginOptimisticSend(cid, o),
    updateOptimisticSend: (cid, p) => streamStore.updateOptimisticSend(cid, p),
    clearOptimistic: (cid) => streamStore.clearOptimistic(cid),
  });
}

import { rpcClient } from '../rpc/client';
import { isTerminalMsgLifecycleStatus, mergeConversationItems, normalizeChatMessage, normalizeConv, type ChatMessage, type ConversationItem } from './chat_normalizers';
import { compareOrderedChatMessages, projectQueuedMessages, upsertOrderedMessage } from './chat_stream_merge';
import { streamStore } from './stream.svelte';
import type { TurnStreamState } from './stream_types';

export const DEFAULT_HISTORY_PAGE_LIMIT = 100;

export interface ChatHistoryPageResult { items: ChatMessage[]; rawCount: number; hasMore?: boolean; queued: ChatMessage[]; serverQueuedIds?: ReadonlySet<number>; lastTurnStatus: string | null; settleMsg?: ChatMessage; }
export interface FetchProjectConversationsResult { all: ConversationItem[]; projList: ConversationItem[]; stale: boolean; }

let convListHostGeneration = 0;
const dissolvedMetaLoadedProjIds = new Set<number>();
const dissolvedMetaInFlight = new Map<number, Promise<boolean>>();
const lastMarkedReadSeqByConv = new Map<number, number>();
const highWaterConvSeqByConv = new Map<number, number>();
const lastServerQueuedIdsByConv = new Map<number, ReadonlySet<number> | undefined>();

export const getConvListHostGeneration = (): number => convListHostGeneration;
export const getConvHighWaterSeq = (convId: number): number => highWaterConvSeqByConv.get(convId) ?? 0;
export function consumeLastServerQueuedIds(convId: number): ReadonlySet<number> | undefined {
  const v = lastServerQueuedIdsByConv.get(convId);
  lastServerQueuedIdsByConv.delete(convId);
  return v;
}
export const resetConvHighWaterSeqs = (): void => { highWaterConvSeqByConv.clear(); };
export const resetDissolvedMetaCache = (): void => {
  convListHostGeneration += 1;
  dissolvedMetaLoadedProjIds.clear();
  dissolvedMetaInFlight.clear();
};
export const resetMonotonicMarkReadTracker = (): void => { lastMarkedReadSeqByConv.clear(); };

export function recordConvHighWaterSeq(convId: number, seqs: readonly number[]): number {
  let maxSeq = highWaterConvSeqByConv.get(convId) ?? 0;
  for (const s of seqs) {
    if (Number.isFinite(s) && s > maxSeq) maxSeq = Math.trunc(s);
  }
  if (maxSeq > 0) highWaterConvSeqByConv.set(convId, maxSeq);
  return maxSeq;
}

export function resetConvOpsForHostSwitch(): void {
  convListHostGeneration += 1;
  dissolvedMetaLoadedProjIds.clear();
  dissolvedMetaInFlight.clear();
  lastMarkedReadSeqByConv.clear();
  highWaterConvSeqByConv.clear();
  lastServerQueuedIdsByConv.clear();
}

export const isHumanDirectConv = (conv: ConversationItem | null | undefined): boolean =>
  Boolean(conv && !conv.dissolved && !conv.isGroup && conv.kind !== 'dm_bot');

export function isStrictDmHumanConv(conv: ConversationItem | null | undefined, projId: number, botId: number): boolean {
  if (!conv || conv.dissolved || conv.isGroup || conv.kind !== 'dm_human' || botId <= 0) return false;
  if (projId > 0 && conv.projId !== projId) return false;
  return conv.memberBotIds.includes(botId) || Boolean(conv.members?.some((m) => m.botId === botId));
}

export function resolveDirectConvIdInList(conversations: readonly ConversationItem[], botId: number, projId: number, botDmConvId?: number, _botName?: string): number {
  if (botDmConvId && botDmConvId > 0) {
    const byHint = conversations.find((c) => c.id === botDmConvId);
    if (!byHint || isStrictDmHumanConv(byHint, projId, botId)) return botDmConvId;
  }
  return conversations.find((c) => isStrictDmHumanConv(c, projId, botId))?.id ?? 0;
}

export function filterConversationsForBot(conversations: readonly ConversationItem[], botId: number, includeDissolved = true, opts?: { dmConvId?: number; botName?: string }): ConversationItem[] {
  if (botId <= 0) return [];
  const lower = opts?.botName?.trim().toLowerCase() ?? '';
  return conversations.filter((c) => {
    if (!includeDissolved && c.dissolved) return false;
    const direct = c.memberBotIds.includes(botId) || Boolean(c.members?.some((m) => m.botId === botId)) || (opts?.dmConvId !== undefined && opts.dmConvId > 0 && c.id === opts.dmConvId);
    const hasMembers = c.memberBotIds.length > 0 || Boolean(c.members?.length);
    return direct || (!c.isGroup && c.kind !== 'dm_bot' && !hasMembers && Boolean(lower) && c.title.trim().toLowerCase() === lower);
  });
}

export function computeSendBaseline(list: readonly ChatMessage[]): { baselineMsgId: number; baselineConvSeq: number } {
  let baselineMsgId = 0;
  let baselineConvSeq = 0;
  for (const m of list) {
    if (m.id > baselineMsgId) baselineMsgId = m.id;
    if (m.convSeq > baselineConvSeq) baselineConvSeq = m.convSeq;
  }
  return { baselineMsgId, baselineConvSeq };
}

export function resolveTargetBotIdForSend(convMembers: readonly number[], opts?: { botId?: number; senderType?: 'human' | 'bot'; senderBotId?: number }): number {
  if (opts?.senderType === 'bot' && opts.senderBotId) {
    return opts.botId && opts.botId !== opts.senderBotId ? opts.botId : (convMembers.find((id) => id !== opts.senderBotId) ?? 0);
  }
  return opts?.botId || convMembers[0] || 0;
}

export function findOldestPositiveConvSeq(list: readonly ChatMessage[]): number {
  let minSeq = Number.POSITIVE_INFINITY;
  for (const m of list) if (m.convSeq > 0 && m.convSeq < minSeq) minSeq = m.convSeq;
  return Number.isFinite(minSeq) ? minSeq : 0;
}

export function resolveLatestHistoryHasMore(opts: { existing: readonly ChatMessage[]; prevHasMore: boolean | undefined; fetched: readonly ChatMessage[]; merged: readonly ChatMessage[]; pageHasMore: boolean | undefined; rawCount: number; pageLimit: number }): boolean {
  const pageHasMore = typeof opts.pageHasMore === 'boolean' ? opts.pageHasMore : opts.rawCount >= opts.pageLimit;
  const minFetched = findOldestPositiveConvSeq(opts.fetched);
  const minMerged = findOldestPositiveConvSeq(opts.merged);
  if (minMerged > 0 && minFetched > 0 && minMerged < minFetched) return opts.prevHasMore !== undefined ? opts.prevHasMore : pageHasMore;
  return pageHasMore;
}

export function mergeOlderHistoryPage(existing: readonly ChatMessage[], olderRaw: readonly ChatMessage[]): { merged: ChatMessage[]; addedCount: number } {
  const seenIds = new Set(existing.filter((m) => m.id > 0).map((m) => m.id));
  const seenSeqs = new Set(existing.filter((m) => m.convSeq > 0).map((m) => m.convSeq));
  let addedCount = 0;
  let merged = [...existing];
  for (const msg of olderRaw) {
    if (!(msg.id > 0 && seenIds.has(msg.id)) && !(msg.convSeq > 0 && seenSeqs.has(msg.convSeq))) {
      addedCount += 1;
      if (msg.id > 0) seenIds.add(msg.id);
      if (msg.convSeq > 0) seenSeqs.add(msg.convSeq);
    }
    merged = upsertOrderedMessage(merged, msg).list;
  }
  return { merged: merged.sort(compareOrderedChatMessages), addedCount };
}

export function resolveHistorySettlingAssistant(
  mergedList: readonly ChatMessage[],
  activeTurn: TurnStreamState | null,
): ChatMessage | undefined {
  if (!activeTurn?.active) return undefined;
  let lastUserIdx = -1;
  for (let i = 0; i < mergedList.length; i += 1) {
    const m = mergedList[i]!;
    const qs = m.queueState ?? m.status;
    if (m.senderRole === 'user' && qs !== 'QUEUED' && qs !== 'WITHDRAWN') lastUserIdx = i;
  }
  const tUid = (activeTurn.turnUid ?? '').trim();
  const mUid = (activeTurn.activeMsgUid ?? '').trim();
  for (let i = mergedList.length - 1; i >= 0; i -= 1) {
    const m = mergedList[i]!;
    if (m.isSegment || m.isTurnTrace || m.msgKind === 'turn_trace') continue;
    if (m.senderRole !== 'assistant' || m.msgStatus === 'streaming') continue;
    if (!m.content.trim() && !m.errorMessage) continue;
    if (lastUserIdx >= 0 && i < lastUserIdx) continue;
    if (tUid) {
      if ((m.turnUid && m.turnUid === tUid) || (mUid && m.msgUid === mUid)) return m;
      continue;
    }
    if ((mUid && m.msgUid === mUid) || (activeTurn.activeMsgId && m.id === activeTurn.activeMsgId) || (activeTurn.finalMsgId && m.id === activeTurn.finalMsgId) || (activeTurn.turnId > 0 && m.turnId === activeTurn.turnId)) {
      return m;
    }
  }
  return undefined;
}

export function resolveTerminalStreamMatchFromHistory(
  page: ChatHistoryPageResult,
  hot: TurnStreamState | null,
): ChatMessage | undefined {
  if (hot?.active) {
    for (let i = page.items.length - 1; i >= 0; i -= 1) {
      const m = page.items[i]!;
      if (m.senderRole !== 'assistant' || m.isSegment || m.isTurnTrace || m.msgKind === 'turn_trace') continue;
      if (!isTerminalMsgLifecycleStatus(m.msgStatus)) continue;
      if ((hot.activeMsgId && m.id === hot.activeMsgId) || (hot.turnUid && m.turnUid === hot.turnUid) || (hot.turnId > 0 && m.turnId === hot.turnId)) {
        return m;
      }
    }
  }
  return page.settleMsg && !page.settleMsg.isSegment && !page.settleMsg.isTurnTrace ? page.settleMsg : undefined;
}

export async function fetchChatHistoryPage(convId: number, opts?: { limit?: number; beforeSeq?: number }): Promise<ChatHistoryPageResult> {
  const limit = opts?.limit && opts.limit > 0 ? opts.limit : DEFAULT_HISTORY_PAGE_LIMIT;
  const params: Record<string, unknown> = { conv_id: convId, limit, ...(opts?.beforeSeq && opts.beforeSeq > 0 ? { before_seq: opts.beforeSeq } : {}) };
  const res = await rpcClient.call<{ has_more?: boolean; items?: Record<string, unknown>[]; messages?: Record<string, unknown>[]; queued?: Record<string, unknown>[]; last_turn_status?: string; telemetry?: Record<string, unknown> | null }>('chat.msg.history', params);
  const rawItems = res.items ?? res.messages ?? [];
  let mergedList = rawItems.map((raw) => normalizeChatMessage(raw, convId)).sort(compareOrderedChatMessages);
  const serverQueuedIds = Array.isArray(res.queued) ? new Set(res.queued.map((q) => Number(q.id ?? q.msg_id ?? 0)).filter((id) => Number.isFinite(id) && id > 0)) : undefined;
  for (const rawQ of res.queued ?? []) mergedList = upsertOrderedMessage(mergedList, normalizeChatMessage({ ...rawQ, queue_state: 'QUEUED' }, convId)).list;
  let settleMsg: ChatMessage | undefined;
  if (!opts?.beforeSeq) {
    lastServerQueuedIdsByConv.set(convId, serverQueuedIds);
    settleMsg = resolveHistorySettlingAssistant(mergedList, streamStore.getHot(convId));
    if (res.telemetry && typeof res.telemetry === 'object') streamStore.hydrateConvTelemetry(convId, res.telemetry);
  }
  const rawLastSt = res.last_turn_status ?? res.telemetry?.last_turn_status ?? res.telemetry?.lastTurnStatus;
  recordConvHighWaterSeq(convId, mergedList.map((m) => m.convSeq));
  return { items: mergedList, rawCount: rawItems.length, ...(typeof res.has_more === 'boolean' ? { hasMore: res.has_more } : {}), queued: projectQueuedMessages(mergedList), ...(serverQueuedIds ? { serverQueuedIds } : {}), lastTurnStatus: typeof rawLastSt === 'string' ? rawLastSt.trim().toLowerCase() : null, ...(settleMsg ? { settleMsg } : {}) };
}

export async function fetchConvCatchupTail(convId: number, prevHighWaterSeq: number, latestPageItems: readonly ChatMessage[], opts?: { limit?: number; maxPages?: number; pageHasMore?: boolean; pageRawCount?: number }): Promise<ChatMessage[]> {
  if (!Number.isFinite(prevHighWaterSeq) || prevHighWaterSeq <= 0) return [];
  const limit = opts?.limit && opts.limit > 0 ? opts.limit : DEFAULT_HISTORY_PAGE_LIMIT;
  const maxPages = opts?.maxPages && opts.maxPages > 0 ? opts.maxPages : 3;
  let pages = 1;
  let curItems = latestPageItems;
  let curHasMore = opts?.pageHasMore;
  let curRaw = opts?.pageRawCount ?? latestPageItems.length;
  const out: ChatMessage[] = [];
  while (pages < maxPages && curHasMore !== false && curRaw > 0) {
    const minSeq = findOldestPositiveConvSeq(curItems);
    if (minSeq <= 1 || minSeq <= Math.trunc(prevHighWaterSeq) + 1) break;
    if (curHasMore === undefined && curRaw < limit) break;
    const older = await fetchChatHistoryPage(convId, { limit, beforeSeq: minSeq });
    out.push(...older.items);
    pages += 1;
    curItems = older.items;
    curHasMore = older.hasMore;
    curRaw = older.rawCount;
  }
  return out.length === 0 ? [] : mergeOlderHistoryPage([], out).merged;
}

export async function searchChatHistoryRpc(
  convId: number,
  query: string,
  cached: readonly ChatMessage[],
): Promise<ChatMessage[]> {
  const res = await rpcClient.call<{ items?: Record<string, unknown>[] }>('chat.msg.search', { conv_id: convId, query });
  return (res.items ?? [])
    .map((raw) => {
      const id = Number(raw.id ?? raw.msg_id ?? 0);
      const seq = Number(raw.convSeq ?? raw.conv_seq ?? 0);
      const hit = cached.find((m) => (id > 0 && m.id === id) || (seq > 0 && m.convSeq === seq));
      return normalizeChatMessage({ ...raw, content: raw.content ?? raw.snippet ?? raw.body_text ?? raw.text ?? '' }, convId, hit);
    })
    .sort((a, b) => a.convSeq - b.convSeq || a.id - b.id);
}

export async function execSendChatMessageRpc(input: {
  convId: number;
  clientMsgId: string;
  trimmed: string;
  opts?: { botId?: number; senderType?: 'human' | 'bot'; senderBotId?: number; replyToMsgId?: number; attachments?: Array<Record<string, unknown>>; deliveryMode?: string };
}): Promise<Record<string, unknown>> {
  const hasAtt = Boolean(input.opts?.attachments?.length);
  const senderType = input.opts?.senderType === 'bot' ? 'bot' : 'human';
  const senderBotId = senderType === 'bot' && input.opts?.senderBotId && input.opts.senderBotId > 0 ? input.opts.senderBotId : undefined;
  return rpcClient.call('chat.msg.send', {
    conv_id: input.convId,
    client_msg_id: input.clientMsgId,
    sender_type: senderType,
    ...(senderBotId ? { sender_bot_id: senderBotId } : {}),
    text: input.trimmed,
    body_text: input.trimmed,
    ...(input.opts?.botId ? { bot_id: input.opts.botId } : {}),
    ...(input.opts?.replyToMsgId ? { reply_to_msg_id: input.opts.replyToMsgId } : {}),
    delivery_mode: input.opts?.deliveryMode || 'auto',
    ...(hasAtt ? { attachments: input.opts!.attachments, attachments_json: JSON.stringify(input.opts!.attachments) } : {}),
  });
}

export async function fetchProjectConversationsRpc(projId: number, includeDissolved: boolean, prevConversations: readonly ConversationItem[] | (() => readonly ConversationItem[])): Promise<FetchProjectConversationsResult> {
  const gen = convListHostGeneration;
  const res = await rpcClient.call<{ items?: Record<string, unknown>[]; convs?: Record<string, unknown>[] }>('chat.conv.list', { proj_id: projId, include_dissolved: includeDissolved });
  const live = typeof prevConversations === 'function' ? prevConversations() : prevConversations;
  if (gen !== convListHostGeneration) return { all: [...live], projList: [], stale: true };
  const prevById = new Map(live.map((c) => [c.id, c]));
  const dedup = new Map<number, ConversationItem>();
  for (const raw of res.items ?? res.convs ?? []) {
    const norm = normalizeConv(raw, projId);
    if (norm.id <= 0) continue;
    dedup.set(norm.id, mergeConversationItems(dedup.get(norm.id) ?? prevById.get(norm.id), norm));
  }
  const projList = Array.from(dedup.values());
  const keptDissolved = includeDissolved ? [] : live.filter((c) => c.projId === projId && c.dissolved && !dedup.has(c.id));
  const other = live.filter((c) => c.projId !== projId && !dedup.has(c.id));
  return { all: [...other, ...keptDissolved, ...projList], projList, stale: false };
}

export async function ensureProjectDissolvedConvsLoaded(projId: number, loadWithDissolved: () => Promise<unknown>): Promise<boolean> {
  if (!Number.isSafeInteger(projId) || projId <= 0) return false;
  if (dissolvedMetaLoadedProjIds.has(projId)) return true;
  const existing = dissolvedMetaInFlight.get(projId);
  if (existing) return existing;
  const gen = convListHostGeneration;
  let tracked!: Promise<boolean>;
  tracked = (async () => {
    try {
      await loadWithDissolved();
      if (gen !== convListHostGeneration) return false;
      dissolvedMetaLoadedProjIds.add(projId);
      return true;
    } catch { return false; } finally {
      if (dissolvedMetaInFlight.get(projId) === tracked) dissolvedMetaInFlight.delete(projId);
    }
  })();
  dissolvedMetaInFlight.set(projId, tracked);
  return tracked;
}

export async function discoverProjectDissolvedConvs(projId: number, getLiveConversations: () => readonly ConversationItem[], commitConversations: (next: ConversationItem[]) => void): Promise<boolean> {
  return ensureProjectDissolvedConvsLoaded(projId, async () => {
    const res = await fetchProjectConversationsRpc(projId, true, getLiveConversations);
    if (!res.stale && res.projList.length > 0) commitConversations(res.all);
  });
}

export async function createConversationRpc(input: { projId: number; title: string; isGroup: boolean; memberBotIds: number[]; kind?: ConversationItem['kind'] }): Promise<ConversationItem> {
  const title = input.title.trim();
  if (!title) throw new Error('会话标题不能为空');
  const kind = input.kind ?? (input.isGroup ? 'named_group' : input.memberBotIds.length >= 2 ? 'dm_bot' : 'dm_human');
  const res = await rpcClient.call<Record<string, unknown>>('chat.conv.create', {
    proj_id: input.projId, kind, title, is_group: input.isGroup, member_bot_ids: input.memberBotIds, bots: input.memberBotIds,
  });
  return normalizeConv({ ...res, id: res.id ?? res.conv_id ?? Date.now(), proj_id: res.proj_id ?? input.projId, kind: res.kind ?? kind, title: res.title ?? title, is_group: input.isGroup, member_bot_ids: input.memberBotIds, bots: input.memberBotIds });
}

export async function updateConversationRpc(convId: number, patch: { title?: string; pinned?: boolean; memberBotIds?: number[]; markReadSeq?: number }): Promise<void> {
  await rpcClient.call('chat.conv.update', {
    id: convId, conv_id: convId,
    ...(patch.title !== undefined ? { title: patch.title.trim() } : {}),
    ...(patch.pinned !== undefined ? { pinned: patch.pinned } : {}),
    ...(patch.memberBotIds !== undefined ? { bots: patch.memberBotIds } : {}),
    ...(typeof patch.markReadSeq === 'number' && Number.isFinite(patch.markReadSeq) && patch.markReadSeq > 0 ? { mark_read_seq: Math.floor(patch.markReadSeq) } : {}),
  });
}

export async function dissolveConversationRpc(convId: number): Promise<void> {
  await rpcClient.call('chat.conv.dissolve', { id: convId, conv_id: convId });
}

export function resolveConvReadSeq(conv: Pick<ConversationItem, 'lastSeq'> | undefined, messages: readonly Pick<ChatMessage, 'convSeq'>[], explicitSeq?: number): number {
  let best = typeof explicitSeq === 'number' && Number.isFinite(explicitSeq) && explicitSeq > 0 ? Math.floor(explicitSeq) : 0;
  if (typeof conv?.lastSeq === 'number' && conv.lastSeq > best) best = Math.floor(conv.lastSeq);
  for (const m of messages) if (typeof m.convSeq === 'number' && m.convSeq > best) best = Math.floor(m.convSeq);
  return best;
}

export function dispatchMonotonicMarkRead(convId: number, seq: number): boolean {
  if (!Number.isSafeInteger(convId) || convId <= 0 || !Number.isFinite(seq) || seq <= 0) return false;
  const target = Math.floor(seq);
  const prev = lastMarkedReadSeqByConv.get(convId) ?? 0;
  if (target <= prev) return false;
  lastMarkedReadSeqByConv.set(convId, target);
  void updateConversationRpc(convId, { markReadSeq: target }).catch(() => {
    if (lastMarkedReadSeqByConv.get(convId) === target) {
      if (prev > 0) lastMarkedReadSeqByConv.set(convId, prev);
      else lastMarkedReadSeqByConv.delete(convId);
    }
  });
  return true;
}

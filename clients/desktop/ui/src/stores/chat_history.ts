import { rpcClient } from '../rpc/client';
import {
  isTerminalMsgLifecycleStatus,
  normalizeChatMessage,
  type ChatMessage,
} from './chat_normalizers';
import {
  compareOrderedChatMessages,
  projectQueuedMessages,
  resolveHistorySettlingAssistant,
  upsertOrderedMessage,
} from './chat_ordered_pipe';
import { streamStore } from './stream.svelte';
import type { TurnStreamState } from './stream_types';

export const DEFAULT_HISTORY_PAGE_LIMIT = 100;

export interface ChatHistoryPageResult {
  items: ChatMessage[];
  rawCount: number;
  hasMore?: boolean;
  queued: ChatMessage[];
  lastTurnStatus: string | null;
  settleMsg?: ChatMessage;
}

export function findOldestPositiveConvSeq(list: readonly ChatMessage[]): number {
  let minSeq = Number.POSITIVE_INFINITY;
  for (const m of list) {
    if (m.convSeq > 0 && m.convSeq < minSeq) {
      minSeq = m.convSeq;
    }
  }
  return Number.isFinite(minSeq) ? minSeq : 0;
}

/**
 * BF-722: Computes authoritative `hasMore` after a latest-page refresh (`loadHistory` / `fetchBotHydratePage`).
 * - Honors server `has_more` boolean when provided (even if backend caps/defaults limit below `pageLimit`).
 * - When older contiguous messages from `existing` were preserved below the refreshed page
 *   (`minMergedSeq < minFetchedSeq`), keeps `prevHasMore` for that older boundary instead of overwriting it.
 */
export function resolveLatestHistoryHasMore(opts: {
  existing: readonly ChatMessage[];
  prevHasMore: boolean | undefined;
  fetched: readonly ChatMessage[];
  merged: readonly ChatMessage[];
  pageHasMore: boolean | undefined;
  rawCount: number;
  pageLimit: number;
}): boolean {
  const pageHasMoreResolved =
    typeof opts.pageHasMore === 'boolean' ? opts.pageHasMore : opts.rawCount >= opts.pageLimit;
  const minFetchedSeq = findOldestPositiveConvSeq(opts.fetched);
  const minMergedSeq = findOldestPositiveConvSeq(opts.merged);
  if (minMergedSeq > 0 && minFetchedSeq > 0 && minMergedSeq < minFetchedSeq) {
    return opts.prevHasMore !== undefined ? opts.prevHasMore : pageHasMoreResolved;
  }
  return pageHasMoreResolved;
}

export function mergeOlderHistoryPage(
  existing: readonly ChatMessage[],
  olderRaw: readonly ChatMessage[],
): { merged: ChatMessage[]; addedCount: number } {
  const existingIds = new Set(existing.filter((m) => m.id > 0).map((m) => m.id));
  const existingSeqs = new Set(existing.filter((m) => m.convSeq > 0).map((m) => m.convSeq));
  let addedCount = 0;
  let merged = [...existing];
  for (const msg of olderRaw) {
    const seenById = msg.id > 0 && existingIds.has(msg.id);
    const seenBySeq = msg.convSeq > 0 && existingSeqs.has(msg.convSeq);
    if (!seenById && !seenBySeq) {
      addedCount += 1;
      if (msg.id > 0) existingIds.add(msg.id);
      if (msg.convSeq > 0) existingSeqs.add(msg.convSeq);
    }
    merged = upsertOrderedMessage(merged, msg).list;
  }
  merged.sort(compareOrderedChatMessages);
  return { merged, addedCount };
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
      const matchesId = Boolean(hot.activeMsgId && hot.activeMsgId > 0 && m.id === hot.activeMsgId);
      const matchesTurnUid = Boolean(hot.turnUid && m.turnUid && m.turnUid === hot.turnUid);
      const matchesTurnId = Boolean(hot.turnId > 0 && m.turnId === hot.turnId);
      if (matchesId || matchesTurnUid || matchesTurnId) return m;
    }
  }
  if (page.settleMsg && !page.settleMsg.isSegment && !page.settleMsg.isTurnTrace) {
    return page.settleMsg;
  }
  return undefined;
}

export async function fetchChatHistoryPage(
  convId: number,
  opts?: { limit?: number; beforeSeq?: number },
): Promise<ChatHistoryPageResult> {
  const effectiveLimit = opts?.limit && opts.limit > 0 ? opts.limit : DEFAULT_HISTORY_PAGE_LIMIT;
  const params: Record<string, unknown> = { conv_id: convId, limit: effectiveLimit };
  if (opts?.beforeSeq && opts.beforeSeq > 0) params.before_seq = opts.beforeSeq;
  const res = await rpcClient.call<{
    has_more?: boolean;
    items?: Record<string, unknown>[];
    messages?: Record<string, unknown>[];
    queued?: Record<string, unknown>[];
    last_turn_status?: string;
    telemetry?: Record<string, unknown> | null;
  }>('chat.msg.history', params);

  const rawItems = res.items ?? res.messages ?? [];
  const normalized = rawItems.map((raw) => normalizeChatMessage(raw, convId));
  let mergedList = [...normalized].sort(compareOrderedChatMessages);
  if (Array.isArray(res.queued) && res.queued.length > 0) {
    for (const rawQ of res.queued) {
      mergedList = upsertOrderedMessage(
        mergedList,
        normalizeChatMessage({ ...rawQ, queue_state: 'QUEUED' }, convId),
      ).list;
    }
  }

  let settleMsg: ChatMessage | undefined;
  if (!opts?.beforeSeq) {
    // BF-643-N3: Return settleMsg to chat.svelte.ts so mergeHistoryWithLiveStreamingInList
    // runs BEFORE finishConv (preventing live bubble eviction on mid-turn history reload).
    settleMsg = resolveHistorySettlingAssistant(mergedList, streamStore.getHot(convId));
    if (res.telemetry && typeof res.telemetry === 'object') {
      streamStore.hydrateConvTelemetry(convId, res.telemetry);
    }
  }

  const rawLastSt =
    res.last_turn_status ?? res.telemetry?.last_turn_status ?? res.telemetry?.lastTurnStatus;
  return {
    items: mergedList,
    rawCount: rawItems.length,
    ...(typeof res.has_more === 'boolean' ? { hasMore: res.has_more } : {}),
    queued: projectQueuedMessages(mergedList),
    lastTurnStatus: typeof rawLastSt === 'string' ? rawLastSt.trim().toLowerCase() : null,
    ...(settleMsg ? { settleMsg } : {}),
  };
}

export async function searchChatHistoryRpc(
  convId: number,
  query: string,
  cached: readonly ChatMessage[],
): Promise<ChatMessage[]> {
  const res = await rpcClient.call<{ items?: Record<string, unknown>[] }>('chat.msg.search', {
    conv_id: convId,
    query,
  });
  const normalized = (res.items ?? []).map((raw) => {
    const id = Number(raw.id ?? raw.msg_id ?? 0);
    const seq = Number(raw.convSeq ?? raw.conv_seq ?? 0);
    const hit = cached.find((m) => (id > 0 && m.id === id) || (seq > 0 && m.convSeq === seq));
    return normalizeChatMessage(
      { ...raw, content: raw.content ?? raw.snippet ?? raw.body_text ?? raw.text ?? '' },
      convId,
      hit,
    );
  });
  return [...normalized].sort((a, b) => a.convSeq - b.convSeq || a.id - b.id);
}

export async function execSendChatMessageRpc(input: {
  convId: number;
  clientMsgId: string;
  trimmed: string;
  opts?: {
    botId?: number;
    senderType?: 'human' | 'bot';
    senderBotId?: number;
    replyToMsgId?: number;
    attachments?: Array<Record<string, unknown>>;
    deliveryMode?: string;
  };
}): Promise<{
  msg_id?: number;
  msg_uid?: string;
  msgUid?: string;
  client_msg_id?: string;
  id?: number;
  conv_seq?: number;
  turn_id?: number;
  exec_device_offline?: boolean;
  status?: ChatMessage['status'];
  queue_state?: unknown;
  actual_delivery_mode?: string;
}> {
  const hasAtt = Boolean(input.opts?.attachments && input.opts.attachments.length > 0);
  const senderType = input.opts?.senderType === 'bot' ? 'bot' : 'human';
  const senderBotId =
    senderType === 'bot' && input.opts?.senderBotId && input.opts.senderBotId > 0
      ? input.opts.senderBotId
      : undefined;
  const params: Record<string, unknown> = {
    conv_id: input.convId,
    client_msg_id: input.clientMsgId,
    sender_type: senderType,
    ...(senderBotId ? { sender_bot_id: senderBotId } : {}),
    text: input.trimmed,
    body_text: input.trimmed,
    ...(input.opts?.botId ? { bot_id: input.opts.botId } : {}),
    ...(input.opts?.replyToMsgId ? { reply_to_msg_id: input.opts.replyToMsgId } : {}),
    ...(input.opts?.deliveryMode ? { delivery_mode: input.opts.deliveryMode } : {}),
    ...(hasAtt ? { attachments: input.opts!.attachments, attachments_json: JSON.stringify(input.opts!.attachments) } : {}),
  };
  return rpcClient.call('chat.msg.send', params);
}

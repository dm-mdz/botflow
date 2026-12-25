import { isTerminalMsgLifecycleStatus } from './chat_normalizers';
import {
  cleanIdentity, compareOrderedChatMessages, findMatchingOptimisticStubIndexForServerUser,
  hasConflictingPositiveIds, isSameOrderedMessage, upsertOrderedMessage,
} from './chat_ordered_pipe';
import type { ChatMessage } from './chat_types';

export const ACTIVE_STREAM_PLACEHOLDER_PREFIX = 'active-stream-';

export function makeActiveStreamPlaceholderId(convId: number): string {
  return `${ACTIVE_STREAM_PLACEHOLDER_PREFIX}${convId}`;
}

/** Canonical single active-stream placeholder clientMsgId (preserved export alias). */
export function makeOptimisticStreamClientId(convId: number): string {
  return makeActiveStreamPlaceholderId(convId);
}

export function isActiveStreamPlaceholderId(
  clientMsgId: string | undefined,
  convId: number,
): boolean {
  return Boolean(clientMsgId && clientMsgId === makeActiveStreamPlaceholderId(convId));
}

export function resolvePersistedConvSeq(
  nextId: number,
  incomingSeq: number | undefined,
  fallbackSeq: number,
): number {
  return nextId > 0 && incomingSeq && incomingSeq > 0 ? incomingSeq : fallbackSeq;
}

export function isUnpersistedStreamingPlaceholder(
  m: ChatMessage,
  convId: number,
  turnId?: number,
  turnUid?: string,
): boolean {
  if (m.id > 0 || m.convId !== convId || m.senderRole !== 'assistant') return false;
  if (isActiveStreamPlaceholderId(m.clientMsgId, convId)) {
    if (turnUid && m.turnUid && m.turnUid !== turnUid) return false;
    return true;
  }
  if (turnUid && m.turnUid && m.turnUid !== turnUid) return false;
  const turnCompatible =
    !turnId || turnId <= 0 || !m.turnId || m.turnId <= 0 || m.turnId === turnId;
  return turnCompatible && m.msgStatus === 'streaming';
}

function pickArr<T>(
  incoming: readonly T[] | undefined,
  live: readonly T[] | undefined,
  terminal: boolean,
): T[] | undefined {
  const incLen = incoming?.length ?? 0;
  const liveLen = live?.length ?? 0;
  if (terminal) return (incLen > 0 ? incoming : live) as T[] | undefined;
  return (liveLen > incLen ? live : incoming) as T[] | undefined;
}

/**
 * Preserves accumulated live stream-head chunks across placeholder -> persisted handoff
 * and mid-stream history reloads (d7c8cb3d head-drop guard).
 */
export function mergeLiveStreamingFields(incoming: ChatMessage, live: ChatMessage): ChatMessage {
  const terminal = isTerminalMsgLifecycleStatus(incoming.msgStatus);
  const content = terminal
    ? incoming.content !== ''
      ? incoming.content
      : live.content
    : live.content.length > incoming.content.length
      ? live.content
      : incoming.content;
  const thinking = terminal
    ? incoming.thinking || live.thinking
    : (live.thinking?.length ?? 0) > (incoming.thinking?.length ?? 0)
      ? live.thinking
      : incoming.thinking;
  return {
    ...incoming,
    content,
    thinking,
    blocks: pickArr(incoming.blocks, live.blocks, terminal),
    toolSteps: pickArr(incoming.toolSteps, live.toolSteps, terminal),
    thinkingMs:
      incoming.thinkingMs && incoming.thinkingMs > 0 ? incoming.thinkingMs : live.thinkingMs,
    turnId: incoming.turnId && incoming.turnId > 0 ? incoming.turnId : live.turnId,
    ...(incoming.turnUid || live.turnUid ? { turnUid: incoming.turnUid || live.turnUid } : {}),
    ...(incoming.msgUid || live.msgUid ? { msgUid: incoming.msgUid || live.msgUid } : {}),
    ...(incoming.abortReason || live.abortReason ? { abortReason: incoming.abortReason || live.abortReason } : {}),
  };
}

export function absorbUnpersistedStreamingPlaceholdersInList(
  existingList: readonly ChatMessage[],
  opts: { convId: number; msgId: number; turnId?: number; turnUid?: string },
  incoming?: ChatMessage,
): { list: ChatMessage[]; absorbed: ChatMessage | null; merged: ChatMessage | undefined } {
  let absorbed: ChatMessage | null = null;
  let removedAny = false;
  const kept: ChatMessage[] = [];
  for (const m of existingList) {
    if (isUnpersistedStreamingPlaceholder(m, opts.convId, opts.turnId, opts.turnUid)) {
      removedAny = true;
      absorbed = absorbed === null ? m : mergeLiveStreamingFields(m, absorbed);
      continue;
    }
    kept.push(m);
  }
  if (!removedAny) return { list: [...existingList], absorbed: null, merged: incoming };
  if (!incoming || !absorbed) return { list: kept, absorbed, merged: incoming };
  return { list: kept, absorbed, merged: mergeLiveStreamingFields(incoming, absorbed) };
}

export function upsertMessageAbsorbingPlaceholdersInList(
  existingList: readonly ChatMessage[],
  msg: ChatMessage,
  opts?: { explicitStatus?: boolean },
): ChatMessage[] {
  if (msg.senderRole === 'assistant' && msg.id > 0) {
    const { list: cleaned, merged } = absorbUnpersistedStreamingPlaceholdersInList(
      existingList,
      { convId: msg.convId, msgId: msg.id, turnId: msg.turnId, turnUid: msg.turnUid },
      msg,
    );
    return upsertOrderedMessage(cleaned, merged ?? msg, opts).list;
  }
  return upsertOrderedMessage(existingList, msg, opts).list;
}

/**
 * Merges a fetched `chat.msg.list` page with live in-memory streaming messages & recent
 * local user messages so a mid-stream lagging history reload never drops live chunks or steers.
 */
export function mergeHistoryWithLiveStreamingInList(
  prevList: readonly ChatMessage[],
  fetchedList: readonly ChatMessage[],
  activeStream?: {
    active?: boolean;
    optimistic?: boolean;
    turnId?: number;
    turnUid?: string;
    activeMsgId?: number;
    activeMsgUid?: string;
  } | null,
): ChatMessage[] {
  let nextItems = [...fetchedList];
  let minFetchedSeq = Number.POSITIVE_INFINITY;
  let maxFetchedSeq = 0;
  const fetchedIds = new Set<number>();
  for (const m of fetchedList) {
    if (m.id > 0) fetchedIds.add(m.id);
    if (m.convSeq > 0) {
      if (m.convSeq < minFetchedSeq) minFetchedSeq = m.convSeq;
      if (m.convSeq > maxFetchedSeq) maxFetchedSeq = m.convSeq;
    }
  }

  // BF-722: Preserve already-paginated older persisted messages when a latest-page refresh
  // (TTL expiry, sync reload, or Bot perspective limit=40 hydration) overlaps or is contiguous
  // with cached history. If a gap exists (maxPrevSeq + 1 < minFetchedSeq), drop stale older rows
  // so loadOlderHistory fetches the gap cleanly instead of gluing disjoint history.
  if (Number.isFinite(minFetchedSeq) && minFetchedSeq > 0 && prevList.length > 0) {
    let maxPrevSeq = 0;
    let hasIdOverlap = false;
    for (const prev of prevList) {
      if (prev.id > 0 && fetchedIds.has(prev.id)) hasIdOverlap = true;
      if (prev.id > 0 && prev.convSeq > maxPrevSeq) maxPrevSeq = prev.convSeq;
    }
    if (hasIdOverlap || maxPrevSeq >= minFetchedSeq - 1) {
      for (const prev of prevList) {
        if (prev.id <= 0 || prev.convSeq <= 0 || prev.convSeq >= minFetchedSeq) continue;
        if (fetchedIds.has(prev.id)) continue;
        if ((prev.queueState ?? prev.status) === 'WITHDRAWN') continue;
        nextItems.push(prev);
      }
    }
  }

  // Reserve strong matches first, including persisted rows already in history.
  // Replaying the same page must not consume a second identical send.
  const claimed = new Set<ChatMessage>();
  const reserved = new Set<ChatMessage>();
  for (const prev of prevList) {
    if (prev.senderRole !== 'user') continue;
    const match = fetchedList.find((m) => isSameOrderedMessage(m, prev));
    if (match) {
      claimed.add(prev);
      reserved.add(match);
    }
  }
  const candidates = prevList.filter((m) => m.id > 0 || !claimed.has(m));
  if (candidates.some((m) => m.senderRole === 'user' && m.id <= 0 && m.convSeq <= 0)) {
    for (const server of fetchedList) {
      if (reserved.has(server)) continue;
      const index = findMatchingOptimisticStubIndexForServerUser(candidates, server);
      if (index >= 0) claimed.add(candidates.splice(index, 1)[0]!);
    }
  }

  // BF-643-N3: Monotonically preserve unpersisted or newer local user messages across lagging history reloads.
  for (const prev of prevList) {
    if (prev.senderRole !== 'user') continue;
    if ((prev.queueState ?? prev.status) === 'WITHDRAWN') continue;
    if (claimed.has(prev)) continue;
    const isNewerThanFetched = prev.id <= 0 || prev.convSeq > maxFetchedSeq;
    if (isNewerThanFetched || (activeStream?.active && Boolean(prev.clientMsgId))) {
      nextItems = upsertOrderedMessage(nextItems, prev, { explicitStatus: false }).list;
    }
  }

  for (const prev of prevList) {
    if (prev.senderRole !== 'assistant' || prev.msgStatus !== 'streaming') continue;
    const hasSettledForTurn = nextItems.some((m) => {
      if (m.senderRole !== 'assistant') return false;
      if (m.isSegment || m.isTurnTrace || m.msgKind === 'turn_trace') return false;
      if (!isTerminalMsgLifecycleStatus(m.msgStatus)) return false;
      if (prev.turnUid && m.turnUid) return m.turnUid === prev.turnUid;
      return Boolean(prev.turnId && prev.turnId > 0 && m.turnId === prev.turnId);
    });
    if (prev.id > 0) {
      const uid = cleanIdentity(prev.msgUid);
      let matchIdx = uid ? nextItems.findIndex((m) => cleanIdentity(m.msgUid) === uid) : -1;
      if (matchIdx < 0) {
        matchIdx = nextItems.findIndex((m) => !hasConflictingPositiveIds(m.id, prev.id) &&
          (m.id === prev.id || (prev.convSeq > 0 && m.convSeq === prev.convSeq)));
      }
      if (matchIdx >= 0) {
        const fetched = nextItems[matchIdx]!;
        if (!isTerminalMsgLifecycleStatus(fetched.msgStatus)) {
          nextItems[matchIdx] = mergeLiveStreamingFields(fetched, prev);
        }
      } else if (activeStream?.active && !hasSettledForTurn) {
        nextItems = upsertOrderedMessage(nextItems, prev, { explicitStatus: false }).list;
      }
      continue;
    }
    if (!activeStream?.active) continue;
    // BF-638 P0-1: Strict msgUid / turnUid / positive turnId match — ZERO `turnId <= 0` wildcard!
    const matchStreamingIdx = nextItems.findIndex(
      (m) =>
        m.senderRole === 'assistant' &&
        m.id > 0 &&
        m.msgStatus === 'streaming' &&
        ((Boolean(prev.msgUid) && m.msgUid === prev.msgUid) ||
          (Boolean(prev.turnUid) && m.turnUid === prev.turnUid) ||
          (!prev.turnUid && !m.turnUid && Boolean(prev.turnId && prev.turnId > 0 && m.turnId === prev.turnId))),
    );
    if (matchStreamingIdx >= 0) {
      nextItems[matchStreamingIdx] = mergeLiveStreamingFields(nextItems[matchStreamingIdx]!, prev);
    } else if (!hasSettledForTurn && !nextItems.some((m) => m.msgStatus === 'streaming')) {
      nextItems = upsertOrderedMessage(nextItems, prev, { explicitStatus: false }).list;
    }
  }
  nextItems.sort(compareOrderedChatMessages);
  return nextItems;
}

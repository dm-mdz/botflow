import { mergeToolStepUpdate } from '../lib/tool_step_title';
import { isTerminalMsgLifecycleStatus, mergeMsgLifecycleStatus } from './chat_normalizers';
import type { ChatMessage, MessageLifecycleStatus, MessageQueueState } from './chat_types';
import type { PendingStreamEvent } from './stream_batcher';
import { appendBlockEvent, deriveFieldsFromBlocks } from './stream_blocks';
import type { ResumeMessagePayload, StreamToolStepLike } from './stream_turn_helpers';

export const ACTIVE_STREAM_PLACEHOLDER_PREFIX = 'active-stream-';
export const makeActiveStreamPlaceholderId = (convId: number): string => `${ACTIVE_STREAM_PLACEHOLDER_PREFIX}${convId}`;
export const makeOptimisticStreamClientId = (convId: number): string => makeActiveStreamPlaceholderId(convId);
export const isActiveStreamPlaceholderId = (cid: string | undefined, convId: number): boolean => Boolean(cid && cid === makeActiveStreamPlaceholderId(convId));
export const cleanIdentity = (v: unknown): string => (typeof v === 'string' ? v.trim() : '');
export const hasConflictingPositiveIds = (a: number, b: number): boolean => a > 0 && b > 0 && a !== b;
export const matchesMessageKey = (m: { msgUid?: string; clientMsgId?: string }, uid: string, cid: string): boolean =>
  (uid !== '' && cleanIdentity(m.msgUid) === uid) || (cid !== '' && cleanIdentity(m.clientMsgId) === cid);
export const isNonOfflineDirectInterruptOrSteer = (m: Pick<ChatMessage, 'steered' | 'actualDeliveryMode' | 'execDeviceOffline'>): boolean =>
  m.execDeviceOffline !== true && (m.steered === true || m.actualDeliveryMode === 'steered' || m.actualDeliveryMode === 'interrupted');

type SortKey = Pick<ChatMessage, 'convSeq' | 'id' | 'clientMsgId'> & Partial<Pick<ChatMessage, 'senderRole' | 'msgStatus' | 'queueState' | 'status' | 'createdAtMs'>>;
const isUnseqStream = (m: SortKey): boolean =>
  m.senderRole === 'assistant' && (m.msgStatus === 'streaming' || cleanIdentity(m.clientMsgId).startsWith(ACTIVE_STREAM_PLACEHOLDER_PREFIX) || cleanIdentity(m.clientMsgId) === '__bf_active_stream__');
const msgBucket = (m: SortKey): number => {
  const st = m.queueState ?? m.status;
  if (st === 'QUEUED') return 3;
  if (m.convSeq > 0) return 0;
  if ((m.senderRole === 'user' && st !== 'WITHDRAWN') || isUnseqStream(m)) return 1;
  return 3;
};

export function compareOrderedChatMessages(a: SortKey, b: SortKey): number {
  const db = msgBucket(a) - msgBucket(b);
  if (db !== 0) return db;
  if (msgBucket(a) === 1) {
    const aTs = a.createdAtMs && a.createdAtMs > 0 ? a.createdAtMs : Number.POSITIVE_INFINITY;
    const bTs = b.createdAtMs && b.createdAtMs > 0 ? b.createdAtMs : Number.POSITIVE_INFINITY;
    if (aTs !== bTs) return aTs - bTs;
    const dr = (isUnseqStream(a) ? 1 : 0) - (isUnseqStream(b) ? 1 : 0);
    if (dr !== 0) return dr;
  }
  if ((a.convSeq > 0) !== (b.convSeq > 0)) return a.convSeq > 0 ? -1 : 1;
  if (a.convSeq > 0 && a.convSeq !== b.convSeq) return a.convSeq - b.convSeq;
  if ((a.id > 0) !== (b.id > 0)) return a.id > 0 ? -1 : 1;
  if (a.id > 0 && a.id !== b.id) return a.id - b.id;
  const ac = cleanIdentity(a.clientMsgId);
  const bc = cleanIdentity(b.clientMsgId);
  return ac !== bc ? (ac < bc ? -1 : 1) : a.id - b.id;
}

export const isSameOrderedMessage = (a: ChatMessage, b: ChatMessage): boolean =>
  matchesMessageKey(a, cleanIdentity(b.msgUid), cleanIdentity(b.clientMsgId)) ||
  (!hasConflictingPositiveIds(a.id, b.id) && ((b.id > 0 && a.id === b.id) || (b.convSeq > 0 && a.convSeq === b.convSeq)));

export const projectQueuedMessages = (msgs: readonly ChatMessage[]): ChatMessage[] =>
  msgs.filter((m) => (m.queueState ?? m.status) === 'QUEUED' && !isNonOfflineDirectInterruptOrSteer(m)).sort(compareOrderedChatMessages);

export function findMatchingOptimisticStubIndexForServerUser(rows: readonly ChatMessage[], server: ChatMessage, nowMs = Date.now()): number {
  if (server.id <= 0 || server.senderRole !== 'user' || (server.queueState ?? server.status) === 'WITHDRAWN') return -1;
  const cid = cleanIdentity(server.clientMsgId);
  const text = server.content.trim();
  const attLen = server.attachments?.length ?? 0;
  const ref = server.createdAtMs > 0 ? server.createdAtMs : nowMs;
  let maxSeq = 0;
  for (const m of rows) if ((m.convId <= 0 || server.convId <= 0 || m.convId === server.convId) && m.id > 0 && !(m.senderRole === 'assistant' && m.msgStatus === 'streaming')) maxSeq = Math.max(maxSeq, m.convSeq);
  if (server.convSeq > 0 && server.convSeq <= maxSeq) return -1;
  let best = -1;
  for (let i = 0; i < rows.length; i += 1) {
    const m = rows[i]!;
    if ((m.convId > 0 && server.convId > 0 && m.convId !== server.convId) || m.id > 0 || m.convSeq > 0 || m.senderRole !== 'user' || (m.queueState ?? m.status) === 'WITHDRAWN') continue;
    const lcid = cleanIdentity(m.clientMsgId);
    if ((cid && lcid && cid !== lcid) || m.content.trim() !== text || (!text && (!attLen || m.attachments?.length !== attLen))) continue;
    if (!(m.createdAtMs > 0) || Math.abs(ref - m.createdAtMs) > 60_000) continue;
    if (best < 0 || m.createdAtMs < rows[best]!.createdAtMs) best = i;
  }
  return best;
}

export function reconcileMessageStatus(prev: ChatMessage | undefined, inc: ChatMessage, explicit = true): MessageQueueState {
  const prevSt = prev ? (prev.queueState ?? prev.status) : undefined;
  const rawSt = inc.queueState ?? inc.status;
  const direct = isNonOfflineDirectInterruptOrSteer({ steered: inc.steered || prev?.steered, actualDeliveryMode: inc.actualDeliveryMode ?? prev?.actualDeliveryMode, execDeviceOffline: inc.execDeviceOffline ?? prev?.execDeviceOffline });
  const nextSt: MessageQueueState = rawSt === 'QUEUED' && direct ? 'DISPATCHED' : rawSt;
  if (!prevSt || prevSt === 'WITHDRAWN' || nextSt === 'WITHDRAWN') return prevSt === 'WITHDRAWN' ? 'WITHDRAWN' : nextSt;
  if (!explicit) return inc.fedTurnId && inc.fedTurnId > 0 ? 'DISPATCHED' : (prevSt === 'QUEUED' && direct ? 'DISPATCHED' : prevSt);
  return prevSt === 'DISPATCHED' && nextSt === 'QUEUED' ? 'DISPATCHED' : nextSt;
}

function mergePair(prev: ChatMessage, msg: ChatMessage, explicit: boolean): ChatMessage {
  const nextFed = msg.fedTurnId && msg.fedTurnId > 0 ? msg.fedTurnId : prev.fedTurnId;
  const qs = reconcileMessageStatus(prev, { ...msg, fedTurnId: nextFed }, explicit);
  const ms = mergeMsgLifecycleStatus(prev.msgStatus, msg.msgStatus);
  const bothStream = prev.msgStatus === 'streaming' && ms === 'streaming';
  const pickLong = (a?: string, b?: string) => ((a?.length ?? 0) > (b?.length ?? 0) ? a : b);
  return {
    ...prev, ...msg,
    id: msg.id > 0 ? msg.id : prev.id,
    ...(msg.msgUid || prev.msgUid ? { msgUid: msg.msgUid || prev.msgUid } : {}),
    convSeq: msg.convSeq > 0 ? msg.convSeq : prev.convSeq,
    clientMsgId: msg.clientMsgId || prev.clientMsgId,
    content: bothStream ? (pickLong(prev.content, msg.content) ?? '') : (msg.content !== '' ? msg.content : prev.content),
    senderName: msg.senderName || prev.senderName,
    replyToMsgId: msg.replyToMsgId ?? prev.replyToMsgId,
    turnId: msg.turnId && msg.turnId > 0 ? msg.turnId : prev.turnId,
    ...(msg.turnUid || prev.turnUid ? { turnUid: msg.turnUid || prev.turnUid } : {}),
    fedTurnId: nextFed,
    ...(msg.fedTurnUid || prev.fedTurnUid ? { fedTurnUid: msg.fedTurnUid || prev.fedTurnUid } : {}),
    fedMsgIds: msg.fedMsgIds?.length ? msg.fedMsgIds : prev.fedMsgIds,
    fedMsgRange: msg.fedMsgRange ?? prev.fedMsgRange,
    ...(msg.steered || prev.steered ? { steered: true } : {}),
    ...(msg.isSegment || prev.isSegment ? { isSegment: true } : {}),
    ...(msg.isTurnTrace || prev.isTurnTrace || msg.msgKind === 'turn_trace' || prev.msgKind === 'turn_trace' ? { isTurnTrace: true } : {}),
    thinking: bothStream ? pickLong(prev.thinking, msg.thinking) : (msg.thinking || prev.thinking),
    thinkingMs: msg.thinkingMs && msg.thinkingMs > 0 ? msg.thinkingMs : prev.thinkingMs,
    toolSteps: bothStream ? ((prev.toolSteps?.length ?? 0) > (msg.toolSteps?.length ?? 0) ? prev.toolSteps : msg.toolSteps) : (msg.toolSteps?.length ? msg.toolSteps : prev.toolSteps),
    blocks: bothStream ? ((prev.blocks?.length ?? 0) > (msg.blocks?.length ?? 0) ? prev.blocks : msg.blocks) : (msg.blocks?.length ? msg.blocks : prev.blocks),
    attachments: msg.attachments?.length ? msg.attachments : prev.attachments,
    cardMeta: msg.cardMeta ?? prev.cardMeta,
    finishedAtMs: msg.finishedAtMs && msg.finishedAtMs > 0 ? msg.finishedAtMs : prev.finishedAtMs,
    ...(msg.canWithdraw !== undefined ? { canWithdraw: msg.canWithdraw } : prev.canWithdraw !== undefined ? { canWithdraw: prev.canWithdraw } : {}),
    ...(msg.canPromote !== undefined ? { canPromote: msg.canPromote } : prev.canPromote !== undefined ? { canPromote: prev.canPromote } : {}),
    queueState: qs, msgStatus: ms, status: qs,
  };
}
const isEmptyStreamRow = (m: ChatMessage): boolean =>
  !m.content.trim() && !m.thinking?.trim() && !m.blocks?.length && !m.toolSteps?.length && !m.attachments?.length && !m.cardMeta && !m.errorMessage;
const closeRowSteps = (m: ChatMessage): Partial<Pick<ChatMessage, 'toolSteps' | 'blocks'>> => ({
  ...(m.toolSteps?.some((s) => s.status === 'running') ? { toolSteps: m.toolSteps.map((s) => (s.status === 'running' ? { ...s, status: 'done' } : s)) } : {}),
  ...(m.blocks?.some((b) => b.kind === 'tool' && b.status === 'running') ? { blocks: m.blocks.map((b) => (b.kind === 'tool' && b.status === 'running' ? { ...b, status: 'done' as const } : b)) } : {}),
});
export function finalizeAllStreamingRowsInList(
  list: readonly ChatMessage[],
  status: 'done' | 'cancelled' | 'error',
  keep?: ChatMessage,
): { list: ChatMessage[]; changed: boolean } {
  const patch: Partial<ChatMessage> = status === 'cancelled' ? { msgStatus: 'aborted', cancelled: true } : status === 'error' ? { msgStatus: 'error', queueState: 'FAILED', status: 'FAILED' } : { msgStatus: 'done' };
  let changed = false;
  const out: ChatMessage[] = [];
  for (const m of list) {
    const hasRun = m.senderRole === 'assistant' && Boolean(m.toolSteps?.some((s) => s.status === 'running') || m.blocks?.some((b) => b.kind === 'tool' && b.status === 'running'));
    if (m === keep || m.senderRole !== 'assistant' || (m.msgStatus !== 'streaming' && (!hasRun || Boolean(keep)))) out.push(m);
    else if (m.msgStatus === 'streaming' && isEmptyStreamRow(m)) changed = true;
    else {
      changed = true;
      out.push({ ...m, ...(m.msgStatus === 'streaming' ? patch : {}), ...closeRowSteps(m), ...(m.msgStatus === 'streaming' && !m.finishedAtMs ? { finishedAtMs: Date.now() } : {}) });
    }
  }
  return { list: out, changed };
}

export function upsertOrderedMessage(existingList: readonly ChatMessage[], msg: ChatMessage, opts?: { explicitStatus?: boolean }): { list: ChatMessage[]; merged: ChatMessage } {
  const explicit = opts?.explicitStatus !== false;
  const matches: ChatMessage[] = [];
  let rest: ChatMessage[] = [];
  for (const m of existingList) (isSameOrderedMessage(m, msg) ? matches : rest).push(m);
  if (matches.length > 0) {
    for (let i = 0; i < matches.length; i += 1) {
      const nextRest: ChatMessage[] = [];
      for (const m of rest) (isSameOrderedMessage(m, matches[i]!) ? matches : nextRest).push(m);
      rest = nextRest;
    }
  } else if (msg.id > 0) {
    const idx = findMatchingOptimisticStubIndexForServerUser(rest, msg);
    if (idx >= 0) matches.push(rest.splice(idx, 1)[0]!);
  }
  let merged: ChatMessage;
  if (matches.length > 0) {
    matches.sort((a, b) => ((a.id > 0 ? 1 : 0) - (b.id > 0 ? 1 : 0)) || compareOrderedChatMessages(a, b));
    let prev = matches[0]!;
    for (let i = 1; i < matches.length; i += 1) prev = mergePair(prev, matches[i]!, matches[i]!.id > 0);
    merged = mergePair(prev, msg, explicit);
  } else {
    const raw = msg.queueState ?? msg.status;
    const qs: MessageQueueState = raw === 'QUEUED' && isNonOfflineDirectInterruptOrSteer(msg) ? 'DISPATCHED' : raw;
    merged = { ...msg, queueState: qs, msgStatus: msg.msgStatus ?? 'done', status: qs };
  }
  const sorted = [...rest, merged].sort(compareOrderedChatMessages);
  const list = merged.senderRole === 'assistant' && merged.msgStatus === 'streaming'
    ? finalizeAllStreamingRowsInList(sorted, 'done', merged).list
    : sorted;
  return { list, merged };
}

export const applyDispatchedBatchToPipe = (list: readonly ChatMessage[], fedIds: readonly number[], fedTurnId: number, fedTurnUid = ''): ChatMessage[] => {
  const ids = new Set(fedIds.filter((id) => Number.isFinite(id) && id > 0));
  if (ids.size === 0) return [...list];
  const uid = fedTurnUid.trim();
  return list.map((m) => (!ids.has(m.id) || (m.queueState ?? m.status) === 'WITHDRAWN' ? m : { ...m, queueState: 'DISPATCHED' as const, status: 'DISPATCHED' as const, canWithdraw: false, canPromote: false, fedTurnId: fedTurnId > 0 ? fedTurnId : m.fedTurnId, ...(uid ? { fedTurnUid: uid } : {}) })).sort(compareOrderedChatMessages);
};

export const applyRequeuedBatchToPipe = (list: readonly ChatMessage[], msgIds: readonly number[]): ChatMessage[] => {
  const ids = new Set(msgIds.filter((id) => Number.isFinite(id) && id > 0));
  if (ids.size === 0) return [...list];
  return list.map((m) => (!ids.has(m.id) || (m.queueState ?? m.status) === 'WITHDRAWN' ? m : { ...m, queueState: 'QUEUED' as const, status: 'QUEUED' as const, canWithdraw: true, canPromote: true })).sort(compareOrderedChatMessages);
};

export function isUnpersistedStreamingPlaceholder(m: ChatMessage, convId: number, turnId?: number, turnUid?: string): boolean {
  if (m.id > 0 || m.convId !== convId || m.senderRole !== 'assistant') return false;
  if (turnUid && m.turnUid && m.turnUid !== turnUid) return false;
  if (isActiveStreamPlaceholderId(m.clientMsgId, convId)) return true;
  return (!turnId || turnId <= 0 || !m.turnId || m.turnId <= 0 || m.turnId === turnId) && m.msgStatus === 'streaming';
}

export function mergeLiveStreamingFields(inc: ChatMessage, live: ChatMessage): ChatMessage {
  const term = isTerminalMsgLifecycleStatus(inc.msgStatus);
  const pick = <T>(a?: readonly T[], b?: readonly T[]) => (term ? (a?.length ? a : b) : ((b?.length ?? 0) > (a?.length ?? 0) ? b : a)) as T[] | undefined;
  return {
    ...inc,
    content: term ? (inc.content !== '' ? inc.content : live.content) : (live.content.length > inc.content.length ? live.content : inc.content),
    thinking: term ? (inc.thinking || live.thinking) : ((live.thinking?.length ?? 0) > (inc.thinking?.length ?? 0) ? live.thinking : inc.thinking),
    blocks: pick(inc.blocks, live.blocks),
    toolSteps: pick(inc.toolSteps, live.toolSteps),
    thinkingMs: inc.thinkingMs && inc.thinkingMs > 0 ? inc.thinkingMs : live.thinkingMs,
    turnId: inc.turnId && inc.turnId > 0 ? inc.turnId : live.turnId,
    ...(inc.turnUid || live.turnUid ? { turnUid: inc.turnUid || live.turnUid } : {}),
    ...(inc.msgUid || live.msgUid ? { msgUid: inc.msgUid || live.msgUid } : {}),
    ...(inc.abortReason || live.abortReason ? { abortReason: inc.abortReason || live.abortReason } : {}),
  };
}

export function absorbUnpersistedStreamingPlaceholdersInList(
  existingList: readonly ChatMessage[],
  opts: { convId: number; msgId: number; turnId?: number; turnUid?: string },
  incoming?: ChatMessage,
): { list: ChatMessage[]; absorbed: ChatMessage | null; merged: ChatMessage | undefined } {
  let absorbed: ChatMessage | null = null;
  const kept: ChatMessage[] = [];
  for (const m of existingList) {
    if (isUnpersistedStreamingPlaceholder(m, opts.convId, opts.turnId, opts.turnUid)) {
      absorbed = absorbed === null ? m : mergeLiveStreamingFields(m, absorbed);
    } else kept.push(m);
  }
  if (!absorbed) return { list: [...existingList], absorbed: null, merged: incoming };
  return { list: kept, absorbed, merged: incoming ? mergeLiveStreamingFields(incoming, absorbed) : incoming };
}

const isUnchangedSettledMsg = (p: ChatMessage, n: ChatMessage): boolean =>
  p.id === n.id && p.convSeq === n.convSeq && p.content === n.content && p.msgStatus === n.msgStatus &&
  (p.queueState ?? p.status) === (n.queueState ?? n.status) && p.thinking === n.thinking &&
  (p.blocks?.length ?? 0) === (n.blocks?.length ?? 0) && (p.toolSteps?.length ?? 0) === (n.toolSteps?.length ?? 0) &&
  (p.attachments?.length ?? 0) === (n.attachments?.length ?? 0) && p.errorMessage === n.errorMessage && p.finishedAtMs === n.finishedAtMs;

const isAuthoritativeDoneAsst = (m: ChatMessage): boolean =>
  m.senderRole === 'assistant' && m.msgStatus === 'done' && !m.isSegment && !m.isTurnTrace && m.msgKind !== 'turn_trace' && m.msgKind !== 'subbot_reply';

export function reconcileQueuedMsgsInList(list: ChatMessage[], serverQueuedIds?: ReadonlySet<number>, maxFetchedSeq = 0): ChatMessage[] {
  const fedIds = new Set<number>();
  const fedRanges: Array<{ firstId: number; lastId: number }> = [];
  for (const m of list) {
    if (!isAuthoritativeDoneAsst(m)) continue;
    if (m.fedMsgIds) for (const id of m.fedMsgIds) if (id > 0) fedIds.add(id);
    if (m.fedMsgRange && m.fedMsgRange.firstId > 0 && m.fedMsgRange.lastId >= m.fedMsgRange.firstId) fedRanges.push(m.fedMsgRange);
  }
  let changed = false;
  const out = list.map((m) => {
    if (m.senderRole !== 'user' || (m.queueState ?? m.status) !== 'QUEUED' || m.execDeviceOffline === true) return m;
    const alreadyFed = (m.fedTurnId ?? 0) > 0 || (m.id > 0 && (fedIds.has(m.id) || fedRanges.some((r) => m.id >= r.firstId && m.id <= r.lastId)));
    const missingFromSrv = m.id > 0 && serverQueuedIds !== undefined && !serverQueuedIds.has(m.id) && (maxFetchedSeq === 0 || m.convSeq <= 0 || m.convSeq <= maxFetchedSeq);
    if (!alreadyFed && !missingFromSrv) return m;
    changed = true;
    return { ...m, queueState: 'DISPATCHED' as const, status: 'DISPATCHED' as const, canWithdraw: false, canPromote: false };
  });
  return changed ? out.sort(compareOrderedChatMessages) : list;
}

export function upsertMessageAbsorbingPlaceholdersInList(existingList: readonly ChatMessage[], msg: ChatMessage, opts?: { explicitStatus?: boolean }): ChatMessage[] {
  const nextList = msg.senderRole === 'assistant' && msg.id > 0
    ? (() => {
        const { list, merged } = absorbUnpersistedStreamingPlaceholdersInList(existingList, { convId: msg.convId, msgId: msg.id, turnId: msg.turnId, turnUid: msg.turnUid }, msg);
        return upsertOrderedMessage(list, merged ?? msg, opts).list;
      })()
    : upsertOrderedMessage(existingList, msg, opts).list;
  const hasAsstProof = isAuthoritativeDoneAsst(msg) && (Boolean(msg.fedMsgIds?.length) || Boolean(msg.fedMsgRange));
  const hasUserFedProof = msg.senderRole === 'user' && (msg.fedTurnId ?? 0) > 0;
  return hasAsstProof || hasUserFedProof ? reconcileQueuedMsgsInList(nextList) : nextList;
}

export function mergeHistoryWithLiveStreamingInList(
  prevList: readonly ChatMessage[],
  fetchedList: readonly ChatMessage[],
  activeStream?: { active?: boolean; optimistic?: boolean; turnId?: number; turnUid?: string; activeMsgId?: number; activeMsgUid?: string } | null,
  serverQueuedIds?: ReadonlySet<number>,
): ChatMessage[] {
  const prevSettledById = new Map<number, ChatMessage>();
  for (const p of prevList) if (p.id > 0 && p.msgStatus !== 'streaming') prevSettledById.set(p.id, p);
  let nextItems = fetchedList.map((m) => {
    const prev = m.id > 0 && m.msgStatus !== 'streaming' ? prevSettledById.get(m.id) : undefined;
    return prev && isUnchangedSettledMsg(prev, m) ? prev : m;
  });
  let minSeq = Number.POSITIVE_INFINITY;
  let maxSeq = 0;
  const fetchedIds = new Set<number>();
  for (const m of fetchedList) {
    if (m.id > 0) fetchedIds.add(m.id);
    if (m.convSeq > 0) { minSeq = Math.min(minSeq, m.convSeq); maxSeq = Math.max(maxSeq, m.convSeq); }
  }
  if (Number.isFinite(minSeq) && prevList.length > 0) {
    const overlap = prevList.some((p) => (p.id > 0 && fetchedIds.has(p.id)) || (p.id > 0 && p.convSeq >= minSeq - 1));
    if (overlap) {
      for (const p of prevList) if (p.id > 0 && p.convSeq > 0 && p.convSeq < minSeq && !fetchedIds.has(p.id) && (p.queueState ?? p.status) !== 'WITHDRAWN') nextItems.push(p);
    }
  }
  const claimed = new Set<ChatMessage>();
  const reserved = new Set<ChatMessage>();
  for (const p of prevList) {
    if (p.senderRole !== 'user') continue;
    const hit = fetchedList.find((m) => isSameOrderedMessage(m, p));
    if (hit) { claimed.add(p); reserved.add(hit); }
  }
  const cands = prevList.filter((m) => m.id > 0 || !claimed.has(m));
  for (const srv of fetchedList) {
    if (reserved.has(srv)) continue;
    const idx = findMatchingOptimisticStubIndexForServerUser(cands, srv);
    if (idx >= 0) claimed.add(cands.splice(idx, 1)[0]!);
  }
  for (const p of prevList) {
    if (p.senderRole === 'user' && (p.queueState ?? p.status) !== 'WITHDRAWN' && !claimed.has(p) && (p.id <= 0 || p.convSeq > maxSeq || (activeStream?.active && Boolean(p.clientMsgId)))) {
      nextItems = upsertOrderedMessage(nextItems, p, { explicitStatus: false }).list;
    }
  }
  for (const p of prevList) {
    if (p.senderRole !== 'assistant' || p.msgStatus !== 'streaming') continue;
    const settled = nextItems.some((m) => m.senderRole === 'assistant' && !m.isSegment && !m.isTurnTrace && m.msgKind !== 'turn_trace' && isTerminalMsgLifecycleStatus(m.msgStatus) && (p.turnUid && m.turnUid ? m.turnUid === p.turnUid : Boolean(p.turnId && m.turnId === p.turnId)));
    const idx = p.id > 0
      ? nextItems.findIndex((m) => (cleanIdentity(p.msgUid) && cleanIdentity(m.msgUid) === cleanIdentity(p.msgUid)) || (!hasConflictingPositiveIds(m.id, p.id) && (m.id === p.id || (p.convSeq > 0 && m.convSeq === p.convSeq))))
      : (activeStream?.active ? nextItems.findIndex((m) => m.senderRole === 'assistant' && m.id > 0 && m.msgStatus === 'streaming' && ((Boolean(p.msgUid) && m.msgUid === p.msgUid) || (Boolean(p.turnUid) && m.turnUid === p.turnUid) || (!p.turnUid && !m.turnUid && Boolean(p.turnId && m.turnId === p.turnId)))) : -1);
    if (idx >= 0 && !isTerminalMsgLifecycleStatus(nextItems[idx]!.msgStatus)) nextItems[idx] = mergeLiveStreamingFields(nextItems[idx]!, p);
    else if (idx < 0 && activeStream?.active && !settled && (p.id > 0 || !nextItems.some((m) => m.msgStatus === 'streaming'))) nextItems = upsertOrderedMessage(nextItems, p, { explicitStatus: false }).list;
  }
  return reconcileQueuedMsgsInList(nextItems.sort(compareOrderedChatMessages), serverQueuedIds, maxSeq);
}

export interface StreamingTargetOpts { convId: number; msgId: number; msgUid?: string; convSeq: number; turnId: number; turnUid?: string; botId: number; senderName?: string; now?: number; }
const resolveSeq = (id: number, inc: number | undefined, fb: number): number => (id > 0 && inc && inc > 0 ? inc : fb);
const buildStub = (o: Partial<StreamingTargetOpts> & { convId: number; msgStatus?: MessageLifecycleStatus }): ChatMessage => {
  const id = o.msgId && o.msgId > 0 ? o.msgId : 0;
  const ms = o.msgStatus ?? 'streaming';
  const qs: MessageQueueState = ms === 'error' ? 'FAILED' : 'SENT';
  return { id, ...(o.msgUid ? { msgUid: o.msgUid } : {}), convId: o.convId, convSeq: resolveSeq(id, o.convSeq, 0), clientMsgId: id > 0 ? undefined : makeActiveStreamPlaceholderId(o.convId), senderRole: 'assistant', ...(o.botId && o.botId > 0 ? { senderBotId: o.botId } : {}), senderName: o.senderName || 'Bot', content: '', queueState: qs, msgStatus: ms, status: qs, ...(o.turnId && o.turnId > 0 ? { turnId: o.turnId } : {}), ...(o.turnUid ? { turnUid: o.turnUid } : {}), createdAtMs: o.now ?? Date.now() };
};

function findStreamIdx(list: readonly ChatMessage[], o: { convId: number; msgId: number; turnId: number }): number {
  if (o.msgId > 0) { const i = list.findIndex((m) => m.id === o.msgId); if (i >= 0) return i; }
  else {
    let fb = -1;
    for (let i = list.length - 1; i >= 0; i -= 1) {
      const m = list[i]!;
      if (m.senderRole !== 'assistant' || m.id <= 0 || m.msgStatus !== 'streaming') continue;
      if (o.turnId > 0 && m.turnId === o.turnId) return i;
      if (fb < 0 && (!m.turnId || o.turnId <= 0)) fb = i;
    }
    if (fb >= 0) return fb;
  }
  const ph = list.findIndex((m) => m.id <= 0 && m.clientMsgId === makeActiveStreamPlaceholderId(o.convId));
  return ph >= 0 ? ph : (o.turnId > 0 ? list.findIndex((m) => m.id <= 0 && m.senderRole === 'assistant' && m.turnId === o.turnId && m.msgStatus === 'streaming') : -1);
}

export const findStreamingMessageInList = (list: readonly ChatMessage[], activeMsgId?: number, turnId?: number): ChatMessage | null =>
  (activeMsgId && activeMsgId > 0 ? list.find((m) => m.id === activeMsgId) : undefined) ??
  [...list].reverse().find((m) => m.senderRole === 'assistant' && (m.msgStatus === 'streaming' || (turnId && turnId > 0 && m.turnId === turnId))) ?? null;

export const insertOptimisticPlaceholderInList = (list: readonly ChatMessage[], o: { convId: number; botId: number; senderName?: string; now?: number }): ChatMessage[] =>
  list.some((m) => m.clientMsgId === makeActiveStreamPlaceholderId(o.convId) || (m.senderRole === 'assistant' && m.msgStatus === 'streaming' && (m.convId <= 0 || m.convId === o.convId)))
    ? [...list]
    : upsertOrderedMessage(list, buildStub(o), { explicitStatus: false }).list;

export const removeOptimisticPlaceholderInList = (list: readonly ChatMessage[], convId: number): ChatMessage[] =>
  list.filter((m) => !(m.id <= 0 && m.clientMsgId === makeActiveStreamPlaceholderId(convId)));

export function ensureStreamingMessageInList(list: readonly ChatMessage[], o: StreamingTargetOpts): ChatMessage[] {
  const idx = findStreamIdx(list, o);
  if (idx >= 0) {
    const cur = list[idx]!;
    if (isTerminalMsgLifecycleStatus(cur.msgStatus)) return [...list];
    const nextId = o.msgId > 0 ? o.msgId : cur.id;
    const next: ChatMessage = { ...cur, id: nextId, ...(o.msgUid || cur.msgUid ? { msgUid: o.msgUid || cur.msgUid } : {}), convSeq: resolveSeq(nextId, o.convSeq, cur.convSeq), clientMsgId: nextId > 0 && isActiveStreamPlaceholderId(cur.clientMsgId, o.convId) ? undefined : cur.clientMsgId, turnId: o.turnId > 0 ? o.turnId : cur.turnId, ...(o.turnUid || cur.turnUid ? { turnUid: o.turnUid || cur.turnUid } : {}), senderBotId: o.botId > 0 ? o.botId : cur.senderBotId, msgStatus: mergeMsgLifecycleStatus(cur.msgStatus, 'streaming') };
    return next.id > 0
      ? upsertMessageAbsorbingPlaceholdersInList(list.filter((_, i) => i !== idx), next, { explicitStatus: false })
      : finalizeAllStreamingRowsInList(list.map((m, i) => (i === idx ? next : m)).sort(compareOrderedChatMessages), 'done', next).list;
  }
  return upsertMessageAbsorbingPlaceholdersInList(list, buildStub(o), { explicitStatus: false });
}

function patchStreamTarget(list: readonly ChatMessage[], o: StreamingTargetOpts, fn: (c: ChatMessage) => Partial<ChatMessage>): ChatMessage[] {
  const ensured = ensureStreamingMessageInList(list, o);
  const idx = findStreamIdx(ensured, o);
  if (idx < 0 || isTerminalMsgLifecycleStatus(ensured[idx]!.msgStatus)) return ensured;
  const cur = ensured[idx]!;
  const nextId = o.msgId > 0 ? o.msgId : cur.id;
  ensured[idx] = { ...cur, id: nextId, ...(o.msgUid || cur.msgUid ? { msgUid: o.msgUid || cur.msgUid } : {}), convSeq: resolveSeq(nextId, o.convSeq, cur.convSeq), turnId: o.turnId > 0 ? o.turnId : cur.turnId, ...(o.turnUid || cur.turnUid ? { turnUid: o.turnUid || cur.turnUid } : {}), senderBotId: o.botId > 0 ? o.botId : cur.senderBotId, msgStatus: mergeMsgLifecycleStatus(cur.msgStatus, 'streaming'), ...fn(cur) };
  return ensured.sort(compareOrderedChatMessages);
}

export function applyStreamingDeltaToList(list: readonly ChatMessage[], o: StreamingTargetOpts & { events: readonly PendingStreamEvent[] }): ChatMessage[] {
  if (o.events.length === 0) return [...list];
  return patchStreamTarget(list, o, (cur) => {
    let content = cur.content;
    let thinking = cur.thinking ?? '';
    let blocks = cur.blocks ? [...cur.blocks] : [];
    for (const ev of o.events) {
      if (!ev.chunk) continue;
      if (ev.kind === 'text') content += ev.chunk;
      else thinking += ev.chunk;
      blocks = appendBlockEvent(blocks, { kind: ev.kind, chunk: ev.chunk, blockSeq: ev.blockSeq }).blocks;
    }
    return { content, ...(thinking ? { thinking } : {}), ...(blocks.length > 0 ? { blocks } : {}) };
  });
}

export function applyStreamingToolToList(list: readonly ChatMessage[], o: StreamingTargetOpts & { tool: StreamToolStepLike; blockSeq?: number }): ChatMessage[] {
  return patchStreamTarget(list, o, (cur) => {
    const prev = cur.toolSteps ?? [];
    const idx = prev.findIndex((t) => t.id === o.tool.id);
    const merged = mergeToolStepUpdate(idx >= 0 ? prev[idx] : undefined, o.tool);
    const toolSteps = idx >= 0 ? prev.map((t, i) => (i === idx ? merged : t)) : [...prev, merged];
    return { toolSteps, blocks: appendBlockEvent(cur.blocks, { kind: 'tool', tool: merged, blockSeq: o.blockSeq }).blocks };
  });
}

export function finalizeStreamingMsgInList(
  list: readonly ChatMessage[],
  o: { convId: number; msgId: number; msgUid?: string; convSeq?: number; turnId: number; turnUid?: string; botId?: number; senderName?: string; msgStatus: MessageLifecycleStatus; finishedAtMs?: number; elapsedMs?: number; isSegment?: boolean; cancelled?: boolean; abortReason?: string; errorCode?: string; errorMessage?: string },
): ChatMessage[] {
  const sweepSt: 'done' | 'cancelled' | 'error' = o.cancelled || o.msgStatus === 'aborted' || o.msgStatus === 'interrupted' ? 'cancelled' : o.msgStatus === 'error' ? 'error' : 'done';
  const idx = findStreamIdx(list, o);
  if (idx < 0) {
    if (o.msgStatus === 'error' && o.errorMessage) {
      const base = o.isSegment ? list : finalizeAllStreamingRowsInList(list, 'error').list;
      return upsertOrderedMessage(base, { ...buildStub({ ...o, msgStatus: 'error' }), ...(o.errorCode ? { errorCode: o.errorCode } : {}), errorMessage: o.errorMessage, ...(o.finishedAtMs ? { finishedAtMs: o.finishedAtMs } : {}), ...(o.elapsedMs && o.elapsedMs > 0 ? { thinkingMs: o.elapsedMs } : {}) }, { explicitStatus: true }).list;
    }
    return o.isSegment ? removeOptimisticPlaceholderInList(list, o.convId) : finalizeAllStreamingRowsInList(list, sweepSt).list;
  }
  const cur = list[idx]!;
  if (cur.id <= 0 && o.msgId <= 0 && !cur.content.trim() && !cur.thinking?.trim() && !cur.blocks?.length && !cur.toolSteps?.length && !o.errorMessage) {
    const rest = list.filter((_, i) => i !== idx);
    return o.isSegment ? rest : finalizeAllStreamingRowsInList(rest, sweepSt).list;
  }
  const nextId = o.msgId > 0 ? o.msgId : cur.id;
  const fin: ChatMessage = { ...cur, ...closeRowSteps(cur), id: nextId, ...(o.msgUid || cur.msgUid ? { msgUid: o.msgUid || cur.msgUid } : {}), convSeq: resolveSeq(nextId, o.convSeq, cur.convSeq), clientMsgId: nextId > 0 && isActiveStreamPlaceholderId(cur.clientMsgId, o.convId) ? undefined : cur.clientMsgId, turnId: o.turnId > 0 ? o.turnId : cur.turnId, ...(o.turnUid || cur.turnUid ? { turnUid: o.turnUid || cur.turnUid } : {}), msgStatus: mergeMsgLifecycleStatus(cur.msgStatus, o.msgStatus), ...(o.isSegment ? { isSegment: true } : {}), ...(o.cancelled ? { cancelled: true } : {}), ...(o.abortReason ? { abortReason: o.abortReason } : {}), ...(o.errorCode ? { errorCode: o.errorCode } : {}), ...(o.errorMessage ? { errorMessage: o.errorMessage } : {}), ...(o.msgStatus === 'error' ? { queueState: 'FAILED' as const, status: 'FAILED' as const } : {}), ...(o.finishedAtMs && o.finishedAtMs > 0 ? { finishedAtMs: o.finishedAtMs } : {}), ...(o.elapsedMs && o.elapsedMs > 0 && !cur.thinkingMs ? { thinkingMs: o.elapsedMs } : {}) };
  const next = fin.id > 0 ? upsertMessageAbsorbingPlaceholdersInList(list.filter((_, i) => i !== idx), fin, { explicitStatus: false }) : list.map((m, i) => (i === idx ? fin : m)).sort(compareOrderedChatMessages);
  const swept = o.isSegment ? next : finalizeAllStreamingRowsInList(next, sweepSt).list;
  return isAuthoritativeDoneAsst(fin) && (Boolean(fin.fedMsgIds?.length) || Boolean(fin.fedMsgRange)) ? reconcileQueuedMsgsInList(swept) : swept;
}

export function hydrateStreamingSnapshotInList(list: readonly ChatMessage[], snap: ResumeMessagePayload, senderName?: string): ChatMessage[] {
  const d = deriveFieldsFromBlocks(snap.blocks);
  const content = snap.content.length >= d.text.length ? snap.content : d.text;
  const thinking = snap.thinking.length >= d.thinking.length ? snap.thinking : d.thinking;
  const tools = snap.tools.length > 0 ? snap.tools : d.tools;
  return patchStreamTarget(list, { convId: snap.convId, msgId: snap.msgId, ...(snap.msgUid ? { msgUid: snap.msgUid } : {}), convSeq: snap.convSeq, turnId: snap.turnId, ...(snap.turnUid ? { turnUid: snap.turnUid } : {}), botId: snap.botId, senderName, now: snap.startedAtMs }, (cur) => ({
    content: content.length >= cur.content.length ? content : cur.content,
    thinking: thinking.length >= (cur.thinking?.length ?? 0) ? (thinking || undefined) : cur.thinking,
    toolSteps: tools.length > 0 ? tools : cur.toolSteps,
    blocks: snap.blocks.length >= (cur.blocks?.length ?? 0) && snap.blocks.length > 0 ? snap.blocks : cur.blocks,
    msgStatus: mergeMsgLifecycleStatus(cur.msgStatus, snap.active ? 'streaming' : 'done'),
  }));
}

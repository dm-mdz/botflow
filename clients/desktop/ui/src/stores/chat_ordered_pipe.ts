import {
  mergeMsgLifecycleStatus,
  normalizeChatMessage,
} from './chat_normalizers';
import type { ChatMessage, ChatMessageAttachment, MessageQueueState } from './chat_types';
import { draftsStore } from './drafts.svelte';
import type { TurnStreamState } from './stream_types';

export interface OrderedTimelineItem extends ChatMessage {
  key: string;
  streaming?: boolean;
  aborted?: boolean;
  cancelled?: boolean;
  errorCode?: string;
  errorMessage?: string;
  phase?: string;
  phaseLabel?: string;
  startedAt?: number;
  elapsedMs?: number;
  turnId?: number;
}

export function cleanIdentity(value: unknown): string {
  return typeof value === 'string' ? value.trim() : '';
}

type OrderedMessageSortKey = Pick<ChatMessage, 'convSeq' | 'id' | 'clientMsgId'> &
  Partial<Pick<ChatMessage, 'senderRole' | 'msgStatus' | 'queueState' | 'status'>>;

function orderedMessageBucket(m: OrderedMessageSortKey): number {
  const state = m.queueState ?? m.status;
  if (state === 'QUEUED') return 3;
  if (m.convSeq > 0) return 0;
  if (m.senderRole === 'user' && state !== 'WITHDRAWN') return 1;
  if (m.senderRole === 'assistant') {
    const cid = cleanIdentity(m.clientMsgId);
    if (m.msgStatus === 'streaming' || cid.startsWith('active-stream-') || cid === '__bf_active_stream__') return 2;
  }
  return 3;
}

// Compare the same tuple for every pair. Never use local wall time for display order.
export function compareOrderedChatMessages(a: OrderedMessageSortKey, b: OrderedMessageSortKey): number {
  const bucket = orderedMessageBucket(a) - orderedMessageBucket(b);
  if (bucket !== 0) return bucket;
  if ((a.convSeq > 0) !== (b.convSeq > 0)) return a.convSeq > 0 ? -1 : 1;
  if (a.convSeq > 0 && a.convSeq !== b.convSeq) return a.convSeq - b.convSeq;
  if ((a.id > 0) !== (b.id > 0)) return a.id > 0 ? -1 : 1;
  if (a.id > 0 && a.id !== b.id) return a.id - b.id;
  const aCid = cleanIdentity(a.clientMsgId);
  const bCid = cleanIdentity(b.clientMsgId);
  if (aCid !== bCid) return aCid < bCid ? -1 : 1;
  return a.id - b.id;
}

export function hasConflictingPositiveIds(aId: number, bId: number): boolean {
  return aId > 0 && bId > 0 && aId !== bId;
}

export function matchesMessageKey(m: ChatMessage, uid: string, cid: string): boolean {
  return (uid !== '' && cleanIdentity(m.msgUid) === uid) ||
    (cid !== '' && cleanIdentity(m.clientMsgId) === cid);
}

export function isSameOrderedMessage(a: ChatMessage, b: ChatMessage): boolean {
  if (matchesMessageKey(a, cleanIdentity(b.msgUid), cleanIdentity(b.clientMsgId))) return true;
  if (hasConflictingPositiveIds(a.id, b.id)) return false;
  return (b.id > 0 && a.id === b.id) || (b.convSeq > 0 && a.convSeq === b.convSeq);
}

// Older cores may omit the client key. Only a persisted incoming user row can
// consume one earlier local draft. This is never a transitive identity relation.
export function findMatchingOptimisticStubIndexForServerUser(
  rows: readonly ChatMessage[], server: ChatMessage, nowMs = Date.now(),
): number {
  if (server.id <= 0 || server.senderRole !== 'user' ||
      (server.queueState ?? server.status) === 'WITHDRAWN') return -1;
  const cid = cleanIdentity(server.clientMsgId);
  const text = server.content.trim();
  const attachments = server.attachments?.length ?? 0;
  const ref = server.createdAtMs > 0 ? server.createdAtMs : nowMs;
  let maxSeq = 0;
  for (let i = 0; i < rows.length; i++) {
    const m = rows[i]!;
    if (m.convId > 0 && server.convId > 0 && m.convId !== server.convId) continue;
    if (m.id > 0 && !(m.senderRole === 'assistant' && m.msgStatus === 'streaming')) {
      maxSeq = Math.max(maxSeq, m.convSeq);
    }
  }
  if (server.convSeq > 0 && server.convSeq <= maxSeq) return -1;
  let best = -1;
  for (let i = 0; i < rows.length; i++) {
    const m = rows[i]!;
    if (m.convId > 0 && server.convId > 0 && m.convId !== server.convId) continue;
    if (m.id > 0 || m.convSeq > 0 || m.senderRole !== 'user' ||
        (m.queueState ?? m.status) === 'WITHDRAWN') continue;
    const localCid = cleanIdentity(m.clientMsgId);
    if (cid && localCid && cid !== localCid) continue;
    if (m.content.trim() !== text || (!text && (!attachments || m.attachments?.length !== attachments))) continue;
    if (!(m.createdAtMs > 0) || Math.abs(ref - m.createdAtMs) > 60_000) continue;
    if (best < 0 || m.createdAtMs < rows[best]!.createdAtMs) best = i;
  }
  return best;
}

/**
 * Monotonic queue state reconciliation (BF-266 / BF-622):
 * - `WITHDRAWN` is terminal and cannot regress.
 * - `DISPATCHED` cannot regress back to `QUEUED`.
 * - An RPC ack without explicit `queue_state` cannot clobber `QUEUED` / `DISPATCHED`
 *   already received via `TOPIC_MSG`.
 */
export function reconcileMessageStatus(
  prev: ChatMessage | undefined,
  incoming: ChatMessage,
  explicitStatus = true,
): MessageQueueState {
  const prevState = prev ? (prev.queueState ?? prev.status) : undefined;
  const nextState = incoming.queueState ?? incoming.status;
  if (!prevState) return nextState;
  if (prevState === 'WITHDRAWN') return 'WITHDRAWN';
  if (nextState === 'WITHDRAWN') return 'WITHDRAWN';
  if (!explicitStatus) {
    if (incoming.fedTurnId && incoming.fedTurnId > 0) return 'DISPATCHED';
    return prevState;
  }
  if (prevState === 'DISPATCHED' && nextState === 'QUEUED') {
    return 'DISPATCHED';
  }
  return nextState;
}

function mergeOrderedMessagePair(
  prev: ChatMessage,
  msg: ChatMessage,
  explicitStatus: boolean,
): ChatMessage {
  const nextFedTurnId =
    msg.fedTurnId && msg.fedTurnId > 0 ? msg.fedTurnId : prev.fedTurnId;
  const nextTurnId = msg.turnId && msg.turnId > 0 ? msg.turnId : prev.turnId;
  const nextQueueState = reconcileMessageStatus(
    prev,
    { ...msg, fedTurnId: nextFedTurnId },
    explicitStatus,
  );
  const nextMsgStatus = mergeMsgLifecycleStatus(prev.msgStatus, msg.msgStatus);
  const bothStreaming = prev.msgStatus === 'streaming' && nextMsgStatus === 'streaming';
  return {
    ...prev,
    ...msg,
    id: msg.id > 0 ? msg.id : prev.id,
    ...(msg.msgUid || prev.msgUid ? { msgUid: msg.msgUid || prev.msgUid } : {}),
    convSeq: msg.convSeq > 0 ? msg.convSeq : prev.convSeq,
    clientMsgId: msg.clientMsgId || prev.clientMsgId,
    content: bothStreaming
      ? prev.content.length > msg.content.length
        ? prev.content
        : msg.content
      : msg.content !== ''
        ? msg.content
        : prev.content,
    senderName: msg.senderName || prev.senderName,
    replyToMsgId: msg.replyToMsgId ?? prev.replyToMsgId,
    turnId: nextTurnId,
    ...(msg.turnUid || prev.turnUid ? { turnUid: msg.turnUid || prev.turnUid } : {}),
    fedTurnId: nextFedTurnId,
    ...(msg.fedTurnUid || prev.fedTurnUid ? { fedTurnUid: msg.fedTurnUid || prev.fedTurnUid } : {}),
    fedMsgIds: msg.fedMsgIds && msg.fedMsgIds.length > 0 ? msg.fedMsgIds : prev.fedMsgIds,
    fedMsgRange: msg.fedMsgRange ?? prev.fedMsgRange,
    ...(msg.steered || prev.steered ? { steered: true } : {}),
    ...(msg.isSegment || prev.isSegment ? { isSegment: true } : {}),
    ...(msg.isTurnTrace || prev.isTurnTrace || msg.msgKind === 'turn_trace' || prev.msgKind === 'turn_trace'
      ? { isTurnTrace: true }
      : {}),
    ...(msg.traceStepCount || prev.traceStepCount
      ? { traceStepCount: msg.traceStepCount || prev.traceStepCount }
      : {}),
    ...(msg.traceThinkingMs || prev.traceThinkingMs
      ? { traceThinkingMs: msg.traceThinkingMs || prev.traceThinkingMs }
      : {}),
    thinking: bothStreaming
      ? (prev.thinking?.length ?? 0) > (msg.thinking?.length ?? 0)
        ? prev.thinking
        : msg.thinking
      : msg.thinking || prev.thinking,
    thinkingMs: msg.thinkingMs && msg.thinkingMs > 0 ? msg.thinkingMs : prev.thinkingMs,
    toolSteps: bothStreaming
      ? (prev.toolSteps?.length ?? 0) > (msg.toolSteps?.length ?? 0)
        ? prev.toolSteps
        : msg.toolSteps
      : msg.toolSteps && msg.toolSteps.length > 0
        ? msg.toolSteps
        : prev.toolSteps,
    blocks: bothStreaming
      ? (prev.blocks?.length ?? 0) > (msg.blocks?.length ?? 0)
        ? prev.blocks
        : msg.blocks
      : msg.blocks && msg.blocks.length > 0
        ? msg.blocks
        : prev.blocks,
    msgKind: msg.msgKind || prev.msgKind,
    cardMeta: msg.cardMeta ?? prev.cardMeta,
    finishedAtMs:
      msg.finishedAtMs && msg.finishedAtMs > 0 ? msg.finishedAtMs : prev.finishedAtMs,
    attachments:
      msg.attachments && msg.attachments.length > 0 ? msg.attachments : prev.attachments,
    cancelled: msg.cancelled ?? prev.cancelled,
    ...(msg.abortReason || prev.abortReason ? { abortReason: msg.abortReason || prev.abortReason } : {}),
    errorCode: msg.errorCode ?? prev.errorCode,
    errorMessage: msg.errorMessage ?? prev.errorMessage,
    ...(msg.execDeviceOffline !== undefined || prev.execDeviceOffline !== undefined
      ? { execDeviceOffline: msg.execDeviceOffline ?? prev.execDeviceOffline }
      : {}),
    ...(msg.actualDeliveryMode || prev.actualDeliveryMode
      ? { actualDeliveryMode: msg.actualDeliveryMode ?? prev.actualDeliveryMode }
      : {}),
    queueState: nextQueueState,
    msgStatus: nextMsgStatus,
    status: nextQueueState,
  };
}

export function upsertOrderedMessage(
  existingList: readonly ChatMessage[],
  msg: ChatMessage,
  opts?: { explicitStatus?: boolean },
): { list: ChatMessage[]; merged: ChatMessage } {
  const explicitStatus = opts?.explicitStatus !== false;
  const allMatches: ChatMessage[] = [];
  let rest: ChatMessage[] = [];

  for (const m of existingList) {
    if (isSameOrderedMessage(m, msg)) allMatches.push(m);
    else rest.push(m);
  }

  let merged: ChatMessage;
  if (allMatches.length > 0) {
    // BF-643 P0 (each_key_duplicate): Collect transitive matches across optimistic {id:0, clientMsgId}
    // and early TOPIC_MSG {id:N, clientMsgId:""}, fold unpersisted stubs first then server-backed items,
    // and remove all duplicate entries so no double `id:N` can ever survive.
    let cursor = 0;
    while (cursor < allMatches.length) {
      const pivot = allMatches[cursor]!;
      cursor += 1;
      const nextRest: ChatMessage[] = [];
      for (const m of rest) {
        if (isSameOrderedMessage(m, pivot)) allMatches.push(m);
        else nextRest.push(m);
      }
      rest = nextRest;
    }

  } else if (msg.id > 0) {
    const index = findMatchingOptimisticStubIndexForServerUser(rest, msg);
    if (index >= 0) allMatches.push(rest.splice(index, 1)[0]!);
  }

  if (allMatches.length > 0) {
    allMatches.sort((a, b) => {
      const aPersisted = a.id > 0 ? 1 : 0;
      const bPersisted = b.id > 0 ? 1 : 0;
      if (aPersisted !== bPersisted) return aPersisted - bPersisted;
      return compareOrderedChatMessages(a, b);
    });

    let prev = allMatches[0]!;
    for (let i = 1; i < allMatches.length; i += 1) {
      const cur = allMatches[i]!;
      prev = mergeOrderedMessagePair(prev, cur, cur.id > 0);
    }
    merged = mergeOrderedMessagePair(prev, msg, explicitStatus);
  } else {
    const queueState = msg.queueState ?? msg.status;
    const msgStatus = msg.msgStatus ?? 'done';
    merged = { ...msg, queueState, msgStatus, status: queueState };
  }

  const list = [...rest, merged];
  list.sort(compareOrderedChatMessages);
  return { list, merged };
}

/**
 * Single-source-of-truth projection of offline-queued messages from the ordered message pipe.
 */
export function projectQueuedMessages(messages: readonly ChatMessage[]): ChatMessage[] {
  return messages
    .filter((m) => (m.queueState ?? m.status) === 'QUEUED')
    .sort(compareOrderedChatMessages);
}

/**
 * Applies a C11 `msg_dispatched` batch event atomically onto the ordered message pipe,
 * transitioning all claimed queued messages to `DISPATCHED` with explicit `fedTurnId`.
 */
export function applyDispatchedBatchToPipe(
  existingList: readonly ChatMessage[],
  fedMsgIds: readonly number[],
  fedTurnId: number,
  fedTurnUid = '',
): ChatMessage[] {
  if (fedMsgIds.length === 0) return [...existingList];
  const idSet = new Set(fedMsgIds.filter((id) => Number.isFinite(id) && id > 0));
  if (idSet.size === 0) return [...existingList];
  const cleanTurnUid = fedTurnUid.trim();
  const next = existingList.map((m) => {
    if (!idSet.has(m.id) || (m.queueState ?? m.status) === 'WITHDRAWN') return m;
    return {
      ...m,
      queueState: 'DISPATCHED' as const,
      status: 'DISPATCHED' as const,
      fedTurnId: fedTurnId > 0 ? fedTurnId : m.fedTurnId,
      ...(cleanTurnUid ? { fedTurnUid: cleanTurnUid } : {}),
    };
  });
  next.sort(compareOrderedChatMessages);
  return next;
}

export function extractDispatchedBatchPayload(
  payload: Record<string, unknown>,
  rawMsg: Record<string, unknown>,
): { fedIds: number[]; fedTurnId: number; fedTurnUid: string } {
  const rawIds = payload.fed_msg_ids ?? rawMsg.fed_msg_ids;
  const fedIds = Array.isArray(rawIds)
    ? rawIds.map(Number).filter((n) => Number.isFinite(n) && n > 0)
    : [];
  const fedTurnId = Number(
    payload.fed_turn_id ?? payload.turn_id ?? rawMsg.fed_turn_id ?? rawMsg.turn_id ?? 0,
  );
  const fedTurnUid = String(
    payload.fed_turn_uid ?? payload.turn_uid ?? rawMsg.fed_turn_uid ?? rawMsg.turn_uid ?? '',
  ).trim();
  return { fedIds, fedTurnId, fedTurnUid };
}

export function applyRequeuedBatchToPipe(
  existingList: readonly ChatMessage[],
  msgIds: readonly number[],
): ChatMessage[] {
  if (msgIds.length === 0) return [...existingList];
  const idSet = new Set(msgIds.filter((id) => Number.isFinite(id) && id > 0));
  if (idSet.size === 0) return [...existingList];
  const next = existingList.map((m) => {
    if (!idSet.has(m.id) || (m.queueState ?? m.status) === 'WITHDRAWN') return m;
    return {
      ...m,
      queueState: 'QUEUED' as const,
      status: 'QUEUED' as const,
    };
  });
  next.sort(compareOrderedChatMessages);
  return next;
}

export function extractRequeuedBatchPayload(
  payload: Record<string, unknown>,
  rawMsg: Record<string, unknown>,
): number[] {
  const rawIds =
    payload.msg_ids ?? rawMsg.msg_ids ?? payload.fed_msg_ids ?? rawMsg.fed_msg_ids;
  if (Array.isArray(rawIds)) {
    return rawIds.map(Number).filter((n) => Number.isFinite(n) && n > 0);
  }
  const single = Number(payload.msg_id ?? rawMsg.msg_id ?? rawMsg.id ?? 0);
  return Number.isFinite(single) && single > 0 ? [single] : [];
}

export function resolveHistorySettlingAssistant(
  mergedList: readonly ChatMessage[],
  activeTurn: TurnStreamState | null,
): ChatMessage | undefined {
  if (!activeTurn || !activeTurn.active) return undefined;
  let lastDispatchedUserIdx = -1;
  for (let i = 0; i < mergedList.length; i += 1) {
    const m = mergedList[i]!;
    const qs = m.queueState ?? m.status;
    if (m.senderRole === 'user' && qs !== 'QUEUED' && qs !== 'WITHDRAWN') {
      lastDispatchedUserIdx = i;
    }
  }
  const activeTurnUid = (activeTurn.turnUid ?? '').trim();
  const activeMsgUid = (activeTurn.activeMsgUid ?? '').trim();
  for (let i = mergedList.length - 1; i >= 0; i -= 1) {
    const m = mergedList[i]!;
    // BF-643-N2/N4: MUST skip both segments and turn_trace BEFORE any msgUid/turnUid/id check!
    if (m.isSegment || m.isTurnTrace || m.msgKind === 'turn_trace') continue;
    if (m.senderRole !== 'assistant') continue;
    if (m.msgStatus === 'streaming') continue;
    if (m.content.trim().length === 0 && !m.errorMessage) continue;
    if (lastDispatchedUserIdx >= 0 && i < lastDispatchedUserIdx) continue;
    if (activeTurnUid) {
      if (
        (m.turnUid && m.turnUid === activeTurnUid) ||
        (activeMsgUid && m.msgUid === activeMsgUid)
      ) {
        return m;
      }
      continue;
    }
    if (
      (activeMsgUid && m.msgUid === activeMsgUid) ||
      (activeTurn.activeMsgId && activeTurn.activeMsgId > 0 && m.id === activeTurn.activeMsgId) ||
      (activeTurn.finalMsgId && activeTurn.finalMsgId > 0 && m.id === activeTurn.finalMsgId) ||
      (activeTurn.turnId > 0 && m.turnId === activeTurn.turnId)
    ) {
      return m;
    }
  }
  return undefined;
}

export function normalizeSendMessageAck(opts: {
  convId: number;
  clientMsgId: string;
  trimmed: string;
  senderType?: 'human' | 'bot';
  senderBotId?: number;
  senderName?: string;
  replyToMsgId?: number;
  attachments?: Array<Record<string, unknown>>;
  existingList: readonly ChatMessage[];
  activeStream: TurnStreamState | null;
  res: {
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
  };
}): { sent: ChatMessage; explicitStatus: boolean } {
  const respId = Number(opts.res.msg_id ?? opts.res.id ?? 0);
  const respSeq = Number(opts.res.conv_seq ?? 0);
  const respTurnId = Number(opts.res.turn_id ?? 0);
  const actualMode = String(opts.res.actual_delivery_mode ?? '').trim().toLowerCase();
  const isSteered = actualMode === 'steered';
  const uid = cleanIdentity(opts.res.msg_uid ?? opts.res.msgUid);
  const cid = cleanIdentity(opts.clientMsgId) || cleanIdentity(opts.res.client_msg_id);
  // Prefer the already synced local row over both a draft and the proxy's numeric id.
  const keyed = (m: ChatMessage) => matchesMessageKey(m, uid, cid);
  const local = opts.existingList.find((m) => m.id > 0 && keyed(m));
  const existing = local ?? opts.existingList.find(keyed) ?? opts.existingList.find(
    (m) => !hasConflictingPositiveIds(m.id, respId) &&
      ((respId > 0 && m.id === respId) || (respSeq > 0 && m.convSeq === respSeq)),
  );
  const hasExplicitStatus =
    opts.res.status !== undefined ||
    opts.res.queue_state !== undefined ||
    opts.res.exec_device_offline === true ||
    actualMode === 'withdrawn' ||
    actualMode === 'queued' ||
    actualMode === 'steered' ||
    actualMode === 'interrupted' ||
    actualMode === 'immediate';
  const inferredQueueState =
    opts.res.queue_state !== undefined
      ? opts.res.queue_state
      : actualMode === 'withdrawn'
        ? 'WITHDRAWN'
        : opts.res.exec_device_offline === true || actualMode === 'queued'
          ? 'QUEUED'
          : isSteered || actualMode === 'interrupted'
            ? 'DISPATCHED'
            : actualMode === 'immediate'
              ? respTurnId > 0
                ? 'DISPATCHED'
                : 'SENT'
              : opts.res.status !== undefined
                ? undefined
                : existing
                  ? undefined
                  : respTurnId > 0
                    ? 'DISPATCHED'
                    : undefined;
  const isBotSender = opts.senderType === 'bot' && Boolean(opts.senderBotId && opts.senderBotId > 0);
  const normalized = normalizeChatMessage(
    {
      id: local?.id ?? respId,
      ...(uid ? { msg_uid: uid } : {}),
      convId: opts.convId,
      convSeq: respSeq,
      clientMsgId: cid,
      senderRole: isBotSender ? 'assistant' : 'user',
      ...(isBotSender ? { senderBotId: opts.senderBotId } : {}),
      senderName: isBotSender ? (opts.senderName || 'Bot') : '我',
      content: opts.trimmed,
      replyToMsgId: opts.replyToMsgId,
      fedTurnId: respTurnId > 0 ? respTurnId : existing?.fedTurnId,
      attachments: opts.attachments,
      steered: isSteered || existing?.steered,
      ...(typeof opts.res.exec_device_offline === 'boolean'
        ? { exec_device_offline: opts.res.exec_device_offline }
        : {}),
      ...(actualMode ? { actual_delivery_mode: actualMode } : {}),
      status: opts.res.status,
      queue_state: inferredQueueState,
      msgStatus: 'done',
      createdAtMs: existing?.createdAtMs ?? Date.now(),
    },
    opts.convId,
    existing,
  );
  const sent: ChatMessage =
    actualMode === 'interrupted'
      ? { ...normalized, actualDeliveryMode: 'interrupted' }
      : normalized;
  return { sent, explicitStatus: hasExplicitStatus || inferredQueueState !== undefined };
}

export function restoreWithdrawnAttachmentsToDraft(
  convId: number,
  attachments: readonly ChatMessageAttachment[] | undefined,
): void {
  if (!attachments || attachments.length === 0) return;
  const existingIds = new Set(draftsStore.get(convId).attachments.map((a) => a.id));
  for (const att of attachments) {
    if (existingIds.has(att.id)) continue;
    draftsStore.addAttachment(convId, {
      id: att.id,
      name: att.name,
      mime: att.mime,
      sizeBytes: att.size,
      ...(att.path ? { localPath: att.path } : {}),
      ...(att.deliveryMode ? { deliveryMode: att.deliveryMode } : {}),
      ...(att.thumbUrl ? { thumbUrl: att.thumbUrl } : {}),
    });
  }
}

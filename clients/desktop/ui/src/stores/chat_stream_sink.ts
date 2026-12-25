import { mergeThinkingChunk } from '../lib/thinking-dedupe';
import { mergeToolStepUpdate } from '../lib/tool-step-title';
import {
  isTerminalMsgLifecycleStatus,
  mergeMsgLifecycleStatus,
} from './chat_normalizers';
import { compareOrderedChatMessages, upsertOrderedMessage } from './chat_ordered_pipe';
import {
  ACTIVE_STREAM_PLACEHOLDER_PREFIX,
  absorbUnpersistedStreamingPlaceholdersInList,
  isActiveStreamPlaceholderId,
  isUnpersistedStreamingPlaceholder,
  makeActiveStreamPlaceholderId,
  makeOptimisticStreamClientId,
  mergeHistoryWithLiveStreamingInList,
  resolvePersistedConvSeq,
  upsertMessageAbsorbingPlaceholdersInList,
} from './chat_stream_merge';
import type { ChatMessage, MessageLifecycleStatus } from './chat_types';
import type { PendingStreamEvent } from './stream_batcher';
import { appendBlockEvent, deriveFieldsFromBlocks } from './stream_blocks';
import type { StreamToolStepLike } from './stream_metrics';
import type { ResumeMessagePayload } from './stream_transitions';

export {
  ACTIVE_STREAM_PLACEHOLDER_PREFIX,
  absorbUnpersistedStreamingPlaceholdersInList,
  isUnpersistedStreamingPlaceholder,
  makeActiveStreamPlaceholderId,
  makeOptimisticStreamClientId,
  mergeHistoryWithLiveStreamingInList,
  upsertMessageAbsorbingPlaceholdersInList,
};

export interface StreamingTargetOpts {
  convId: number;
  msgId: number;
  msgUid?: string;
  convSeq: number;
  turnId: number;
  turnUid?: string;
  botId: number;
  senderName?: string;
  now?: number;
}

function findStreamingTargetIndex(
  list: readonly ChatMessage[],
  opts: { convId: number; msgId: number; turnId: number; botId?: number; allowOptimistic?: boolean },
): number {
  if (opts.msgId > 0) {
    const byId = list.findIndex((m) => m.id === opts.msgId);
    if (byId >= 0) return byId;
  } else {
    let fallbackPersisted = -1;
    for (let i = list.length - 1; i >= 0; i -= 1) {
      const m = list[i]!;
      if (m.senderRole !== 'assistant' || m.id <= 0 || m.msgStatus !== 'streaming') continue;
      if (opts.turnId > 0 && m.turnId === opts.turnId) return i;
      if (fallbackPersisted < 0 && (!m.turnId || m.turnId <= 0 || opts.turnId <= 0)) {
        fallbackPersisted = i;
      }
    }
    if (fallbackPersisted >= 0) return fallbackPersisted;
  }
  if (opts.allowOptimistic !== false) {
    const placeholderCid = makeActiveStreamPlaceholderId(opts.convId);
    const placeholderIdx = list.findIndex((m) => m.id <= 0 && m.clientMsgId === placeholderCid);
    if (placeholderIdx >= 0) return placeholderIdx;
    if (opts.turnId > 0) {
      for (let i = list.length - 1; i >= 0; i -= 1) {
        const m = list[i]!;
        if (m.id <= 0 && m.senderRole === 'assistant' && m.turnId === opts.turnId && m.msgStatus === 'streaming') {
          return i;
        }
      }
    }
  }
  return -1;
}

function commitStreamingUpdate(
  existingList: readonly ChatMessage[],
  idx: number,
  next: ChatMessage,
  convId: number,
): ChatMessage[] {
  if (next.id > 0) {
    const others = existingList.filter((_, i) => i !== idx);
    const absorbed = absorbUnpersistedStreamingPlaceholdersInList(
      others,
      { convId, msgId: next.id, turnId: next.turnId, turnUid: next.turnUid },
      next,
    );
    return upsertOrderedMessage(absorbed.list, absorbed.merged ?? next, { explicitStatus: false }).list;
  }
  const list = [...existingList];
  list[idx] = next;
  list.sort(compareOrderedChatMessages);
  return list;
}

function buildStreamingMessageStub(opts: {
  convId: number;
  msgId?: number;
  msgUid?: string;
  convSeq?: number;
  turnId?: number;
  turnUid?: string;
  botId?: number;
  senderName?: string;
  msgStatus?: MessageLifecycleStatus;
  now?: number;
}): ChatMessage {
  const id = opts.msgId && opts.msgId > 0 ? opts.msgId : 0;
  const msgStatus = opts.msgStatus ?? 'streaming';
  const failed = msgStatus === 'error';
  return {
    id,
    ...(opts.msgUid ? { msgUid: opts.msgUid } : {}),
    convId: opts.convId,
    convSeq: resolvePersistedConvSeq(id, opts.convSeq, 0),
    clientMsgId: id > 0 ? undefined : makeActiveStreamPlaceholderId(opts.convId),
    senderRole: 'assistant',
    ...(opts.botId && opts.botId > 0 ? { senderBotId: opts.botId } : {}),
    senderName: opts.senderName || 'Bot',
    content: '',
    queueState: failed ? 'FAILED' : 'SENT',
    msgStatus,
    status: failed ? 'FAILED' : 'SENT',
    ...(opts.turnId && opts.turnId > 0 ? { turnId: opts.turnId } : {}),
    ...(opts.turnUid ? { turnUid: opts.turnUid } : {}),
    createdAtMs: opts.now ?? Date.now(),
  };
}

function updateEnsuredStreamingTarget(
  existingList: readonly ChatMessage[],
  opts: StreamingTargetOpts,
  buildPatch: (cur: ChatMessage) => Partial<ChatMessage>,
): ChatMessage[] {
  const list = ensureStreamingMessageInList(existingList, opts);
  const idx = findStreamingTargetIndex(list, opts);
  if (idx < 0) return list;
  const cur = list[idx]!;
  if (isTerminalMsgLifecycleStatus(cur.msgStatus)) return list;
  const nextId = opts.msgId > 0 ? opts.msgId : cur.id;
  list[idx] = {
    ...cur,
    id: nextId,
    ...(opts.msgUid || cur.msgUid ? { msgUid: opts.msgUid || cur.msgUid } : {}),
    convSeq: resolvePersistedConvSeq(nextId, opts.convSeq, cur.convSeq),
    turnId: opts.turnId > 0 ? opts.turnId : cur.turnId,
    ...(opts.turnUid || cur.turnUid ? { turnUid: opts.turnUid || cur.turnUid } : {}),
    senderBotId: opts.botId > 0 ? opts.botId : cur.senderBotId,
    msgStatus: mergeMsgLifecycleStatus(cur.msgStatus, 'streaming'),
    ...buildPatch(cur),
  };
  list.sort(compareOrderedChatMessages);
  return list;
}

export function findStreamingMessageInList(
  list: readonly ChatMessage[],
  activeMsgId?: number,
  turnId?: number,
): ChatMessage | null {
  if (activeMsgId && activeMsgId > 0) {
    const byId = list.find((m) => m.id === activeMsgId);
    if (byId) return byId;
  }
  for (let i = list.length - 1; i >= 0; i -= 1) {
    const m = list[i]!;
    if (m.senderRole !== 'assistant') continue;
    if (m.msgStatus === 'streaming') return m;
    if (turnId && turnId > 0 && m.turnId === turnId) return m;
  }
  return null;
}

export function insertOptimisticPlaceholderInList(
  existingList: readonly ChatMessage[],
  opts: { convId: number; botId: number; senderName?: string; now?: number },
): ChatMessage[] {
  const clientMsgId = makeActiveStreamPlaceholderId(opts.convId);
  if (existingList.some((m) => m.clientMsgId === clientMsgId)) return [...existingList];
  return upsertOrderedMessage(existingList, buildStreamingMessageStub(opts), { explicitStatus: false }).list;
}

export function removeOptimisticPlaceholderInList(
  existingList: readonly ChatMessage[],
  convId: number,
  _turnId?: number,
): ChatMessage[] {
  const placeholderCid = makeActiveStreamPlaceholderId(convId);
  const filtered = existingList.filter((m) => !(m.id <= 0 && m.clientMsgId === placeholderCid));
  return filtered.length === existingList.length ? [...existingList] : filtered;
}

export function ensureStreamingMessageInList(
  existingList: readonly ChatMessage[],
  opts: StreamingTargetOpts,
): ChatMessage[] {
  const idx = findStreamingTargetIndex(existingList, opts);
  if (idx >= 0) {
    const cur = existingList[idx]!;
    if (isTerminalMsgLifecycleStatus(cur.msgStatus)) return [...existingList];
    const nextId = opts.msgId > 0 ? opts.msgId : cur.id;
    const next: ChatMessage = {
      ...cur,
      id: nextId,
      ...(opts.msgUid || cur.msgUid ? { msgUid: opts.msgUid || cur.msgUid } : {}),
      convSeq: resolvePersistedConvSeq(nextId, opts.convSeq, cur.convSeq),
      clientMsgId:
        nextId > 0 && isActiveStreamPlaceholderId(cur.clientMsgId, opts.convId)
          ? undefined
          : cur.clientMsgId,
      turnId: opts.turnId > 0 ? opts.turnId : cur.turnId,
      ...(opts.turnUid || cur.turnUid ? { turnUid: opts.turnUid || cur.turnUid } : {}),
      senderBotId: opts.botId > 0 ? opts.botId : cur.senderBotId,
      msgStatus: mergeMsgLifecycleStatus(cur.msgStatus, 'streaming'),
    };
    return commitStreamingUpdate(existingList, idx, next, opts.convId);
  }
  const created = buildStreamingMessageStub(opts);
  if (created.id > 0) {
    const absorbed = absorbUnpersistedStreamingPlaceholdersInList(
      existingList,
      { convId: opts.convId, msgId: created.id, turnId: opts.turnId },
      created,
    );
    return upsertOrderedMessage(absorbed.list, absorbed.merged ?? created, { explicitStatus: false }).list;
  }
  return upsertOrderedMessage(existingList, created, { explicitStatus: false }).list;
}

export function applyStreamingDeltaToList(
  existingList: readonly ChatMessage[],
  opts: StreamingTargetOpts & { events: readonly PendingStreamEvent[] },
): ChatMessage[] {
  if (opts.events.length === 0) return [...existingList];
  return updateEnsuredStreamingTarget(existingList, opts, (cur) => {
    let content = cur.content;
    let thinking = cur.thinking ?? '';
    let blocks = cur.blocks ? [...cur.blocks] : [];
    for (const ev of opts.events) {
      if (!ev.chunk) continue;
      if (ev.kind === 'text') content += ev.chunk;
      else thinking = mergeThinkingChunk(thinking, ev.chunk);
      blocks = appendBlockEvent(blocks, { kind: ev.kind, chunk: ev.chunk, blockSeq: ev.blockSeq }).blocks;
    }
    return {
      content,
      ...(thinking ? { thinking } : {}),
      ...(blocks.length > 0 ? { blocks } : {}),
    };
  });
}

export function applyStreamingToolToList(
  existingList: readonly ChatMessage[],
  opts: StreamingTargetOpts & { tool: StreamToolStepLike; blockSeq?: number },
): ChatMessage[] {
  return updateEnsuredStreamingTarget(existingList, opts, (cur) => {
    const prevTools = cur.toolSteps ?? [];
    const tIdx = prevTools.findIndex((t) => t.id === opts.tool.id);
    const mergedTool = mergeToolStepUpdate(tIdx >= 0 ? prevTools[tIdx] : undefined, opts.tool);
    const toolSteps =
      tIdx >= 0 ? prevTools.map((t, i) => (i === tIdx ? mergedTool : t)) : [...prevTools, mergedTool];
    const blocks = appendBlockEvent(cur.blocks, { kind: 'tool', tool: mergedTool, blockSeq: opts.blockSeq }).blocks;
    return { toolSteps, blocks };
  });
}

export function finalizeStreamingMsgInList(
  existingList: readonly ChatMessage[],
  opts: {
    convId: number;
    msgId: number;
    msgUid?: string;
    convSeq?: number;
    turnId: number;
    turnUid?: string;
    botId?: number;
    senderName?: string;
    msgStatus: MessageLifecycleStatus;
    finishedAtMs?: number;
    elapsedMs?: number;
    isSegment?: boolean;
    cancelled?: boolean;
    abortReason?: string;
    errorCode?: string;
    errorMessage?: string;
  },
): ChatMessage[] {
  const idx = findStreamingTargetIndex(existingList, opts);
  if (idx < 0) {
    if (opts.msgStatus === 'error' && opts.errorMessage) {
      const errMsg: ChatMessage = {
        ...buildStreamingMessageStub({ ...opts, msgStatus: 'error' }),
        ...(opts.errorCode ? { errorCode: opts.errorCode } : {}),
        errorMessage: opts.errorMessage,
        ...(opts.finishedAtMs ? { finishedAtMs: opts.finishedAtMs } : {}),
        ...(opts.elapsedMs && opts.elapsedMs > 0 ? { thinkingMs: opts.elapsedMs } : {}),
      };
      return upsertOrderedMessage(existingList, errMsg, { explicitStatus: true }).list;
    }
    return removeOptimisticPlaceholderInList(existingList, opts.convId, opts.turnId);
  }
  const cur = existingList[idx]!;
  const hasVisibleBody =
    cur.content.trim().length > 0 ||
    Boolean(cur.thinking?.trim()) ||
    Boolean(cur.blocks && cur.blocks.length > 0) ||
    Boolean(opts.errorMessage);
  if (cur.id <= 0 && opts.msgId <= 0 && !hasVisibleBody) {
    const list = [...existingList];
    list.splice(idx, 1);
    return list;
  }
  const nextId = opts.msgId > 0 ? opts.msgId : cur.id;
  const finalized: ChatMessage = {
    ...cur,
    id: nextId,
    ...(opts.msgUid || cur.msgUid ? { msgUid: opts.msgUid || cur.msgUid } : {}),
    convSeq: resolvePersistedConvSeq(nextId, opts.convSeq, cur.convSeq),
    clientMsgId:
      nextId > 0 && isActiveStreamPlaceholderId(cur.clientMsgId, opts.convId) ? undefined : cur.clientMsgId,
    turnId: opts.turnId > 0 ? opts.turnId : cur.turnId,
    ...(opts.turnUid || cur.turnUid ? { turnUid: opts.turnUid || cur.turnUid } : {}),
    msgStatus: mergeMsgLifecycleStatus(cur.msgStatus, opts.msgStatus),
    ...(opts.isSegment ? { isSegment: true } : {}),
    ...(opts.cancelled ? { cancelled: true } : {}),
    ...(opts.abortReason ? { abortReason: opts.abortReason } : {}),
    ...(opts.errorCode ? { errorCode: opts.errorCode } : {}),
    ...(opts.errorMessage ? { errorMessage: opts.errorMessage } : {}),
    ...(opts.msgStatus === 'error' ? { queueState: 'FAILED' as const, status: 'FAILED' as const } : {}),
    ...(opts.finishedAtMs && opts.finishedAtMs > 0 ? { finishedAtMs: opts.finishedAtMs } : {}),
    ...(opts.elapsedMs && opts.elapsedMs > 0 && !cur.thinkingMs ? { thinkingMs: opts.elapsedMs } : {}),
  };
  return commitStreamingUpdate(existingList, idx, finalized, opts.convId);
}

export function hydrateStreamingSnapshotInList(
  existingList: readonly ChatMessage[],
  snap: ResumeMessagePayload,
  senderName?: string,
): ChatMessage[] {
  const derived = deriveFieldsFromBlocks(snap.blocks);
  const content = snap.content.length >= derived.text.length ? snap.content : derived.text;
  const thinking = snap.thinking.length >= derived.thinking.length ? snap.thinking : derived.thinking;
  const tools = snap.tools.length > 0 ? snap.tools : derived.tools;
  return updateEnsuredStreamingTarget(
    existingList,
    {
      convId: snap.convId,
      msgId: snap.msgId,
      ...(snap.msgUid ? { msgUid: snap.msgUid } : {}),
      convSeq: snap.convSeq,
      turnId: snap.turnId,
      ...(snap.turnUid ? { turnUid: snap.turnUid } : {}),
      botId: snap.botId,
      senderName,
      now: snap.startedAtMs,
    },
    (cur) => ({
      content: content.length >= cur.content.length ? content : cur.content,
      thinking: thinking.length >= (cur.thinking?.length ?? 0) ? (thinking || undefined) : cur.thinking,
      toolSteps: tools.length > 0 ? tools : cur.toolSteps,
      blocks:
        snap.blocks.length >= (cur.blocks?.length ?? 0) && snap.blocks.length > 0 ? snap.blocks : cur.blocks,
      msgStatus: mergeMsgLifecycleStatus(cur.msgStatus, snap.active ? 'streaming' : 'done'),
    }),
  );
}

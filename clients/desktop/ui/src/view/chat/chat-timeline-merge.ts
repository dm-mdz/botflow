import { rpcClient } from '../../rpc/client';
import { chatStore, type ChatMessage } from '../../stores/chat.svelte';
import { compareOrderedChatMessages } from '../../stores/chat_ordered_pipe';
import { streamStore, type TurnStreamState } from '../../stores/stream.svelte';
import type { MsgAttachmentView } from './composer-attachments';
import { normalizeRawToolSteps, type TurnToolStep } from './turn-process-model';

export interface ChatTimelineMsg extends ChatMessage {
  key: string;
  msgUid?: string;
  turnUid?: string;
  abortReason?: string;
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
  attachments?: MsgAttachmentView[];
  normalizedTools?: TurnToolStep[];
}

const settledTimelineCache = new WeakMap<ChatMessage, ChatTimelineMsg>();

function extractAbortReason(m: ChatMessage): string | undefined {
  const ext = m as ChatMessage & {
    abortReason?: string;
    abort_reason?: string;
    cardJson?: unknown;
    card_json?: unknown;
  };
  const direct = ext.abortReason ?? ext.abort_reason;
  if (typeof direct === 'string' && direct.trim()) return direct.trim();
  const rawCard = ext.cardJson ?? ext.card_json;
  if (rawCard && typeof rawCard === 'object') {
    const ar = (rawCard as Record<string, unknown>).abort_reason;
    if (typeof ar === 'string' && ar.trim()) return ar.trim();
  } else if (typeof rawCard === 'string' && rawCard.includes('abort_reason')) {
    try {
      const parsed = JSON.parse(rawCard) as Record<string, unknown>;
      if (typeof parsed?.abort_reason === 'string' && parsed.abort_reason.trim()) {
        return parsed.abort_reason.trim();
      }
    } catch {
      // ignore malformed card_json
    }
  }
  return undefined;
}

export function comparePersistedMsgs(a: ChatMessage, b: ChatMessage): number {
  return compareOrderedChatMessages(a, b);
}

/**
 * BF-623 (S-1) & BF-641 (P0-J1): Single-source timeline projection with O(1) WeakMap cache
 * for settled historical messages (preserves === reference identity across 60Hz stream chunks).
 */
export function toTimelineMsg(
  m: ChatMessage,
  activeStream?: TurnStreamState | null,
): ChatTimelineMsg {
  const key = m.id > 0 ? `msg:${m.id}` : `opt:${m.clientMsgId || `${m.convId}:${m.convSeq}`}`;
  const isStreaming = m.msgStatus === 'streaming';
  const hasBoundActiveMsgId = Boolean(activeStream?.activeMsgId && activeStream.activeMsgId > 0);
  const botCompatible =
    !activeStream?.botId ||
    activeStream.botId <= 0 ||
    !m.senderBotId ||
    m.senderBotId === activeStream.botId;
  const matchesLiveStream = Boolean(
    activeStream &&
      (hasBoundActiveMsgId
        ? m.id === activeStream.activeMsgId
        : isStreaming &&
          m.senderRole === 'assistant' &&
          (activeStream.turnId > 0
            ? !m.turnId || m.turnId <= 0 || m.turnId === activeStream.turnId
            : botCompatible)),
  );
  if (!isStreaming && !matchesLiveStream) {
    const cached = settledTimelineCache.get(m);
    if (cached) return cached;
  }
  const ext = m as ChatMessage & { msgUid?: string; turnUid?: string };
  const abortReason = extractAbortReason(m);
  const phase =
    isStreaming && matchesLiveStream
      ? activeStream!.phase || (m.content.trim().length > 0 ? 'streaming' : m.thinking ? 'thinking' : 'connecting')
      : isStreaming
        ? m.content.trim().length > 0
          ? 'streaming'
          : m.thinking
            ? 'thinking'
            : 'connecting'
        : '';
  const errorMessage =
    m.errorMessage ||
    (matchesLiveStream && (m.msgStatus === 'error' || activeStream?.errorMessage)
      ? activeStream?.errorMessage
      : undefined);
  const errorCode =
    m.errorCode ||
    (matchesLiveStream && (m.msgStatus === 'error' || activeStream?.errorCode)
      ? activeStream?.errorCode
      : undefined);
  const aborted =
    m.msgStatus === 'aborted' ||
    m.msgStatus === 'interrupted' ||
    m.msgStatus === 'error' ||
    (m.queueState ?? m.status) === 'FAILED' ||
    Boolean(m.cancelled);

  const out: ChatTimelineMsg = {
    ...m,
    key,
    ...(ext.msgUid ? { msgUid: ext.msgUid } : {}),
    ...(ext.turnUid ? { turnUid: ext.turnUid } : {}),
    ...(abortReason ? { abortReason } : {}),
    streaming: isStreaming,
    aborted,
    cancelled: Boolean(m.cancelled),
    ...(errorCode ? { errorCode } : {}),
    ...(errorMessage ? { errorMessage } : {}),
    ...(isStreaming && phase ? { phase } : {}),
    ...(isStreaming && matchesLiveStream && activeStream?.phaseLabel ? { phaseLabel: activeStream.phaseLabel } : {}),
    ...(matchesLiveStream && activeStream?.startedAtMs ? { startedAt: activeStream.startedAtMs } : {}),
    ...(m.thinkingMs && m.thinkingMs > 0
      ? { elapsedMs: m.thinkingMs }
      : matchesLiveStream && activeStream?.elapsedMs && activeStream.elapsedMs > 0
        ? { elapsedMs: activeStream.elapsedMs }
        : {}),
    normalizedTools: normalizeRawToolSteps(m.toolSteps),
  };
  if (!isStreaming && !matchesLiveStream) {
    settledTimelineCache.set(m, out);
  }
  return out;
}

function isEmptyCompletedSegment(m: ChatMessage): boolean {
  if (m.isSegment !== true || m.msgStatus === 'streaming' || m.isTurnTrace || m.msgKind === 'turn_trace') {
    return false;
  }
  if (m.content.trim().length > 0) return false;
  if (m.thinking?.trim()) return false;
  if (m.toolSteps && m.toolSteps.length > 0) return false;
  if (m.blocks && m.blocks.length > 0) return false;
  if (m.errorMessage?.trim()) return false;
  return true;
}

function isSteeredOrFedUserAnchor(
  u: ChatTimelineMsg,
  activeStream: TurnStreamState,
): boolean {
  if (u.senderRole !== 'user') return false;
  const qState = u.queueState ?? u.status;
  if (qState === 'QUEUED' || qState === 'WITHDRAWN') return false;
  if (u.steered === true) return true;
  if (u.id <= 0 && u.convSeq <= 0) return true;
  if (qState === 'DISPATCHED') {
    const streamTurnId = activeStream.turnId;
    const streamTurnUid = (activeStream.turnUid ?? '').trim();
    const fedTurnUid = ((u as ChatTimelineMsg & { fedTurnUid?: string }).fedTurnUid ?? '').trim();
    if (streamTurnId > 0 && u.fedTurnId === streamTurnId) return true;
    if (Boolean(streamTurnUid) && fedTurnUid === streamTurnUid) return true;
  }
  return false;
}

function reanchorActiveStreamingRows(
  rows: ChatTimelineMsg[],
  activeStream?: TurnStreamState | null,
): ChatTimelineMsg[] {
  if (!activeStream?.active) return rows;
  let anchorIdx = -1;
  for (let i = 0; i < rows.length; i += 1) {
    if (isSteeredOrFedUserAnchor(rows[i]!, activeStream)) {
      anchorIdx = i;
    }
  }
  if (anchorIdx < 0) return rows;
  const anchorUser = rows[anchorIdx]!;
  const moving: ChatTimelineMsg[] = [];
  const kept: ChatTimelineMsg[] = [];
  for (const r of rows) {
    if (
      r.senderRole === 'assistant' &&
      r.msgStatus === 'streaming' &&
      compareOrderedChatMessages(r, anchorUser) < 0
    ) {
      moving.push(r);
    } else {
      kept.push(r);
    }
  }
  if (moving.length === 0) return rows;
  const keptAnchorIdx = kept.indexOf(anchorUser);
  if (keptAnchorIdx < 0) return rows;
  // Insert immediately after anchorUser and strictly BEFORE any subsequent QUEUED user messages.
  let insertAt = keptAnchorIdx + 1;
  while (insertAt < kept.length) {
    const next = kept[insertAt]!;
    const qState = next.queueState ?? next.status;
    if (next.senderRole === 'user' && qState === 'QUEUED' && !next.steered) break;
    if (next.senderRole !== 'user') break;
    insertAt += 1;
  }
  kept.splice(insertAt, 0, ...moving);
  return kept;
}

export function buildConvTimeline(
  persisted: readonly ChatMessage[],
  activeStream?: TurnStreamState | null,
): ChatTimelineMsg[] {
  const activeItems = persisted.filter((m) => {
    const qs = m.queueState ?? m.status;
    return qs !== 'WITHDRAWN' && qs !== 'QUEUED' && !isEmptyCompletedSegment(m);
  });
  const realAssistantTurnIds = new Set<number>();
  let hasRealStreamingAssistant = false;
  let hasBoundStreamMsg = false;
  for (const m of activeItems) {
    if (m.senderRole === 'assistant' && m.id > 0) {
      if (m.turnId && m.turnId > 0) realAssistantTurnIds.add(m.turnId);
      if (m.msgStatus === 'streaming') hasRealStreamingAssistant = true;
      if (activeStream?.activeMsgId && activeStream.activeMsgId > 0 && m.id === activeStream.activeMsgId) {
        hasBoundStreamMsg = true;
      }
    }
  }
  const deduped = activeItems.filter((m) => {
    if (m.senderRole !== 'assistant' || m.id > 0) return true;
    if (m.turnId && m.turnId > 0 && realAssistantTurnIds.has(m.turnId)) return false;
    if (m.msgStatus === 'streaming' && (hasRealStreamingAssistant || hasBoundStreamMsg)) return false;
    return true;
  });
  let rows = deduped
    .sort(compareOrderedChatMessages)
    .map((m) => toTimelineMsg(m, activeStream));
  rows = reanchorActiveStreamingRows(rows, activeStream);
  if (
    activeStream &&
    activeStream.active &&
    !rows.some((r) => r.streaming)
  ) {
    const lastRow = rows.length > 0 ? rows[rows.length - 1]! : null;
    const lastSeq = lastRow ? lastRow.convSeq : 0;
    const lastRowTs = lastRow ? lastRow.createdAtMs : 0;
    const synth: ChatTimelineMsg = {
      key: `opt:${activeStream.convId}`,
      id: 0,
      convId: activeStream.convId,
      convSeq: lastSeq + 1,
      senderRole: 'assistant',
      senderBotId: activeStream.botId || undefined,
      senderName: 'Bot',
      content: '',
      status: 'SENT',
      queueState: 'SENT',
      msgStatus: 'streaming',
      streaming: true,
      phase: activeStream.phase || 'sending',
      phaseLabel: activeStream.phaseLabel,
      startedAt: activeStream.startedAtMs,
      createdAtMs:
        activeStream.startedAtMs ||
        activeStream.lastHeartbeatMs ||
        (lastRowTs > 0 ? lastRowTs + 1 : 0),
      normalizedTools: [],
    };
    const firstQueuedIdx = rows.findIndex(
      (r) => r.senderRole === 'user' && (r.queueState ?? r.status) === 'QUEUED' && !r.steered,
    );
    if (firstQueuedIdx >= 0) rows.splice(firstQueuedIdx, 0, synth);
    else rows.push(synth);
  }
  return rows;
}

export async function cancelActiveTurn(convId: number, botId: number): Promise<void> {
  streamStore.markCancelling(convId);
  await chatStore.stopActiveTurn(convId, botId);
}

function isDmBusyError(err: unknown): boolean {
  if (!err || typeof err !== 'object') return false;
  const rec = err as { code?: unknown; errorName?: unknown; message?: unknown };
  if (rec.code === -15 || rec.errorName === 'DM_BUSY') return true;
  return typeof rec.message === 'string' && /DM_BUSY/i.test(rec.message);
}

export async function continueConvMessage(
  convId: number,
  botId: number | undefined,
  opts?: { convUid?: string; botUid?: string; targetTurnUid?: string },
): Promise<void> {
  if (!botId || botId <= 0) {
    throw new Error('无法续跑：缺少目标 Bot 标识');
  }
  const params: Record<string, unknown> = {
    conv_id: convId,
    bot_id: botId,
  };
  if (opts?.convUid?.trim()) params.conv_uid = opts.convUid.trim();
  if (opts?.botUid?.trim()) params.bot_uid = opts.botUid.trim();
  if (opts?.targetTurnUid?.trim()) params.target_turn_uid = opts.targetTurnUid.trim();
  try {
    await rpcClient.call('chat.msg.continue', params);
  } catch (err) {
    if (isDmBusyError(err)) return;
    throw err;
  }
}

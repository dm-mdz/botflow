import { continueChatMessageRpc, isDmBusyRpcError } from '../../bindings/actions/chat_rpc_actions';
import { chatStore, compareOrderedChatMessages, isNonOfflineDirectInterruptOrSteer, type ChatMessage } from '../../bindings/chat.svelte';
import { presenceStore } from '../../bindings/presence.svelte';
import { streamStore, type TurnStreamState } from '../../bindings/stream.svelte';
import { workspaceStore } from '../../bindings/workspace.svelte';
import { t } from '../../lib/i18n/index.svelte';
import type { MsgAttachmentView } from './composer_attachments';
import { normalizeRawToolSteps, type TurnToolStep } from './turn_process_model';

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
  const ext = m as ChatMessage & { abortReason?: string; abort_reason?: string; cardJson?: unknown; card_json?: unknown };
  const direct = ext.abortReason ?? ext.abort_reason;
  if (typeof direct === 'string' && direct.trim()) return direct.trim();
  const rawCard = ext.cardJson ?? ext.card_json;
  if (rawCard && typeof rawCard === 'object') {
    const ar = (rawCard as Record<string, unknown>).abort_reason;
    return typeof ar === 'string' && ar.trim() ? ar.trim() : undefined;
  }
  if (typeof rawCard === 'string' && rawCard.includes('abort_reason')) {
    try {
      const ar = (JSON.parse(rawCard) as Record<string, unknown>)?.abort_reason;
      return typeof ar === 'string' && ar.trim() ? ar.trim() : undefined;
    } catch {
      return undefined;
    }
  }
  return undefined;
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

  const normalizedQueueState =
    (m.queueState ?? m.status) === 'QUEUED' && isNonOfflineDirectInterruptOrSteer(m)
      ? ('DISPATCHED' as const)
      : undefined;

  const out: ChatTimelineMsg = {
    ...m,
    ...(normalizedQueueState ? { queueState: normalizedQueueState, status: normalizedQueueState } : {}),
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
  if (m.isSegment !== true || m.msgStatus === 'streaming' || m.isTurnTrace || m.msgKind === 'turn_trace') return false;
  return !m.content.trim() && !m.thinking?.trim() && !(m.toolSteps?.length) && !(m.blocks?.length) && !m.errorMessage?.trim();
}

function isSteeredOrFedUserAnchor(
  u: ChatTimelineMsg,
  activeStream: TurnStreamState,
): boolean {
  if (u.senderRole !== 'user') return false;
  const isDirect = isNonOfflineDirectInterruptOrSteer(u);
  const qState = u.queueState ?? u.status;
  if (qState === 'WITHDRAWN' || (qState === 'QUEUED' && !isDirect)) return false;
  if (u.steered === true || isDirect) return true;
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
  const isExplicitSteerOrFed =
    anchorUser.steered === true ||
    isNonOfflineDirectInterruptOrSteer(anchorUser) ||
    (anchorUser.id > 0 && anchorUser.convSeq > 0);
  const moving: ChatTimelineMsg[] = [];
  const kept: ChatTimelineMsg[] = [];
  for (const r of rows) {
    const isMidStreamFollowUp =
      !isExplicitSteerOrFed &&
      anchorUser.createdAtMs > 0 &&
      r.createdAtMs > 0 &&
      anchorUser.createdAtMs > r.createdAtMs;
    if (
      r.senderRole === 'assistant' &&
      r.msgStatus === 'streaming' &&
      !isMidStreamFollowUp &&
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
    if (next.senderRole === 'user' && qState === 'QUEUED' && !isNonOfflineDirectInterruptOrSteer(next)) break;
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
    const isHiddenQueued = qs === 'QUEUED' && !isNonOfflineDirectInterruptOrSteer(m);
    return qs !== 'WITHDRAWN' && !isHiddenQueued && !isEmptyCompletedSegment(m);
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
      (r) =>
        r.senderRole === 'user' &&
        (r.queueState ?? r.status) === 'QUEUED' &&
        !isNonOfflineDirectInterruptOrSteer(r),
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

export type ContinueConvOutcome = 'continued' | 'resumed_live' | 'busy';

export interface ContinueConvResult {
  outcome: ContinueConvOutcome;
  feedback?: string;
}

export async function continueConvMessage(
  convId: number,
  botId: number | undefined,
  opts?: { convUid?: string; botUid?: string; targetTurnUid?: string },
): Promise<ContinueConvResult> {
  if (!botId || botId <= 0) throw new Error(t('无法续跑：缺少目标 Bot 标识'));
  const convUid = opts?.convUid?.trim() || chatStore.getConversation(convId)?.convUid;
  const botUid = opts?.botUid?.trim() || workspaceStore.getBot(botId)?.botUid;
  try {
    await continueChatMessageRpc({ convId, botId, convUid, botUid, targetTurnUid: opts?.targetTurnUid });
    return { outcome: 'continued' };
  } catch (err) {
    if (!isDmBusyRpcError(err)) throw err;
    presenceStore.clearLocalClearedOnReconnect();
    await Promise.allSettled([
      streamStore.resumeActiveStreams(convId, { bypassCooldown: true }),
      chatStore.loadHistory(convId),
      workspaceStore.loadSnapshot(),
    ]);
    if (streamStore.getHot(convId)?.active === true || streamStore.get(convId)?.active === true) {
      return { outcome: 'resumed_live' };
    }
    return { outcome: 'busy', feedback: t('Bot 当前仍在处理中，已同步最新状态，请稍后再试') };
  }
}

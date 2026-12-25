import { dedupeThinkingText } from '../lib/thinking-dedupe';
import {
  hasMessagePayloadBody,
  isSegmentAssistantPush,
  normalizeMessageAttachments,
  parseCardMetaFromJson,
  parseFedMsgIds,
  parseFedMsgRange,
  parseMessageSegmentFlag,
  parseMessageSteeredFlag,
  parseTurnTraceMeta,
} from './chat_message_meta';
import {
  DEFAULT_SLASH_COMMANDS,
  type ChatFedMsgRange,
  type ChatMessage,
  type ChatMessageAttachment,
  type ChatMessageCardMeta,
  type ChatPerspective,
  type ConvMemberInfo,
  type ConversationItem,
  type MessageDeliveryMode,
  type MessageLifecycleStatus,
  type MessageQueueState,
  type SlashCommandItem,
} from './chat_types';
import { normalizeTimelineBlocks } from './stream_blocks';

export { DEFAULT_SLASH_COMMANDS, hasMessagePayloadBody, isSegmentAssistantPush };
export type {
  ChatFedMsgRange,
  ChatMessage,
  ChatMessageAttachment,
  ChatMessageCardMeta,
  ChatPerspective,
  ConvMemberInfo,
  ConversationItem,
  MessageDeliveryMode,
  MessageLifecycleStatus,
  MessageQueueState,
  SlashCommandItem,
};

function parsePositiveNumber(raw: unknown): number | undefined {
  if (raw === undefined || raw === null || raw === '') return undefined;
  const n = Number(raw);
  return Number.isFinite(n) && n >= 0 ? n : undefined;
}

function normalizeConvMembers(raw: unknown): ConvMemberInfo[] | undefined {
  if (!Array.isArray(raw) || raw.length === 0) return undefined;
  const out: ConvMemberInfo[] = [];
  for (const item of raw) {
    if (!item || typeof item !== 'object') continue;
    const rec = item as Record<string, unknown>;
    const botId = Number(rec.botId ?? rec.bot_id ?? rec.id ?? 0);
    if (!Number.isFinite(botId) || botId <= 0) continue;
    const name = String(rec.name ?? '').trim();
    const roleName = String(rec.roleName ?? rec.role_name ?? '').trim();
    const projId = Number(rec.projId ?? rec.proj_id ?? 0);
    const projName = String(rec.projName ?? rec.proj_name ?? '').trim();
    const crossProject = Boolean(rec.crossProject ?? rec.cross_project);
    out.push({
      botId,
      name,
      ...(roleName ? { roleName } : {}),
      projId: Number.isFinite(projId) && projId > 0 ? projId : 0,
      ...(projName ? { projName } : {}),
      ...(crossProject ? { crossProject: true } : {}),
    });
  }
  return out.length > 0 ? out : undefined;
}

export function mergeConversationItems(
  prev: ConversationItem | undefined,
  next: ConversationItem,
): ConversationItem {
  if (!prev) return next;
  const memberBotIds = next.memberBotIds.length > 0 ? next.memberBotIds : prev.memberBotIds;
  const members =
    next.members && next.members.length > 0
      ? next.members
      : prev.members && prev.members.length > 0
        ? prev.members
        : undefined;
  const lastSeq = Math.max(prev.lastSeq ?? 0, next.lastSeq ?? 0);
  const lastMsgMs = Math.max(prev.lastMsgMs ?? 0, next.lastMsgMs ?? 0);
  const crossProject = Boolean(next.crossProject || prev.crossProject);
  return {
    ...prev,
    ...next,
    ...(next.convUid || prev.convUid ? { convUid: next.convUid ?? prev.convUid } : {}),
    memberBotIds,
    ...(members ? { members } : {}),
    ...(crossProject ? { crossProject: true } : {}),
    ...(lastSeq > 0 ? { lastSeq } : next.lastSeq === 0 && prev.lastSeq === undefined ? { lastSeq: 0 } : {}),
    ...(lastMsgMs > 0 ? { lastMsgMs } : next.lastMsgMs === 0 && prev.lastMsgMs === undefined ? { lastMsgMs: 0 } : {}),
  };
}

export function normalizeConv(raw: Record<string, unknown>, fallbackProjId = 0): ConversationItem {
  const kind = String(raw.kind ?? '');
  const rawMemberIds = raw.memberBotIds ?? raw.member_bot_ids ?? raw.bots;
  const members = normalizeConvMembers(raw.members);
  const parsedIds = Array.isArray(rawMemberIds)
    ? rawMemberIds.map(Number).filter((n) => Number.isFinite(n) && n > 0)
    : [];
  const memberBotIds =
    parsedIds.length > 0
      ? parsedIds
      : members
        ? members.map((m) => m.botId)
        : [];
  const projId = Number(raw.projId ?? raw.proj_id ?? fallbackProjId ?? 0);
  const rawUid = raw.conv_uid ?? raw.convUid;
  const convUid = typeof rawUid === 'string' && rawUid.trim() ? rawUid.trim() : undefined;
  const unreadCount = parsePositiveNumber(raw.unreadCount ?? raw.unread_count);
  const lastSeq = parsePositiveNumber(raw.lastSeq ?? raw.last_seq);
  const lastMsgMs = parsePositiveNumber(raw.lastMsgMs ?? raw.last_msg_ms);
  const crossProject = Boolean(raw.crossProject ?? raw.cross_project);
  return {
    id: Number(raw.id ?? raw.conv_id ?? 0),
    ...(convUid ? { convUid } : {}),
    projId,
    title: String(raw.title ?? ''),
    ...(kind ? { kind } : {}),
    isGroup: Boolean(raw.isGroup ?? raw.is_group ?? (kind === 'named_group' || kind === 'group')),
    dissolved: Boolean(raw.dissolved),
    pinned: Boolean(raw.pinned),
    ...(unreadCount !== undefined ? { unreadCount } : {}),
    ...(crossProject ? { crossProject: true } : {}),
    ...(lastSeq !== undefined ? { lastSeq } : {}),
    ...(lastMsgMs !== undefined ? { lastMsgMs } : {}),
    memberBotIds,
    ...(members ? { members } : {}),
  };
}

export function mapSlashLayer(raw: unknown): SlashCommandItem['layer'] {
  if (raw === 'system' || raw === 'skill' || raw === 'harness') return raw;
  const n = Number(raw);
  if (n === 1) return 'system';
  if (n === 2) return 'harness';
  if (n === 3) return 'skill';
  return 'system';
}

function tryParseQueueState(val: unknown): MessageQueueState | null {
  if (typeof val === 'string') {
    const up = val.trim().toUpperCase();
    if (
      up === 'SENT' ||
      up === 'QUEUED' ||
      up === 'DISPATCHED' ||
      up === 'FAILED' ||
      up === 'WITHDRAWN'
    ) {
      return up;
    }
    return null;
  }
  if (typeof val === 'number' && Number.isFinite(val)) {
    if (val === 1) return 'QUEUED';
    if (val === 2) return 'DISPATCHED';
    if (val === 3) return 'WITHDRAWN';
    return 'SENT';
  }
  return null;
}

export function normalizeQueueState(
  rawQueueState: unknown,
  rawStatusFallback?: unknown,
): MessageQueueState {
  const fromQ = tryParseQueueState(rawQueueState);
  if (fromQ) return fromQ;
  const fromStatus = tryParseQueueState(rawStatusFallback);
  if (fromStatus) return fromStatus;
  return 'SENT';
}

function tryParseLifecycleStatus(val: unknown): MessageLifecycleStatus | null {
  if (typeof val !== 'string') return null;
  const low = val.trim().toLowerCase();
  if (
    low === 'streaming' ||
    low === 'done' ||
    low === 'aborted' ||
    low === 'interrupted' ||
    low === 'error'
  ) {
    return low;
  }
  if (low === 'cancelled' || low === 'canceled') return 'aborted';
  return null;
}

export function normalizeMsgLifecycleStatus(
  rawStatus: unknown,
  fallback: MessageLifecycleStatus = 'done',
): MessageLifecycleStatus {
  return tryParseLifecycleStatus(rawStatus) ?? fallback;
}

export function isTerminalMsgLifecycleStatus(
  status: MessageLifecycleStatus | undefined,
): boolean {
  return (
    status === 'done' ||
    status === 'aborted' ||
    status === 'interrupted' ||
    status === 'error'
  );
}

/**
 * BF-623 (P2-3): Monotonic lifecycle merge guard — once a message reaches a terminal
 * lifecycle state (`done | aborted | interrupted | error`), late/out-of-order `streaming`
 * frames can NEVER regress it back to `'streaming'`.
 */
export function mergeMsgLifecycleStatus(
  existing?: MessageLifecycleStatus,
  incoming?: MessageLifecycleStatus,
): MessageLifecycleStatus {
  if (!incoming) return existing ?? 'done';
  if (existing && isTerminalMsgLifecycleStatus(existing) && incoming === 'streaming') {
    return existing;
  }
  return incoming;
}

function normalizeSenderRole(
  rawRole: unknown,
  rawSenderType: unknown,
): ChatMessage['senderRole'] {
  if (rawRole === 'user' || rawRole === 'assistant' || rawRole === 'system') {
    return rawRole;
  }
  const st = String(rawSenderType ?? '').trim().toLowerCase();
  if (st === 'human' || st === 'user') return 'user';
  if (st === 'system') return 'system';
  return 'assistant';
}

function normalizeActualDeliveryMode(raw: unknown): ChatMessage['actualDeliveryMode'] {
  if (typeof raw !== 'string') return undefined;
  const s = raw.trim().toLowerCase();
  return s === 'immediate' || s === 'steered' || s === 'queued' || s === 'withdrawn' ? s : undefined;
}

export function normalizeChatMessage(
  raw: Record<string, unknown>,
  fallbackConvId = 0,
  existing?: ChatMessage,
): ChatMessage {
  const id = Number(raw.id ?? raw.msg_id ?? existing?.id ?? 0);
  const convId = Number(raw.convId ?? raw.conv_id ?? existing?.convId ?? fallbackConvId ?? 0);
  const convSeq = Number(raw.convSeq ?? raw.conv_seq ?? existing?.convSeq ?? 0);
  const hasRoleHint = raw.senderRole !== undefined || raw.sender_type !== undefined;
  const senderRole = hasRoleHint
    ? normalizeSenderRole(raw.senderRole, raw.sender_type)
    : (existing?.senderRole ?? 'assistant');

  const rawBotId = raw.senderBotId ?? raw.sender_bot_id ?? raw.bot_id ?? raw.botId;
  const senderBotId =
    rawBotId != null && Number(rawBotId) > 0 ? Number(rawBotId) : existing?.senderBotId;

  const defaultName =
    senderRole === 'user' ? '我' : senderRole === 'system' ? '系统' : 'Bot';
  const rawName = raw.senderName ?? raw.sender_name;
  const senderName =
    typeof rawName === 'string' && rawName.trim()
      ? rawName
      : (existing?.senderName ?? defaultName);

  const rawContent = raw.content ?? raw.body_text ?? raw.text ?? raw.snippet;
  const content =
    rawContent !== undefined ? String(rawContent ?? '') : (existing?.content ?? '');

  const rawClientId = raw.clientMsgId ?? raw.client_msg_id;
  const clientMsgId =
    typeof rawClientId === 'string' && rawClientId
      ? rawClientId
      : existing?.clientMsgId;

  const rawMsgUid = raw.msgUid ?? raw.msg_uid;
  const msgUid =
    typeof rawMsgUid === 'string' && rawMsgUid.trim()
      ? rawMsgUid.trim()
      : existing?.msgUid;

  const rawReply = raw.replyToMsgId ?? raw.reply_to_msg_id;
  const replyToMsgId =
    rawReply != null && Number(rawReply) > 0 ? Number(rawReply) : existing?.replyToMsgId;

  const rawTurnId = raw.turnId ?? raw.turn_id;
  const turnId =
    rawTurnId != null && Number(rawTurnId) > 0 ? Number(rawTurnId) : existing?.turnId;

  const rawTurnUid = raw.turnUid ?? raw.turn_uid;
  const turnUid =
    typeof rawTurnUid === 'string' && rawTurnUid.trim()
      ? rawTurnUid.trim()
      : existing?.turnUid;

  const rawFedTurnId = raw.fedTurnId ?? raw.fed_turn_id;
  const fedTurnId =
    rawFedTurnId != null && Number(rawFedTurnId) > 0
      ? Number(rawFedTurnId)
      : existing?.fedTurnId;

  const rawFedTurnUid = raw.fedTurnUid ?? raw.fed_turn_uid;
  const fedTurnUid =
    typeof rawFedTurnUid === 'string' && rawFedTurnUid.trim()
      ? rawFedTurnUid.trim()
      : existing?.fedTurnUid;

  const rawCardJson = raw.card_json ?? raw.cardJson;
  const fedMsgIds =
    parseFedMsgIds(raw.fedMsgIds ?? raw.fed_msg_ids, rawCardJson) ?? existing?.fedMsgIds;

  const fedMsgRange =
    parseFedMsgRange(raw.fedMsgRange ?? raw.fed_msg_range, rawCardJson) ??
    existing?.fedMsgRange;

  const rawActualDeliveryMode = normalizeActualDeliveryMode(
    raw.actual_delivery_mode ?? raw.actualDeliveryMode,
  );
  const actualDeliveryMode = rawActualDeliveryMode ?? existing?.actualDeliveryMode;
  const rawExecOffline = raw.exec_device_offline ?? raw.execDeviceOffline;
  const execDeviceOffline =
    typeof rawExecOffline === 'boolean' ? rawExecOffline : existing?.execDeviceOffline;

  const steered =
    parseMessageSteeredFlag(raw.steered, rawCardJson) ||
    rawActualDeliveryMode === 'steered' ||
    existing?.steered === true;

  const isSegment =
    parseMessageSegmentFlag(
      raw.isSegment ?? raw.is_segment ?? raw.segment,
      rawCardJson,
    ) || existing?.isSegment === true;

  const rawQueueHint = raw.queue_state ?? raw.queueState;
  const queueHintFromStatus = tryParseQueueState(raw.status);
  const fallbackRawQueue: MessageQueueState | null =
    rawActualDeliveryMode === 'withdrawn'
      ? 'WITHDRAWN'
      : rawActualDeliveryMode === 'queued' || rawExecOffline === true
        ? 'QUEUED'
        : rawActualDeliveryMode === 'steered'
          ? 'DISPATCHED'
          : null;
  const queueState: MessageQueueState =
    rawQueueHint !== undefined || queueHintFromStatus !== null
      ? normalizeQueueState(rawQueueHint, raw.status)
      : (fallbackRawQueue ?? existing?.queueState ?? existing?.status ?? 'SENT');

  const rawMsgStatusVal = raw.msgStatus ?? raw.msg_status ?? raw.status;
  const parsedLifecycle = tryParseLifecycleStatus(rawMsgStatusVal);
  const msgStatus = mergeMsgLifecycleStatus(existing?.msgStatus, parsedLifecycle ?? undefined);

  const rawCreated = raw.createdAtMs ?? raw.created_ms ?? raw.created_at_ms;
  const createdAtMs =
    rawCreated != null && Number(rawCreated) > 0
      ? Number(rawCreated)
      : (existing?.createdAtMs ?? Date.now());

  const attachments =
    normalizeMessageAttachments(raw.attachments, raw.attachments_json) ?? existing?.attachments;

  const rawThinking = raw.thinking ?? raw.thinking_text;
  const thinking =
    typeof rawThinking === 'string' && rawThinking.length > 0
      ? dedupeThinkingText(rawThinking)
      : existing?.thinking;

  const rawThinkingMs = raw.thinking_ms ?? raw.thinkingMs ?? raw.elapsed_ms ?? raw.elapsedMs;
  const parsedThinkingMs = rawThinkingMs != null ? Number(rawThinkingMs) : NaN;
  const thinkingMs =
    Number.isFinite(parsedThinkingMs) && parsedThinkingMs > 0
      ? parsedThinkingMs
      : existing?.thinkingMs;

  const rawMsgKind = raw.msgKind ?? raw.msg_kind;
  const msgKind =
    typeof rawMsgKind === 'string' && rawMsgKind.trim()
      ? rawMsgKind.trim()
      : existing?.msgKind;
  const traceMeta = parseTurnTraceMeta(msgKind, rawCardJson);
  const isTurnTrace =
    traceMeta.isTurnTrace || raw.isTurnTrace === true || existing?.isTurnTrace === true;
  const traceStepCount =
    traceMeta.traceStepCount ??
    (typeof raw.traceStepCount === 'number' && raw.traceStepCount > 0 ? raw.traceStepCount : existing?.traceStepCount);
  const traceThinkingMs =
    traceMeta.traceThinkingMs ??
    (typeof raw.traceThinkingMs === 'number' && raw.traceThinkingMs > 0
      ? raw.traceThinkingMs
      : existing?.traceThinkingMs ?? thinkingMs);

  const parsedBlocks = normalizeTimelineBlocks(raw.blocks ?? raw.blocks_json ?? raw.blocksJson);
  const blocks = parsedBlocks.length > 0 ? parsedBlocks : existing?.blocks;

  const rawFinished = raw.finishedAtMs ?? raw.finished_at_ms;
  const parsedFinished = rawFinished != null ? Number(rawFinished) : NaN;
  const finishedAtMs =
    Number.isFinite(parsedFinished) && parsedFinished > 0
      ? parsedFinished
      : existing?.finishedAtMs;

  const cardMeta =
    ((raw.cardMeta ?? raw.card_meta) as ChatMessageCardMeta | undefined) ??
    parseCardMetaFromJson(raw.card_json ?? raw.cardJson, msgKind) ??
    existing?.cardMeta;

  const cancelled =
    raw.cancelled === true ||
    raw.canceled === true ||
    String(raw.status ?? '').trim().toLowerCase() === 'cancelled' ||
    String(raw.status ?? '').trim().toLowerCase() === 'canceled' ||
    existing?.cancelled === true;

  const rawAbortTop = raw.abortReason ?? raw.abort_reason;
  let cardAbortReason: string | undefined;
  if (typeof rawCardJson === 'object' && rawCardJson !== null) {
    const ar = (rawCardJson as Record<string, unknown>).abort_reason;
    if (typeof ar === 'string' && ar.trim()) cardAbortReason = ar.trim();
  } else if (typeof rawCardJson === 'string' && rawCardJson.includes('abort_reason')) {
    try {
      const parsedCard = JSON.parse(rawCardJson) as Record<string, unknown>;
      if (typeof parsedCard?.abort_reason === 'string' && parsedCard.abort_reason.trim()) {
        cardAbortReason = parsedCard.abort_reason.trim();
      }
    } catch {
      // ignore malformed card_json
    }
  }
  const abortReason =
    typeof rawAbortTop === 'string' && rawAbortTop.trim()
      ? rawAbortTop.trim()
      : (cardAbortReason ?? existing?.abortReason);

  const rawErrorCode = raw.errorCode ?? raw.error_code;
  const errorCode =
    typeof rawErrorCode === 'string' && rawErrorCode.trim()
      ? rawErrorCode.trim()
      : existing?.errorCode;

  const rawErrorMessage = raw.errorMessage ?? raw.error_message;
  const errorMessage =
    typeof rawErrorMessage === 'string' && rawErrorMessage.trim()
      ? rawErrorMessage.trim()
      : existing?.errorMessage;

  return {
    id,
    ...(msgUid ? { msgUid } : {}),
    convId,
    convSeq,
    clientMsgId,
    ...(msgKind ? { msgKind } : {}),
    senderRole,
    senderBotId,
    senderName,
    content,
    thinking,
    ...(thinkingMs ? { thinkingMs } : {}),
    toolSteps: Array.isArray(raw.toolSteps)
      ? (raw.toolSteps as ChatMessage['toolSteps'])
      : existing?.toolSteps,
    ...(blocks && blocks.length > 0 ? { blocks } : {}),
    ...(attachments && attachments.length > 0 ? { attachments } : {}),
    cardMeta,
    replyToMsgId,
    ...(turnId ? { turnId } : {}),
    ...(turnUid ? { turnUid } : {}),
    ...(fedTurnId ? { fedTurnId } : {}),
    ...(fedTurnUid ? { fedTurnUid } : {}),
    ...(fedMsgIds && fedMsgIds.length > 0 ? { fedMsgIds } : {}),
    ...(fedMsgRange ? { fedMsgRange } : {}),
    ...(steered ? { steered: true } : {}),
    ...(isSegment ? { isSegment: true } : {}),
    ...(isTurnTrace ? { isTurnTrace: true } : {}),
    ...(traceStepCount && traceStepCount > 0 ? { traceStepCount } : {}),
    ...(isTurnTrace && traceThinkingMs && traceThinkingMs > 0 ? { traceThinkingMs } : {}),
    queueState,
    ...(execDeviceOffline !== undefined ? { execDeviceOffline } : {}),
    ...(actualDeliveryMode ? { actualDeliveryMode } : {}),
    msgStatus,
    status: queueState,
    ...(cancelled ? { cancelled: true } : {}),
    ...(abortReason ? { abortReason } : {}),
    ...(errorCode ? { errorCode } : {}),
    ...(errorMessage ? { errorMessage } : {}),
    createdAtMs,
    ...(finishedAtMs ? { finishedAtMs } : {}),
    compactionSummary:
      typeof (raw.compactionSummary ?? raw.compaction_summary) === 'string'
        ? String(raw.compactionSummary ?? raw.compaction_summary)
        : existing?.compactionSummary,
    vendorNotice:
      typeof (raw.vendorNotice ?? raw.vendor_notice) === 'string'
        ? String(raw.vendorNotice ?? raw.vendor_notice)
        : existing?.vendorNotice,
  };
}

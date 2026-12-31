import {
  extractCardAbortReason, isTerminalMsgLifecycleStatus, mapSlashLayer, mergeMsgLifecycleStatus,
  normalizeActualDeliveryMode, normalizeMsgLifecycleStatus, normalizeNoticeKind, normalizeQueueState,
  normalizeSenderRole, normalizeStepKind, parsePositiveNumber, tryParseLifecycleStatus, tryParseQueueState,
} from '@botflow/core/state/chat';
import {
  hasMessagePayloadBody, isSegmentAssistantPush, normalizeMessageAttachments, parseCardMetaFromJson,
  parseFedMsgIds, parseFedMsgRange, parseMessageSegmentFlag, parseMessageSteeredFlag, parseTurnTraceMeta,
} from './chat_message_meta';
import {
  DEFAULT_SLASH_COMMANDS, type ChatFedMsgRange, type ChatMessage, type ChatMessageAttachment,
  type ChatMessageCardMeta, type ChatNoticeKind, type ChatPerspective, type ChatStepKind,
  type ChatTimelineBlock, type ConvMemberInfo, type ConversationItem, type MessageDeliveryMode,
  type MessageLifecycleStatus, type MessageQueueState, type SlashCommandItem,
} from './chat_types';
import { normalizeTimelineBlocks } from './stream_blocks';

export {
  DEFAULT_SLASH_COMMANDS, hasMessagePayloadBody, isSegmentAssistantPush, isTerminalMsgLifecycleStatus,
  mapSlashLayer, mergeMsgLifecycleStatus, normalizeMsgLifecycleStatus, normalizeNoticeKind, normalizeQueueState, normalizeStepKind,
};
export type {
  ChatFedMsgRange, ChatMessage, ChatMessageAttachment, ChatMessageCardMeta, ChatNoticeKind, ChatPerspective, ChatStepKind,
  ChatTimelineBlock, ConvMemberInfo, ConversationItem, MessageDeliveryMode, MessageLifecycleStatus, MessageQueueState, SlashCommandItem,
};

const str = (a: unknown, b?: unknown, fb?: string): string | undefined => (typeof (a ?? b) === 'string' && String(a ?? b).trim() ? String(a ?? b).trim() : fb);
const pos = (a: unknown, b?: unknown, fb?: number): number | undefined => (Number.isFinite(Number(a ?? b)) && Number(a ?? b) > 0 ? Number(a ?? b) : fb);
const bool = (a: unknown, b?: unknown, fb?: boolean): boolean | undefined => (typeof (a ?? b) === 'boolean' ? Boolean(a ?? b) : fb);
const objOr = (v: unknown, fb?: Record<string, unknown>): Record<string, unknown> | undefined => (v && typeof v === 'object' && !Array.isArray(v) ? (v as Record<string, unknown>) : fb);
const keep = <T extends object>(entries: Partial<T>): Partial<T> =>
  Object.fromEntries(Object.entries(entries).filter(([, v]) => v !== undefined)) as Partial<T>;

export function mergeConversationItems(prev: ConversationItem | undefined, next: ConversationItem): ConversationItem {
  if (!prev) return next;
  const members = next.members?.length ? next.members : prev.members;
  const lastSeq = Math.max(prev.lastSeq ?? 0, next.lastSeq ?? 0);
  const lastMsgMs = Math.max(prev.lastMsgMs ?? 0, next.lastMsgMs ?? 0);
  return {
    ...prev, ...next,
    memberBotIds: next.memberBotIds.length ? next.memberBotIds : prev.memberBotIds,
    ...keep<ConversationItem>({
      convUid: next.convUid ?? prev.convUid,
      members: members?.length ? members : undefined,
      crossProject: next.crossProject || prev.crossProject ? true : undefined,
      lastSeq: lastSeq > 0 ? lastSeq : next.lastSeq === 0 && prev.lastSeq === undefined ? 0 : undefined,
      lastMsgMs: lastMsgMs > 0 ? lastMsgMs : next.lastMsgMs === 0 && prev.lastMsgMs === undefined ? 0 : undefined,
    }),
  };
}

export function normalizeConv(raw: Record<string, unknown>, fallbackProjId = 0): ConversationItem {
  const kind = String(raw.kind ?? '');
  const members: ConvMemberInfo[] | undefined = Array.isArray(raw.members) && raw.members.length
    ? raw.members.flatMap((it) => {
      const r = objOr(it);
      const botId = r ? pos(r.bot_id, r.botId ?? r.id) : undefined;
      return r && botId
        ? [{ botId, name: String(r.name ?? '').trim(), projId: pos(r.proj_id, r.projId) ?? 0, ...keep<ConvMemberInfo>({ roleName: str(r.role_name, r.roleName), projName: str(r.proj_name, r.projName), crossProject: r.cross_project ?? r.crossProject ? true : undefined }) }]
        : [];
    })
    : undefined;
  const rawIds = raw.member_bot_ids ?? raw.memberBotIds ?? raw.bots;
  const ids = Array.isArray(rawIds) ? rawIds.map(Number).filter((n) => Number.isFinite(n) && n > 0) : [];
  return {
    id: Number(raw.id ?? raw.conv_id ?? 0), projId: Number(raw.proj_id ?? raw.projId ?? fallbackProjId ?? 0), title: String(raw.title ?? ''),
    isGroup: Boolean(raw.is_group ?? raw.isGroup ?? (kind === 'named_group' || kind === 'group')), dissolved: Boolean(raw.dissolved), pinned: Boolean(raw.pinned),
    memberBotIds: ids.length ? ids : (members?.length ? members.map((m) => m.botId) : []),
    ...keep<ConversationItem>({
      convUid: str(raw.conv_uid, raw.convUid), kind: kind || undefined, unreadCount: parsePositiveNumber(raw.unread_count ?? raw.unreadCount),
      lastSeq: parsePositiveNumber(raw.last_seq ?? raw.lastSeq), lastMsgMs: parsePositiveNumber(raw.last_msg_ms ?? raw.lastMsgMs),
      members: members?.length ? members : undefined, crossProject: raw.cross_project ?? raw.crossProject ? true : undefined,
    }),
  };
}

function normalizeChatBlocksWithStepKind(rawBlocks: unknown): ChatTimelineBlock[] {
  let src: unknown[] | null = Array.isArray(rawBlocks) ? rawBlocks : null;
  if (!src && typeof rawBlocks === 'string' && rawBlocks.trim().startsWith('[')) {
    try {
      const parsed = JSON.parse(rawBlocks);
      if (Array.isArray(parsed)) src = parsed;
    } catch { src = null; }
  }
  if (!src?.length) return [];
  const adapted = src.map((it) => {
    const r = objOr(it);
    return r ? { ...r, ...(r.seq === undefined && r.block_idx !== undefined ? { seq: r.block_idx } : {}), ...(r.name === undefined && r.tool_name !== undefined ? { name: r.tool_name } : {}) } : it;
  });
  return normalizeTimelineBlocks(adapted).map((blk, i) => {
    const sk = normalizeStepKind(objOr(src![i])?.step_kind ?? objOr(src![i])?.stepKind);
    return sk ? { ...blk, stepKind: sk, step_kind: sk } : blk;
  });
}

function enrichAuthAttachments(raw: Record<string, unknown>, existing?: ChatMessageAttachment[]): ChatMessageAttachment[] | undefined {
  const base = normalizeMessageAttachments(raw.attachments, raw.attachments_json);
  if (!base?.length) return existing;
  const src = Array.isArray(raw.attachments) ? raw.attachments : null;
  return !src?.length ? base : base.map((att, i) => {
    const r = objOr(src[i]);
    return !r ? att : ({ ...att, ...keep({ previewUrl: str(r.preview_url, r.previewUrl, att.previewUrl), thumbUrl: str(r.thumb_url, r.thumbUrl, att.thumbUrl), is_local: typeof r.is_local === 'boolean' ? r.is_local : undefined, can_inline_preview: typeof r.can_inline_preview === 'boolean' ? r.can_inline_preview : undefined, source_device_id: str(r.source_device_id), file_ext: str(r.file_ext) }) } as ChatMessageAttachment);
  });
}

export function normalizeChatMessage(raw: Record<string, unknown>, fallbackConvId = 0, existing?: ChatMessage): ChatMessage {
  const senderRole = raw.senderRole !== undefined || raw.sender_type !== undefined ? normalizeSenderRole(raw.senderRole, raw.sender_type) : (existing?.senderRole ?? 'assistant');
  const cardJson = raw.card_json ?? raw.cardJson;
  const mode = normalizeActualDeliveryMode(raw.actual_delivery_mode ?? raw.actualDeliveryMode);
  const execDeviceOffline = bool(raw.exec_device_offline, raw.execDeviceOffline, existing?.execDeviceOffline);
  const rawQ = raw.queue_state ?? raw.queueState;
  const fbQ: MessageQueueState | null = mode === 'withdrawn' ? 'WITHDRAWN' : mode === 'queued' || execDeviceOffline === true ? 'QUEUED' : mode === 'steered' || mode === 'interrupted' ? 'DISPATCHED' : null;
  const queueState: MessageQueueState = tryParseQueueState(raw.effective_queue_state ?? raw.effectiveQueueState) ?? (rawQ !== undefined || tryParseQueueState(raw.status) !== null ? normalizeQueueState(rawQ, raw.status) : (fbQ ?? existing?.queueState ?? existing?.status ?? 'SENT'));
  const msgKind = str(raw.msg_kind, raw.msgKind, existing?.msgKind);
  const trace = parseTurnTraceMeta(msgKind, cardJson);
  const rawThink = raw.thinking_text ?? raw.thinking;
  const thinkingMs = pos(raw.thinking_ms ?? raw.thinkingMs, raw.elapsed_ms ?? raw.elapsedMs, existing?.thinkingMs);
  const blocks = normalizeChatBlocksWithStepKind(raw.blocks ?? raw.blocks_json ?? raw.blocksJson);
  const mergedBlocks = blocks.length ? blocks : existing?.blocks;
  const attachments = enrichAuthAttachments(raw, existing?.attachments);
  const isTurnTrace = trace.isTurnTrace || raw.isTurnTrace === true || existing?.isTurnTrace === true;
  const lowSt = String(raw.status ?? '').trim().toLowerCase();
  const rawContent = raw.content ?? raw.body_text ?? raw.text ?? raw.snippet;
  return {
    id: Number(raw.id ?? raw.msg_id ?? existing?.id ?? 0), convId: Number(raw.conv_id ?? raw.convId ?? existing?.convId ?? fallbackConvId ?? 0),
    convSeq: Number(raw.conv_seq ?? raw.convSeq ?? existing?.convSeq ?? 0), clientMsgId: str(raw.client_msg_id, raw.clientMsgId, existing?.clientMsgId),
    senderRole, senderBotId: pos(raw.sender_bot_id ?? raw.senderBotId, raw.bot_id ?? raw.botId, existing?.senderBotId),
    senderName: str(raw.sender_name, raw.senderName, existing?.senderName ?? (senderRole === 'user' ? '我' : senderRole === 'system' ? '系统' : 'Bot'))!,
    content: rawContent !== undefined ? String(rawContent ?? '') : (existing?.content ?? ''),
    thinking: typeof rawThink === 'string' && rawThink.length > 0 ? rawThink : existing?.thinking,
    toolSteps: Array.isArray(raw.toolSteps) ? (raw.toolSteps as ChatMessage['toolSteps']) : existing?.toolSteps,
    cardMeta: ((raw.card_meta ?? raw.cardMeta) as ChatMessageCardMeta | undefined) ?? parseCardMetaFromJson(cardJson, msgKind) ?? existing?.cardMeta,
    replyToMsgId: pos(raw.reply_to_msg_id, raw.replyToMsgId, existing?.replyToMsgId),
    queueState, msgStatus: mergeMsgLifecycleStatus(existing?.msgStatus, tryParseLifecycleStatus(raw.msg_status ?? raw.msgStatus ?? raw.status) ?? undefined), status: queueState,
    createdAtMs: pos(raw.created_ms ?? raw.createdAtMs, raw.created_at_ms, existing?.createdAtMs) ?? Date.now(),
    compactionSummary: typeof (raw.compaction_summary ?? raw.compactionSummary) === 'string' ? String(raw.compaction_summary ?? raw.compactionSummary) : existing?.compactionSummary,
    vendorNotice: typeof (raw.vendor_notice ?? raw.vendorNotice) === 'string' ? String(raw.vendor_notice ?? raw.vendorNotice) : existing?.vendorNotice,
    ...keep<ChatMessage>({
      msgUid: str(raw.msg_uid, raw.msgUid, existing?.msgUid), msgKind, noticeKind: normalizeNoticeKind(raw.notice_kind ?? raw.noticeKind) ?? existing?.noticeKind,
      isCritical: bool(raw.is_critical, raw.isCritical, existing?.isCritical), collapsedSummary: str(raw.collapsed_summary, raw.collapsedSummary, existing?.collapsedSummary),
      batchReview: objOr(raw.batch_review ?? raw.batchReview, existing?.batchReview), thinkingMs,
      blocks: mergedBlocks?.length ? mergedBlocks : undefined, attachments: attachments?.length ? attachments : undefined,
      isTurnTrace: isTurnTrace || undefined, traceStepCount: trace.traceStepCount ?? pos(raw.traceStepCount, undefined, existing?.traceStepCount),
      traceThinkingMs: isTurnTrace ? (trace.traceThinkingMs ?? pos(raw.traceThinkingMs, undefined, existing?.traceThinkingMs ?? thinkingMs)) : undefined,
      finishedAtMs: pos(raw.finished_at_ms, raw.finishedAtMs, existing?.finishedAtMs), turnId: pos(raw.turn_id, raw.turnId, existing?.turnId),
      turnUid: str(raw.turn_uid, raw.turnUid, existing?.turnUid), fedTurnId: pos(raw.fed_turn_id, raw.fedTurnId, existing?.fedTurnId),
      fedTurnUid: str(raw.fed_turn_uid, raw.fedTurnUid, existing?.fedTurnUid), fedMsgIds: parseFedMsgIds(raw.fed_msg_ids ?? raw.fedMsgIds, cardJson) ?? existing?.fedMsgIds,
      fedMsgRange: parseFedMsgRange(raw.fed_msg_range ?? raw.fedMsgRange, cardJson) ?? existing?.fedMsgRange,
      steered: parseMessageSteeredFlag(raw.steered, cardJson) || mode === 'steered' || existing?.steered || undefined,
      isSegment: parseMessageSegmentFlag(raw.is_segment ?? raw.isSegment ?? raw.segment, cardJson) || existing?.isSegment || undefined,
      canWithdraw: bool(raw.can_withdraw, raw.canWithdraw, existing?.canWithdraw), canPromote: bool(raw.can_promote, raw.canPromote, existing?.canPromote),
      canContinue: bool(raw.can_continue, raw.canContinue, existing?.canContinue), execDeviceOffline, actualDeliveryMode: mode ?? existing?.actualDeliveryMode,
      cancelled: raw.cancelled === true || raw.canceled === true || lowSt === 'cancelled' || lowSt === 'canceled' || existing?.cancelled || undefined,
      abortReason: str(raw.abort_reason, raw.abortReason) ?? extractCardAbortReason(cardJson) ?? existing?.abortReason,
      errorCode: str(raw.error_code, raw.errorCode, existing?.errorCode), errorMessage: str(raw.error_message, raw.errorMessage, existing?.errorMessage),
    }),
  };
}

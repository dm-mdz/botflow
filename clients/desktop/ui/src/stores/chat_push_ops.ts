import {
  findExistingMessageForPush,
  isStaleAssistantForOptimistic,
} from './chat_conv_ops';
import {
  hasMessagePayloadBody,
  isSegmentAssistantPush,
  normalizeChatMessage,
  normalizeMsgLifecycleStatus,
  type ChatMessage,
} from './chat_normalizers';
import {
  extractDispatchedBatchPayload,
  extractRequeuedBatchPayload,
} from './chat_ordered_pipe';
import { presenceStore } from './presence.svelte';
import { streamStore } from './stream.svelte';

function extractCardReason(raw: unknown): string {
  if (!raw) return '';
  if (typeof raw === 'string') {
    const trimmed = raw.trim();
    if (!trimmed.startsWith('{')) return '';
    try {
      const parsed = JSON.parse(trimmed) as { reason?: unknown };
      return typeof parsed?.reason === 'string' ? parsed.reason.trim() : '';
    } catch {
      return '';
    }
  }
  if (typeof raw === 'object' && !Array.isArray(raw)) {
    const r = (raw as { reason?: unknown }).reason;
    return typeof r === 'string' ? r.trim() : '';
  }
  return '';
}

function isBootResumeBreakerMessage(
  rawMsg: Record<string, unknown>,
  payload: Record<string, unknown>,
): boolean {
  const sources = [
    rawMsg.card_json,
    rawMsg.cardJson,
    rawMsg.card,
    payload.card_json,
    payload.cardJson,
    payload.card,
  ];
  return sources.some((src) => extractCardReason(src) === 'boot_resume_breaker');
}

function settleBootResumeBreaker(
  convId: number,
  host: ChatMessagePushHost,
  envelope?: { convSeq?: number; msgId?: number },
): void {
  const hot = streamStore.getHot(convId);
  const envSeq = envelope?.convSeq ?? 0;
  const envMsgId = envelope?.msgId ?? 0;
  const isOlderThanActive =
    Boolean(hot?.active) &&
    ((envSeq > 0 && Boolean(hot?.activeConvSeq) && envSeq < hot!.activeConvSeq!) ||
      (envMsgId > 0 && Boolean(hot?.activeMsgId) && envMsgId < hot!.activeMsgId!));
  if (isOlderThanActive) return;

  const hadActive = Boolean(hot?.active);
  if (hadActive) {
    streamStore.finishConv(convId, {
      ...(hot?.activeMsgId && hot.activeMsgId > 0 ? { finalMsgId: hot.activeMsgId } : {}),
      ...(hot?.turnId && hot.turnId > 0 ? { turnId: hot.turnId } : {}),
      ...(hot?.turnUid ? { turnUid: hot.turnUid } : {}),
      msgStatus: 'interrupted',
    });
  }
  const msgs = host.getMessages(convId);
  let botId = hot?.botId ?? 0;
  if (!botId) {
    for (let i = msgs.length - 1; i >= 0; i -= 1) {
      const m = msgs[i]!;
      if (m.senderRole === 'assistant' && m.senderBotId && m.senderBotId > 0) {
        botId = m.senderBotId;
        break;
      }
    }
  }
  if (botId > 0) {
    presenceStore.clearLocalBusy(botId, convId);
  }
  const hasLocalStreaming = msgs.some(
    (m) => m.senderRole === 'assistant' && m.msgStatus === 'streaming',
  );
  if (hadActive || hasLocalStreaming) {
    host.reloadHistory(convId);
  }
}

export interface ChatMessagePushHost {
  scheduleSyncReload(reloadHistory: boolean): void;
  ingestSlashCommandsPush(payload: Record<string, unknown>): boolean;
  getMessages(convId: number): ChatMessage[];
  removeMessage(convId: number, msgId: number): void;
  removeOptimisticPlaceholder(convId: number): void;
  upsertMessage(msg: ChatMessage, opts?: { explicitStatus?: boolean }): void;
  applyDispatchedBatch(
    convId: number,
    fedIds: readonly number[],
    fedTurnId: number,
    fedTurnUid?: string,
  ): void;
  applyRequeuedBatch?(convId: number, msgIds: readonly number[]): void;
  hasPendingSend(convId: number): boolean;
  isVisibleConv?: (convId: number) => boolean;
  reloadHistory(convId: number): void;
}

export function dispatchChatMessagePush(
  payload: Record<string, unknown>,
  host: ChatMessagePushHost,
): void {
  if (payload.event === 'sync' || payload.action === 'sync') {
    host.scheduleSyncReload(true);
    return;
  }
  if (host.ingestSlashCommandsPush(payload)) return;
  const rawMsg = (payload.message ?? payload.msg ?? payload) as Record<string, unknown>;
  const convId = Number(rawMsg.convId ?? rawMsg.conv_id ?? 0);
  const msgId = Number(rawMsg.id ?? rawMsg.msg_id ?? 0);
  const convSeq = Number(rawMsg.convSeq ?? rawMsg.conv_seq ?? 0);
  const event = String(payload.event ?? rawMsg.event ?? payload.kind ?? rawMsg.kind ?? '');
  if (!convId) return;

  if (event === 'msg_deleted') {
    if (msgId > 0) {
      host.removeMessage(convId, msgId);
      streamStore.unbindDeletedMsg(convId, msgId);
    }
    return;
  }

  const existing = findExistingMessageForPush(host.getMessages(convId), rawMsg, msgId, convSeq);

  if (event === 'msg_dispatched') {
    const { fedIds, fedTurnId, fedTurnUid } = extractDispatchedBatchPayload(payload, rawMsg);
    if (fedIds.length > 0) host.applyDispatchedBatch(convId, fedIds, fedTurnId, fedTurnUid);
    return;
  }
  if (event === 'msg_requeued') {
    const msgIds = extractRequeuedBatchPayload(payload, rawMsg);
    if (msgIds.length > 0) host.applyRequeuedBatch?.(convId, msgIds);
    return;
  }
  if (event === 'msg_withdrawn') {
    if (existing) {
      host.upsertMessage({ ...existing, queueState: 'WITHDRAWN', status: 'WITHDRAWN' }, { explicitStatus: true });
    }
    return;
  }
  if (event === 'msg_updated') {
    const nextBody = rawMsg.body_text ?? rawMsg.bodyText ?? rawMsg.content ?? rawMsg.text;
    const settled = existing
      ? normalizeChatMessage(
          { ...rawMsg, ...(typeof nextBody === 'string' ? { content: nextBody } : {}) },
          convId,
          existing,
        )
      : hasMessagePayloadBody(rawMsg)
        ? normalizeChatMessage(rawMsg, convId)
        : null;
    if (settled) {
      host.upsertMessage(settled, { explicitStatus: existing ? rawMsg.queue_state !== undefined : false });
      if (
        settled.senderRole === 'assistant' &&
        settled.msgStatus !== 'streaming' &&
        !settled.isSegment &&
        !settled.isTurnTrace &&
        settled.msgKind !== 'turn_trace' &&
        !isSegmentAssistantPush(payload, rawMsg)
      ) {
        streamStore.finishConv(convId, {
          finalMsgId: settled.id > 0 ? settled.id : undefined,
          turnId: settled.turnId,
          turnUid: settled.turnUid,
          msgStatus: settled.msgStatus,
        });
      }
    }
    return;
  }
  if (payload.kind === 'compaction' || rawMsg.kind === 'compaction') {
    if (existing) host.upsertMessage(normalizeChatMessage(rawMsg, convId, existing));
    return;
  }

  // BF-623 (S-1) & BF-653: Precreated / post-steer streaming assistant message (`msg.streaming_created` or `msg_created` w/ status='streaming').
  const rawLifecycle = normalizeMsgLifecycleStatus(rawMsg.msg_status ?? rawMsg.msgStatus ?? rawMsg.status, 'done');
  if (
    (event === 'msg.streaming_created' || (event === 'msg_created' && rawLifecycle === 'streaming')) &&
    msgId > 0
  ) {
    const turnId = Number(rawMsg.turn_id ?? rawMsg.turnId ?? 0);
    const turnUid = String(rawMsg.turn_uid ?? rawMsg.turnUid ?? '').trim();
    const msgUid = String(rawMsg.msg_uid ?? rawMsg.msgUid ?? '').trim();
    const botId = Number(rawMsg.sender_bot_id ?? rawMsg.senderBotId ?? rawMsg.bot_id ?? rawMsg.botId ?? 0);
    if (event === 'msg.streaming_created') {
      host.removeOptimisticPlaceholder(convId);
    }
    const normalized = normalizeChatMessage(
      { ...rawMsg, senderRole: rawMsg.senderRole ?? rawMsg.sender_type ?? 'assistant', msgStatus: 'streaming' },
      convId,
      existing,
    );
    host.upsertMessage(normalized, { explicitStatus: false });
    streamStore.bindActiveMsgId(convId, msgId, turnId, convSeq, msgUid, turnUid);
    if (botId > 0 && !streamStore.getHot(convId)?.active) {
      streamStore.ensureStreamingStateForMsg?.(convId, msgId, turnId, botId, convSeq, msgUid, turnUid);
    }
    return;
  }

  const hasExplicitQueue =
    rawMsg.queue_state !== undefined ||
    rawMsg.queueState !== undefined ||
    rawMsg.exec_device_offline === true ||
    rawMsg.execDeviceOffline === true ||
    rawMsg.actual_delivery_mode !== undefined ||
    rawMsg.actualDeliveryMode !== undefined;

  if (!hasMessagePayloadBody(rawMsg)) {
    if (existing) {
      const hasExplicit = rawMsg.status !== undefined || hasExplicitQueue;
      host.upsertMessage(normalizeChatMessage(rawMsg, convId, existing), { explicitStatus: hasExplicit });
    } else if (
      event === 'msg_created' &&
      !host.hasPendingSend(convId) &&
      (host.isVisibleConv ? host.isVisibleConv(convId) : true)
    ) {
      host.reloadHistory(convId);
    }
    if (isBootResumeBreakerMessage(rawMsg, payload)) {
      settleBootResumeBreaker(convId, host, {
        convSeq: Number.isFinite(convSeq) ? convSeq : 0,
        msgId: Number.isFinite(msgId) ? msgId : 0,
      });
    }
    return;
  }

  if (!Number.isFinite(convSeq)) return;
  const normalized = normalizeChatMessage(rawMsg, convId, existing);
  host.upsertMessage(normalized, { explicitStatus: hasExplicitQueue });
  if (normalized.senderRole === 'system' && isBootResumeBreakerMessage(rawMsg, payload)) {
    settleBootResumeBreaker(convId, host, {
      convSeq: Number.isFinite(convSeq) ? convSeq : 0,
      msgId: Number.isFinite(msgId) ? msgId : 0,
    });
    return;
  }
  if (
    normalized.senderRole === 'assistant' &&
    normalized.msgStatus !== 'streaming' &&
    normalized.content.trim().length > 0 &&
    !normalized.isSegment &&
    !normalized.isTurnTrace &&
    normalized.msgKind !== 'turn_trace' &&
    !isSegmentAssistantPush(payload, rawMsg) &&
    !isStaleAssistantForOptimistic(normalized, streamStore.getHot(convId))
  ) {
    streamStore.finishConv(convId, {
      finalMsgId: normalized.id > 0 ? normalized.id : undefined,
      turnId: normalized.turnId,
      turnUid: normalized.turnUid,
      msgStatus: normalized.msgStatus,
    });
  }
}

import { BF_ERRORS, type RpcMethodName } from '@botflow/core/protocol';
import { parseSendMessageAck } from '@botflow/core/state/chat';
import { RpcError } from '@botflow/core/transport';
import { rpcClient } from '../rpc/client';
import { formatRpcError } from '../rpc/error_format';
import { normalizeChatMessage, type ChatMessage, type MessageDeliveryMode } from './chat_normalizers';
import { cleanIdentity, hasConflictingPositiveIds, matchesMessageKey } from './chat_stream_merge';
import { draftsStore } from './drafts.svelte';

export const CHAT_MSG_PROMOTE_METHOD = 'chat.msg.promote';
export const CHAT_MSG_PROMOTE_LINK_ID = 5937;
export interface PromoteQueuedResult { ok: boolean; action?: 'dispatched' | 'steered' | 'interrupted'; alreadyDispatched?: boolean; error: string | null; }

export async function execPromoteQueuedRpc(
  convId: number, msg: ChatMessage, opts?: { convUid?: string; onAlreadyDispatched?: () => void },
): Promise<PromoteQueuedResult> {
  try {
    const res = await rpcClient.call<{ ok?: boolean; action?: PromoteQueuedResult['action'] }>(CHAT_MSG_PROMOTE_METHOD as RpcMethodName, { conv_id: convId, msg_id: msg.id, ...(opts?.convUid?.trim() ? { conv_uid: opts.convUid.trim() } : {}), ...(msg.msgUid?.trim() ? { msg_uid: msg.msgUid.trim() } : {}) });
    return { ok: res?.ok !== false, action: res?.action, error: null };
  } catch (err) {
    if (err instanceof RpcError && err.code === (BF_ERRORS.BF_CHAT_E_EXEC_OFFLINE ?? -207003)) return { ok: false, error: '执行设备离线，消息保留在待发队列' };
    if (err instanceof RpcError && err.code === (BF_ERRORS.BF_CHAT_E_ALREADY_DISPATCHED ?? -207011)) {
      opts?.onAlreadyDispatched?.();
      return { ok: false, alreadyDispatched: true, error: 'AI 已开始处理' };
    }
    return { ok: false, error: formatRpcError(err, '插队发送失败') };
  }
}

export async function execWithdrawQueuedRpc(
  convId: number,
  msg: ChatMessage,
  onWithdrawn: () => void,
  opts?: { onAlreadyDispatched?: () => void },
): Promise<{ ok: boolean; alreadyDispatched?: boolean; error: string | null }> {
  try {
    const res = await rpcClient.call<{ body_text?: string }>('chat.msg.withdraw', { conv_id: convId, msg_id: msg.id });
    onWithdrawn();
    const text = typeof res?.body_text === 'string' && res.body_text.trim() ? res.body_text : msg.content;
    if (text.trim()) draftsStore.prependWithdrawnText(convId, text);
    const seen = new Set(draftsStore.get(convId).attachments.map((a) => a.id));
    for (const att of msg.attachments ?? []) {
      if (!seen.has(att.id)) draftsStore.addAttachment(convId, { id: att.id, name: att.name, mime: att.mime, sizeBytes: att.size, ...(att.path ? { localPath: att.path } : {}), ...(att.deliveryMode ? { deliveryMode: att.deliveryMode } : {}), ...(att.thumbUrl ? { thumbUrl: att.thumbUrl } : {}) });
    }
    return { ok: true, error: null };
  } catch (err) {
    if (err instanceof RpcError && err.code === (BF_ERRORS.BF_CHAT_E_ALREADY_DISPATCHED ?? -207011)) {
      opts?.onAlreadyDispatched?.();
      return { ok: false, alreadyDispatched: true, error: 'AI 已开始处理，无法撤回' };
    }
    return { ok: false, error: formatRpcError(err, '撤回失败') };
  }
}

export async function cancelActiveTurnRpc(convId: number, botId: number, turnId: number, turnUid = '', botUid = ''): Promise<Record<string, unknown> | null> {
  const res = await rpcClient.call<Record<string, unknown>>('agent.turn.cancel', { conv_id: convId, bot_id: botId, ...(turnId > 0 ? { turn_id: turnId } : {}), ...(turnUid.trim() ? { turn_uid: turnUid.trim() } : {}), ...(botUid.trim() ? { bot_uid: botUid.trim() } : {}) });
  return res && typeof res === 'object' ? res : null;
}

export function normalizeSendMessageAck(o: {
  convId: number; clientMsgId: string; trimmed: string; senderType?: 'human' | 'bot'; senderBotId?: number;
  senderName?: string; replyToMsgId?: number; attachments?: Array<Record<string, unknown>>; existingList: readonly ChatMessage[]; activeStream?: unknown; res: Record<string, unknown>;
}): { sent: ChatMessage; explicitStatus: boolean } {
  const ack = parseSendMessageAck(o.res);
  const hasExplicit = o.res.effective_queue_state !== undefined || o.res.queue_state !== undefined || o.res.status !== undefined || o.res.exec_device_offline === true || o.res.actual_delivery_mode !== undefined;
  const uid = cleanIdentity(ack.msgUid || o.res.msgUid);
  const cid = cleanIdentity(o.clientMsgId) || cleanIdentity(ack.clientMsgId);
  const existing = o.existingList.find((m) => m.id > 0 && matchesMessageKey(m, uid, cid)) ?? o.existingList.find((m) => matchesMessageKey(m, uid, cid)) ?? o.existingList.find((m) => !hasConflictingPositiveIds(m.id, ack.msgId) && ((ack.msgId > 0 && m.id === ack.msgId) || (ack.convSeq > 0 && m.convSeq === ack.convSeq)));
  const isBot = o.senderType === 'bot' && Boolean(o.senderBotId && o.senderBotId > 0);
  const sent = normalizeChatMessage({
    id: existing && existing.id > 0 ? existing.id : ack.msgId, ...(uid ? { msg_uid: uid } : {}), convId: o.convId, convSeq: ack.convSeq, clientMsgId: cid,
    senderRole: isBot ? 'assistant' : 'user', ...(isBot ? { senderBotId: o.senderBotId } : {}), senderName: isBot ? (o.senderName || 'Bot') : '我',
    content: o.trimmed, replyToMsgId: o.replyToMsgId, fedTurnId: ack.turnId > 0 ? ack.turnId : existing?.fedTurnId, attachments: o.attachments,
    steered: ack.actualDeliveryMode === 'steered' || existing?.steered, exec_device_offline: ack.execDeviceOffline,
    ...(o.res.actual_delivery_mode !== undefined ? { actual_delivery_mode: ack.actualDeliveryMode } : {}),
    ...(hasExplicit ? { effective_queue_state: ack.effectiveQueueState } : {}),
    can_withdraw: ack.canWithdraw, can_promote: ack.canPromote, msgStatus: 'done', createdAtMs: existing?.createdAtMs ?? Date.now(),
  }, o.convId, existing);
  return { sent, explicitStatus: hasExplicit };
}

export async function runSendMessageFlow(
  convId: number, content: string,
  opts: { botId?: number; senderType?: 'human' | 'bot'; senderBotId?: number; senderName?: string; replyToMsgId?: number; attachments?: Array<Record<string, unknown>>; deliveryMode?: MessageDeliveryMode; adoptOptimistic?: boolean } | undefined,
  host: { getMessages(cid: number): ChatMessage[]; setMessages(cid: number, list: ChatMessage[]): void; upsertMessage(m: ChatMessage, o?: { explicitStatus?: boolean }): void; getConvMeta(cid: number): { isGroup?: boolean; memberBotIds: readonly number[] } | undefined; addPendingSend(cid: number): void; deletePendingSend(cid: number): void; clearDraft(cid: number): void },
  deps: { generateClientMsgId(): string; computeSendBaseline(list: readonly ChatMessage[]): { baselineMsgId: number; baselineConvSeq: number }; resolveTargetBotIdForSend(m: readonly number[], o?: { botId?: number; senderType?: 'human' | 'bot'; senderBotId?: number }): number; execSendChatMessageRpc(a: { convId: number; clientMsgId: string; trimmed: string; opts?: Record<string, unknown> }): Promise<Record<string, unknown>>; isBotBusy(bid: number): boolean; getHotStream(cid: number): { active?: boolean; optimistic?: boolean; turnId?: number; turnUid?: string; botId?: number } | null; beginOptimisticSend(cid: number, o: { botId: number; baselineMsgId: number; baselineConvSeq: number }): boolean; updateOptimisticSend(cid: number, p: { turnId?: number; baselineMsgId?: number; baselineConvSeq?: number }): void; clearOptimistic(cid: number): void },
): Promise<ChatMessage> {
  const trimmed = content.trim();
  const hasAtt = Boolean(opts?.attachments?.length);
  if (!trimmed && !hasAtt) throw new Error('消息内容不能为空');
  const clientMsgId = deps.generateClientMsgId();
  const base = deps.computeSendBaseline(host.getMessages(convId));
  const conv = host.getConvMeta(convId);
  const botId = deps.resolveTargetBotIdForSend(conv?.memberBotIds ?? [], opts);
  const isBot = opts?.senderType === 'bot' && Boolean(opts?.senderBotId && opts.senderBotId > 0);
  const isInterrupt = opts?.deliveryMode === 'interrupt';
  const optQs = opts?.deliveryMode === 'queue' ? 'QUEUED' : isInterrupt ? 'DISPATCHED' : 'SENT';
  const optAtts = hasAtt ? normalizeChatMessage({ attachments: opts!.attachments }, convId).attachments : undefined;
  host.upsertMessage({ id: 0, convId, convSeq: 0, clientMsgId, senderRole: isBot ? 'assistant' : 'user', ...(isBot ? { senderBotId: opts?.senderBotId } : {}), senderName: isBot ? (opts?.senderName || 'Bot') : '我', content: trimmed, ...(optAtts ? { attachments: optAtts } : {}), ...(opts?.replyToMsgId ? { replyToMsgId: opts.replyToMsgId } : {}), ...(opts?.deliveryMode === 'steer' ? { steered: true } : {}), ...(isInterrupt ? { actualDeliveryMode: 'interrupted' as const } : {}), queueState: optQs, msgStatus: 'done', status: optQs, createdAtMs: Date.now() }, { explicitStatus: opts?.deliveryMode === 'queue' });
  const adopted = opts?.adoptOptimistic === true && deps.getHotStream(convId)?.optimistic === true;
  const busy = (!adopted && deps.getHotStream(convId)?.active === true) || (!isInterrupt && botId > 0 && deps.isBotBusy(botId)) || opts?.deliveryMode === 'steer' || opts?.deliveryMode === 'queue';
  const started = adopted ? (deps.updateOptimisticSend(convId, base), true) : (!busy && !(conv?.isGroup && botId <= 0) ? deps.beginOptimisticSend(convId, { botId, ...base }) : false);
  host.addPendingSend(convId);
  try {
    const res = await deps.execSendChatMessageRpc({ convId, clientMsgId, trimmed, opts });
    const { sent, explicitStatus } = normalizeSendMessageAck({ convId, clientMsgId, trimmed, senderType: opts?.senderType, senderBotId: opts?.senderBotId, senderName: opts?.senderName, replyToMsgId: opts?.replyToMsgId, attachments: hasAtt ? opts!.attachments : undefined, existingList: host.getMessages(convId), res });
    host.upsertMessage(sent, { explicitStatus });
    if (started && deps.getHotStream(convId)?.optimistic) {
      if (res.exec_device_offline === true || (sent.queueState ?? sent.status) === 'QUEUED') deps.clearOptimistic(convId);
      else deps.updateOptimisticSend(convId, { turnId: typeof res.turn_id === 'number' ? res.turn_id : undefined, baselineMsgId: Math.max(base.baselineMsgId, sent.id), baselineConvSeq: Math.max(base.baselineConvSeq, sent.convSeq) });
    }
    host.clearDraft(convId);
    return sent;
  } catch (err) {
    host.setMessages(convId, host.getMessages(convId).filter((m) => !(m.id <= 0 && m.clientMsgId === clientMsgId)));
    if (started) deps.clearOptimistic(convId);
    throw err;
  } finally { host.deletePendingSend(convId); }
}

export async function runLoadHistoryFlow(
  convId: number, limit: number | undefined,
  deps: { defaultPageLimit: number; fetchChatHistoryPage(cid: number, o: { limit: number }): Promise<{ items: ChatMessage[]; hasMore?: boolean; rawCount: number; lastTurnStatus: string | null }>; getHotStream(cid: number): unknown; getExistingMessages(cid: number): ChatMessage[]; getPrevHasMore(cid: number): boolean | undefined; mergeHistoryWithLiveStreaming(ex: ChatMessage[], f: ChatMessage[], h: unknown): ChatMessage[]; resolveTerminalStreamMatch(p: unknown, h: unknown): { id: number; turnId?: number; turnUid?: string; msgStatus?: string } | null | undefined; finishStreamConv(cid: number, o: Record<string, unknown>): void; resolveLatestHasMore(a: Record<string, unknown>): boolean; commitHistory(cid: number, items: ChatMessage[], hasMore: boolean, lastTurnStatus: string | null): void },
): Promise<ChatMessage[]> {
  const pageLimit = limit && limit > 0 ? limit : deps.defaultPageLimit;
  const page = await deps.fetchChatHistoryPage(convId, { limit: pageLimit });
  const hot = deps.getHotStream(convId);
  const prev = deps.getExistingMessages(convId);
  const next = deps.mergeHistoryWithLiveStreaming(prev, page.items, hot);
  deps.commitHistory(convId, next, deps.resolveLatestHasMore({ existing: prev, prevHasMore: deps.getPrevHasMore(convId), fetched: page.items, merged: next, pageHasMore: page.hasMore, rawCount: page.rawCount, pageLimit }), page.lastTurnStatus);
  const settle = deps.resolveTerminalStreamMatch(page, hot);
  if (settle) deps.finishStreamConv(convId, { finalMsgId: settle.id, turnId: settle.turnId, turnUid: settle.turnUid, msgStatus: settle.msgStatus });
  return next;
}

export async function runStopActiveTurnFlow(
  convId: number, botId: number, botUid: string,
  deps: { getHot(cid: number): { active?: boolean; botId?: number; turnId?: number; turnUid?: string } | null; finishCancelled(cid: number): void; cancelActiveTurnRpc(cid: number, bid: number, tid: number, tuid: string, buid: string): Promise<Record<string, unknown> | null> },
): Promise<void> {
  const hot = deps.getHot(convId);
  const bid = botId > 0 ? botId : (hot?.botId ?? 0);
  const tid = hot?.turnId ?? 0;
  if (bid <= 0) return deps.finishCancelled(convId);
  try {
    await deps.cancelActiveTurnRpc(convId, bid, tid, hot?.turnUid ?? '', botUid);
    deps.finishCancelled(convId);
  } catch {
    if (!hot?.active || tid <= 0) deps.finishCancelled(convId); else throw new Error('停止生成失败');
  }
}

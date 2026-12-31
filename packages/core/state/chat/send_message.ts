/**
 * L1 Chat send_message contract wired to BF-869 authoritative 5910 fields
 * (`effective_queue_state`, `actual_delivery_mode`, `can_withdraw`, `can_promote`, monotonic `conv_seq`).
 */
import { normalizeActualDeliveryMode, tryParseQueueState, type ChatActualDeliveryMode, type ChatQueueState } from './conv_normalizers';

export type SendDeliveryMode = 'auto' | 'steer' | 'queue' | 'interrupt';
export type ComposerSendIntent = SendDeliveryMode;
export type UploadStageState = 'idle' | 'uploading' | 'uploaded' | 'failed';
export type EnqueueStageState = 'idle' | 'sending' | 'acked' | 'uncertain' | 'failed';
export type TurnStageState = 'idle' | 'running' | 'done' | 'failed';
export type PerAttachmentModelReadStatus = 'unknown';
export const BF_CHAT_E_QUEUE_FULL = -207012 as const;

export interface DraftAttachmentRecord {
  localId: string; name: string; mimeType: string; sizeBytes: number; uploadState: UploadStageState;
  attachmentId?: string; hostPath?: string; sha256?: string; deliveryMode?: string; uploadError?: string;
  modelReadStatus: PerAttachmentModelReadStatus;
}
export interface DraftVersionState {
  connEpoch: number; projId: number; convId: number; draftRev: number;
  text: string; attachments: readonly DraftAttachmentRecord[]; lastError?: string;
}
export interface SendMessageWireRequest {
  conv_id: number; bot_id?: number; text: string; delivery_mode: SendDeliveryMode;
  client_msg_id: string; sender_type: 'human' | 'bot'; reply_to_msg_id?: number;
  attachments_json?: string; origin_device_id?: string;
}
export interface SendMessageAck {
  msgId: number; msgUid: string; clientMsgId: string; convSeq: number;
  queueState: ChatQueueState; effectiveQueueState: ChatQueueState;
  canWithdraw: boolean; canPromote: boolean; turnId: number; turnUid: string;
  dedupHit: boolean; execDeviceOffline: boolean; actualDeliveryMode: ChatActualDeliveryMode;
}
export interface SendTurnOutcome {
  uploadStage: UploadStageState; enqueueStage: EnqueueStageState; turnStage: TurnStageState;
  ack?: SendMessageAck; turnError?: string; attachments: readonly DraftAttachmentRecord[];
}
export interface InFlightSendContext {
  kind: 'send' | 'slash'; connEpoch: number; projId: number; convId: number;
  reqVersion: number; draftRev: number; clientMsgId: string;
}
export interface SettleDraftResult {
  appliedToCurrentConv: boolean; clearDraft: boolean; nextState: DraftVersionState;
  preserveNewDraft: boolean; staleReason?: 'conn_epoch_mismatch' | 'conv_mismatch' | 'draft_rev_advanced';
}
export interface HistorySeqMessage { id: number; convSeq: number; clientMsgId?: string; }

export const createDraftVersionState = (connEpoch: number, projId: number, convId: number): DraftVersionState => ({
  connEpoch, projId, convId, draftRev: 0, text: '', attachments: [],
});
export const updateDraftText = (state: DraftVersionState, nextText: string): DraftVersionState =>
  state.text === nextText ? state : { ...state, text: nextText, draftRev: state.draftRev + 1 };
export const appendDraftAttachment = (state: DraftVersionState, att: Omit<DraftAttachmentRecord, 'modelReadStatus'>): DraftVersionState => ({
  ...state, attachments: [...state.attachments, { ...att, modelReadStatus: 'unknown' }], draftRev: state.draftRev + 1,
});
export function applyAttachmentUploadResult(
  state: DraftVersionState,
  localId: string,
  res: { ok: true; attachmentId: string; path: string; sha256: string; deliveryMode?: string } | { ok: false; error: string },
): DraftVersionState {
  return {
    ...state,
    attachments: state.attachments.map((it) =>
      it.localId !== localId ? it : res.ok
        ? { ...it, uploadState: 'uploaded', attachmentId: res.attachmentId, hostPath: res.path, sha256: res.sha256, deliveryMode: res.deliveryMode, uploadError: undefined, modelReadStatus: 'unknown' }
        : { ...it, uploadState: 'failed', uploadError: res.error, modelReadStatus: 'unknown' }),
  };
}
export function canDispatchSendWithUploads(
  text: string,
  attachments: readonly DraftAttachmentRecord[],
): { ok: true } | { ok: false; reason: 'empty_payload' | 'upload_failed' | 'upload_pending' } {
  if (attachments.some((a) => a.uploadState === 'failed')) return { ok: false, reason: 'upload_failed' };
  if (attachments.some((a) => a.uploadState === 'uploading')) return { ok: false, reason: 'upload_pending' };
  if (!text.trim() && !attachments.some((a) => a.uploadState === 'uploaded')) return { ok: false, reason: 'empty_payload' };
  return { ok: true };
}
export function buildSendMessageWireRequest(p: {
  projId: number; convId: number; botId?: number; text: string; deliveryMode?: SendDeliveryMode;
  clientMsgId: string; replyToMsgId?: number; attachments?: readonly DraftAttachmentRecord[]; originDeviceId?: string;
}): SendMessageWireRequest {
  if (!Number.isFinite(p.projId) || p.projId <= 0) throw new Error('projId must be a positive integer');
  if (!Number.isFinite(p.convId) || p.convId <= 0) throw new Error('convId must be a positive integer');
  const uploaded = (p.attachments ?? []).filter((a) => a.uploadState === 'uploaded');
  return {
    conv_id: Math.trunc(p.convId), text: p.text, delivery_mode: p.deliveryMode ?? 'auto',
    client_msg_id: p.clientMsgId.trim(), sender_type: 'human',
    ...(p.botId && p.botId > 0 ? { bot_id: Math.trunc(p.botId) } : {}),
    ...(p.replyToMsgId && p.replyToMsgId > 0 ? { reply_to_msg_id: Math.trunc(p.replyToMsgId) } : {}),
    ...(uploaded.length > 0 ? { attachments_json: JSON.stringify(uploaded.map((a) => ({ attachment_id: a.attachmentId ?? '', path: a.hostPath ?? '', name: a.name, mime_type: a.mimeType, size_bytes: a.sizeBytes, sha256: a.sha256 ?? '' }))) } : {}),
    ...(p.originDeviceId?.trim() ? { origin_device_id: p.originDeviceId.trim() } : {}),
  };
}
export function parseSendMessageAck(raw: Record<string, unknown>): SendMessageAck {
  const rawMode = normalizeActualDeliveryMode(raw.actual_delivery_mode);
  const actualDeliveryMode = rawMode ?? 'immediate';
  const execOffline = raw.exec_device_offline === true;
  const canonical = tryParseQueueState(raw.effective_queue_state);
  const legacy = tryParseQueueState(raw.queue_state ?? raw.status);
  const directMode = rawMode === 'immediate' || rawMode === 'steered' || rawMode === 'interrupted';
  const effectiveQueueState: ChatQueueState =
    canonical ??
    (legacy === 'WITHDRAWN' || legacy === 'FAILED'
      ? legacy
      : execOffline
        ? 'QUEUED'
        : directMode
          ? 'DISPATCHED'
          : (legacy ?? (actualDeliveryMode === 'withdrawn' ? 'WITHDRAWN' : actualDeliveryMode === 'queued' ? 'QUEUED' : 'SENT')));
  return {
    msgId: Number(raw.msg_id ?? raw.id ?? 0) || 0, msgUid: String(raw.msg_uid ?? ''),
    clientMsgId: String(raw.client_msg_id ?? ''), convSeq: Number(raw.conv_seq ?? 0) || 0,
    queueState: effectiveQueueState, effectiveQueueState,
    canWithdraw: typeof raw.can_withdraw === 'boolean' ? raw.can_withdraw : effectiveQueueState === 'QUEUED',
    canPromote: typeof raw.can_promote === 'boolean' ? raw.can_promote : effectiveQueueState === 'QUEUED',
    turnId: Number(raw.turn_id ?? 0) || 0, turnUid: String(raw.turn_uid ?? ''),
    dedupHit: Boolean(raw.dedup_hit), execDeviceOffline: execOffline, actualDeliveryMode,
  };
}
export function settleInFlightSendAgainstDraft(
  cur: DraftVersionState,
  inFlight: InFlightSendContext,
  outcome: { ok: true } | { ok: false; error: string },
): SettleDraftResult {
  if (cur.connEpoch !== inFlight.connEpoch) return { appliedToCurrentConv: false, clearDraft: false, nextState: cur, preserveNewDraft: true, staleReason: 'conn_epoch_mismatch' };
  if (cur.projId !== inFlight.projId || cur.convId !== inFlight.convId) return { appliedToCurrentConv: false, clearDraft: false, nextState: cur, preserveNewDraft: true, staleReason: 'conv_mismatch' };
  if (cur.draftRev !== inFlight.draftRev) return { appliedToCurrentConv: true, clearDraft: false, nextState: outcome.ok ? cur : { ...cur, lastError: outcome.error }, preserveNewDraft: true, staleReason: 'draft_rev_advanced' };
  return outcome.ok
    ? { appliedToCurrentConv: true, clearDraft: true, nextState: { ...cur, text: '', attachments: [], lastError: undefined }, preserveNewDraft: false }
    : { appliedToCurrentConv: true, clearDraft: false, nextState: { ...cur, lastError: outcome.error }, preserveNewDraft: true };
}
export const buildTurnFailureOutcome = (
  attachments: readonly DraftAttachmentRecord[],
  ack: SendMessageAck | undefined,
  turnError: string,
): SendTurnOutcome => ({
  uploadStage: attachments.some((a) => a.uploadState === 'failed') ? 'failed' : 'uploaded',
  enqueueStage: ack ? 'acked' : 'failed', turnStage: 'failed', ack, turnError,
  attachments: attachments.map((a) => ({ ...a, modelReadStatus: 'unknown' })),
});
export function buildChatHistoryRequest(
  convId: number,
  loadedMessages: readonly HistorySeqMessage[],
  mode: 'latest' | 'older',
  limit = 50,
): { conv_id: number; before_seq: number; limit: number } {
  const safeLimit = Math.max(1, Math.min(200, Math.trunc(limit)));
  if (mode === 'latest') return { conv_id: Math.trunc(convId), before_seq: 0, limit: safeLimit };
  let minSeq = Number.POSITIVE_INFINITY;
  for (const m of loadedMessages) if (Number.isFinite(m.convSeq) && m.convSeq > 0 && m.convSeq < minSeq) minSeq = m.convSeq;
  return { conv_id: Math.trunc(convId), before_seq: Number.isFinite(minSeq) ? Math.trunc(minSeq) : 0, limit: safeLimit };
}
export function mergeHistoryPageAscending<T extends HistorySeqMessage>(existing: readonly T[], incoming: readonly T[]): T[] {
  const byKey = new Map<string, T>();
  for (const item of [...existing, ...incoming]) byKey.set(item.id > 0 ? `id:${item.id}` : `seq:${item.convSeq}`, item);
  return Array.from(byKey.values()).sort((a, b) => (a.convSeq !== b.convSeq ? a.convSeq - b.convSeq : a.id - b.id));
}
export const findConfirmedMessageByClientMsgId = <T extends HistorySeqMessage>(
  serverMessages: readonly T[],
  clientMsgId: string,
): T | null => (clientMsgId.trim() ? (serverMessages.find((m) => (m.clientMsgId ?? '').trim() === clientMsgId.trim()) ?? null) : null);
export function resolveDeliveryMode(input: { intent?: ComposerSendIntent; isStreaming: boolean; isRemoteExec?: boolean }): SendDeliveryMode {
  const intent = input.intent ?? 'auto';
  if (!input.isStreaming) return 'auto';
  return intent === 'steer' ? (input.isRemoteExec ? 'queue' : 'steer') : intent;
}
export function isChatQueueFullError(err: unknown): boolean {
  if (!err || typeof err !== 'object') return false;
  const r = err as Record<string, unknown>;
  return r.code === BF_CHAT_E_QUEUE_FULL || String(r.errorName ?? '').includes('BF_CHAT_E_QUEUE_FULL') || String(r.message ?? '').includes('-207012');
}

/**
 * Chat RPC actions & error-classification facade for components/chat and shells/compact.
 * Owns direct rpcClient/RpcError access so view components stay 0-RPC (BF-ARCH-19 / BF-ARCH-21).
 * Dependency boundary: @botflow/core/protocol, ../../rpc/client, ../../rpc/error_format only.
 */
import { BF_ERRORS } from '@botflow/core/protocol';
import { isRpcErrorLike } from '@botflow/core/contracts';
import { validatePreviewUrl } from '@botflow/core/transport';
import { rpcClient } from '../../rpc/client';
import { formatRpcError, isPrimaryUnreachableError } from '../../rpc/error_format';
import {
  hostBridge,
  isControlOnlyHost,
  type ViewportMetricsPayload,
} from '../../rpc/host_bridge';

export { formatRpcError, isPrimaryUnreachableError, validatePreviewUrl };
export type { ViewportMetricsPayload };

export function isControlOnlyUiHost(): boolean {
  return isControlOnlyHost();
}

export function getHostApiBaseUrl(): string {
  return hostBridge.apiBaseUrl;
}

export function hasNativePreviewWebView(): boolean {
  return Boolean(hostBridge.nativePreviewWebView);
}

export function openHostPathSafe(url: string): Promise<unknown> {
  return hostBridge.openPathSafe(url);
}

export interface SaveAttachmentRpcResponse {
  attachment_id?: string | number;
  id?: string | number;
  path?: string;
  sha256?: string;
  name?: string;
  mime_type?: string;
  size_bytes?: number;
  delivery_mode?: 'inline' | 'path_ref';
}

export interface ChatHandoffTriggerInput {
  botId: number;
  convId: number;
  reason?: string;
  deferAfterTurn?: boolean;
}

export interface ChatContinueMessageInput {
  convId: number;
  botId: number;
  convUid?: string;
  botUid?: string;
  targetTurnUid?: string;
}

export function isRpcErrorWithCode(err: unknown, expectedCode: number): boolean {
  if (isRpcErrorLike(err)) {
    return err.code === expectedCode;
  }
  if (!err || typeof err !== 'object') return false;
  const rec = err as { code?: unknown };
  return rec.code === expectedCode;
}

export function isStaleEpochRpcError(err: unknown): boolean {
  return isRpcErrorWithCode(err, BF_ERRORS.BF_CLUSTER_E_STALE_EPOCH);
}

export function isWorkerQuotaRpcError(err: unknown): boolean {
  return isRpcErrorWithCode(err, BF_ERRORS.BF_CHAT_E_WORKER_QUOTA);
}

export function isDmBusyRpcError(err: unknown): boolean {
  if (isRpcErrorLike(err)) {
    return err.code === -15 || err.code === -7 || err.code === -100005 || err.errorName === 'DM_BUSY';
  }
  if (!err || typeof err !== 'object') return false;
  const rec = err as { code?: unknown; errorName?: unknown; message?: unknown };
  if (rec.code === -15 || rec.code === -7 || rec.code === -100005 || rec.errorName === 'DM_BUSY') {
    return true;
  }
  return typeof rec.message === 'string' && /DM_BUSY/i.test(rec.message);
}

export function isDmPermRpcError(err: unknown): boolean {
  if (isRpcErrorLike(err)) {
    return err.code === -100008 || err.code === -10 || err.errorName === 'DM_PERM';
  }
  if (typeof err === 'string') {
    return err === 'DM_PERM' || err.includes('权限不足或被安全策略拦截');
  }
  if (err && typeof err === 'object') {
    const rec = err as { code?: unknown; errorName?: unknown; name?: unknown; message?: unknown };
    return (
      rec.code === -100008 ||
      rec.code === -10 ||
      rec.errorName === 'DM_PERM' ||
      rec.name === 'DM_PERM' ||
      (typeof rec.message === 'string' && rec.message.includes('权限不足或被安全策略拦截'))
    );
  }
  return false;
}

export function triggerChatHandoffRpc(
  input: ChatHandoffTriggerInput,
): Promise<{ deferred?: boolean }> {
  return rpcClient.call<{ deferred?: boolean }>('chat.handoff.trigger', {
    bot_id: input.botId,
    conv_id: input.convId,
    reason: input.reason ?? 'manual_ui',
    defer_after_turn: input.deferAfterTurn ?? true,
  });
}

export async function continueChatMessageRpc(input: ChatContinueMessageInput): Promise<void> {
  const params: Record<string, unknown> = {
    conv_id: input.convId,
    bot_id: input.botId,
  };
  if (input.convUid?.trim()) params.conv_uid = input.convUid.trim();
  if (input.botUid?.trim()) params.bot_uid = input.botUid.trim();
  if (input.targetTurnUid?.trim()) params.target_turn_uid = input.targetTurnUid.trim();
  await rpcClient.call('chat.msg.continue', params);
}

export function saveAttachmentViaRpc(
  params: Record<string, unknown>,
): Promise<SaveAttachmentRpcResponse> {
  return rpcClient.call<SaveAttachmentRpcResponse>('tool.attachment.save', params);
}

export function mintFilePreviewTokenRpc(
  params: Record<string, unknown>,
): Promise<{ url?: string; token?: string }> {
  return rpcClient.call<{ url?: string; token?: string }>('tool.file.preview_token', params);
}

export interface BotTimelineListParams {
  proj_id: number;
  bot_id: number;
  conv_kinds?: string[];
  before_ts_ms?: number;
  before_msg_id?: number;
  limit?: number;
}

export interface BotTimelineListResponse {
  bot_id?: number;
  proj_id?: number;
  items?: Array<Record<string, unknown>>;
  has_more?: boolean;
  next_cursor?: { before_ts_ms: number; before_msg_id: number } | null;
  conv_meta?: Record<string, Record<string, unknown>>;
}

export function fetchBotTimelineRpc(
  params: BotTimelineListParams,
): Promise<BotTimelineListResponse> {
  return rpcClient.call<BotTimelineListResponse>('chat.bot_timeline.list', { ...params });
}

export function fetchBotDynamicListRpc(params: {
  proj_id?: number; bot_id?: number; before_ts_ms?: number; before_id?: number; limit?: number;
}) {
  return rpcClient.call<{
    items?: Array<Record<string, unknown>>;
    next_cursor?: { before_ts_ms: number; before_id: number } | null;
    has_more?: boolean;
  }>('bot.dynamic.list', params);
}

export function fetchBotLibraryListRpc(params: {
  proj_id?: number; bot_id?: number; category?: 'all' | 'file' | 'image' | 'artifact';
  before_id?: number; limit?: number;
}) {
  return rpcClient.call<{
    items?: Array<Record<string, unknown>>; next_cursor?: number | null; has_more?: boolean;
  }>('bot.library.list', params);
}

export { pushRouter, TOPICS } from '../../rpc/push_router';
export { resolveInteractionExpiryState } from '@botflow/core/state/approvals';

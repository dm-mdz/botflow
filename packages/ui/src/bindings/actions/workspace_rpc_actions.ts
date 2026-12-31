/**
 * View-layer RPC action facade (workspace_rpc_actions.ts) — preserves BF-ARCH-19 boundary while
 * forwarding exact arity to rpcClient so tests spying on call/callSensitive match 1:1.
 */
import type { RpcMethodName } from '@botflow/core/protocol';
import {
  executeBotAvatarUpdate,
  executeBotMemoryGet,
  executeBotMemorySet,
  type BotAvatarUpdateOutcome,
  type BotEditableFields,
  type BotMemoryRecord,
  type BotMemoryScope,
} from '@botflow/core/state/workspace';
import { rpcClient, type RpcCallOptions } from '../../rpc/client';

export {
  BOT_MEMORY_GET_LINK_ID,
  BOT_MEMORY_MAX_CODEPOINTS,
  BOT_MEMORY_SET_LINK_ID,
  BOT_UPDATE_LINK_ID,
  countUnicodeCodePoints,
  validateBotMemoryInput,
  type BotAvatarUpdateOutcome,
  type BotMemoryRecord,
  type BotMemoryScope,
} from '@botflow/core/state/workspace';

export function callWorkspaceRpc<T = unknown>(
  method: RpcMethodName,
  params?: Record<string, unknown>,
  opts?: RpcCallOptions,
): Promise<T> {
  if (opts !== undefined) return rpcClient.call<T>(method, params ?? {}, opts);
  if (params !== undefined) return rpcClient.call<T>(method, params);
  return rpcClient.call<T>(method);
}

/** ACT-12 thin binding pass-through: 5915 chat.mem.get */
export function loadBotMemory(scope: BotMemoryScope, botId?: number): Promise<BotMemoryRecord> {
  return executeBotMemoryGet(
    (method, params) => rpcClient.call(method, params),
    scope,
    botId,
  );
}

/** ACT-12 thin binding pass-through: 5916 chat.mem.set */
export function saveBotMemory(
  scope: BotMemoryScope,
  content: string,
  opts?: { readonly botId?: number; readonly projId?: number },
): Promise<BotMemoryRecord> {
  return executeBotMemorySet(
    (method, params) => rpcClient.call(method, params),
    scope,
    content,
    opts,
  );
}

/** ACT-12 thin binding pass-through: 5900 chat.bot.update (Tier-1 diff-only avatarJson) */
export function updateBotAvatar(
  botId: number,
  current: BotEditableFields | null | undefined,
  avatarJson: string,
): Promise<BotAvatarUpdateOutcome> {
  return executeBotAvatarUpdate(
    (method, params) => rpcClient.call(method, params),
    botId,
    current,
    avatarJson,
  );
}

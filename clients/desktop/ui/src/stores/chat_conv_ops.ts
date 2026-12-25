import { BF_ERRORS } from '../gen/rpc.gen';
import { rpcClient, RpcError } from '../rpc/client';
import { formatRpcError } from '../rpc/error-format';
import {
  mergeConversationItems,
  normalizeConv,
  type ChatMessage,
  type ConversationItem,
} from './chat_normalizers';
import { cleanIdentity, hasConflictingPositiveIds, matchesMessageKey, restoreWithdrawnAttachmentsToDraft } from './chat_ordered_pipe';
import { draftsStore } from './drafts.svelte';
import type { TurnStreamState } from './stream_types';

/**
 * BF-622 (F-1b): Offline message withdraw RPC (`5921 chat.msg.withdraw`).
 */
export async function execWithdrawQueuedRpc(
  convId: number,
  msg: ChatMessage,
  onWithdrawn: () => void,
): Promise<{ ok: boolean; error: string | null }> {
  try {
    const res = await rpcClient.call<{ body_text?: string }>('chat.msg.withdraw', {
      conv_id: convId,
      msg_id: msg.id,
    });
    onWithdrawn();
    const restoreText =
      typeof res?.body_text === 'string' && res.body_text.trim().length > 0
        ? res.body_text
        : msg.content;
    if (restoreText.trim().length > 0) {
      draftsStore.prependWithdrawnText(convId, restoreText);
    }
    restoreWithdrawnAttachmentsToDraft(convId, msg.attachments);
    return { ok: true, error: null };
  } catch (err) {
    if (err instanceof RpcError && err.code === BF_ERRORS.BF_CHAT_E_ALREADY_DISPATCHED) {
      return { ok: false, error: 'AI 已开始处理，无法撤回' };
    }
    return { ok: false, error: formatRpcError(err, '撤回失败') };
  }
}

export function isHumanDirectConv(conv: ConversationItem | null | undefined): boolean {
  return Boolean(conv && !conv.dissolved && !conv.isGroup && conv.kind !== 'dm_bot');
}

export function isStrictDmHumanConv(
  conv: ConversationItem | null | undefined,
  projId: number,
  botId: number,
): boolean {
  if (!conv || conv.dissolved || conv.isGroup) return false;
  if (conv.kind !== 'dm_human') return false;
  if (projId > 0 && conv.projId !== projId) return false;
  if (botId <= 0) return false;
  return (
    conv.memberBotIds.includes(botId) ||
    Boolean(conv.members?.some((m) => m.botId === botId))
  );
}

export function resolveDirectConvIdInList(
  conversations: readonly ConversationItem[],
  botId: number,
  projId: number,
  botDmConvId?: number,
  _botName?: string,
): number {
  if (botDmConvId && botDmConvId > 0) {
    const byHint = conversations.find((c) => c.id === botDmConvId);
    if (!byHint || isStrictDmHumanConv(byHint, projId, botId)) return botDmConvId;
  }
  const byStrict = conversations.find((c) => isStrictDmHumanConv(c, projId, botId));
  return byStrict ? byStrict.id : 0;
}

let convListHostGeneration = 0;
const dissolvedMetaLoadedProjIds = new Set<number>();
const dissolvedMetaInFlight = new Map<number, Promise<boolean>>();

export function getConvListHostGeneration(): number {
  return convListHostGeneration;
}

export function resetDissolvedMetaCache(): void {
  convListHostGeneration += 1;
  dissolvedMetaLoadedProjIds.clear();
  dissolvedMetaInFlight.clear();
}

export function resetConvOpsForHostSwitch(): void {
  resetMonotonicMarkReadTracker();
  resetDissolvedMetaCache();
}

export async function ensureProjectDissolvedConvsLoaded(
  projId: number,
  loadWithDissolved: () => Promise<unknown>,
): Promise<boolean> {
  if (!Number.isSafeInteger(projId) || projId <= 0) return false;
  if (dissolvedMetaLoadedProjIds.has(projId)) return true;
  const existing = dissolvedMetaInFlight.get(projId);
  if (existing) return existing;
  const gen = convListHostGeneration;
  let tracked!: Promise<boolean>;
  tracked = (async (): Promise<boolean> => {
    try {
      await loadWithDissolved();
      if (gen !== convListHostGeneration) return false;
      dissolvedMetaLoadedProjIds.add(projId);
      return true;
    } catch {
      return false;
    } finally {
      if (dissolvedMetaInFlight.get(projId) === tracked) {
        dissolvedMetaInFlight.delete(projId);
      }
    }
  })();
  dissolvedMetaInFlight.set(projId, tracked);
  return tracked;
}

export async function discoverProjectDissolvedConvs(
  projId: number,
  getLiveConversations: () => readonly ConversationItem[],
  commitConversations: (next: ConversationItem[]) => void,
): Promise<boolean> {
  return ensureProjectDissolvedConvsLoaded(projId, async () => {
    const res = await fetchProjectConversationsRpc(projId, true, getLiveConversations);
    if (res.stale || res.projList.length === 0) return;
    commitConversations(res.all);
  });
}

export interface FetchProjectConversationsResult {
  all: ConversationItem[];
  projList: ConversationItem[];
  stale: boolean;
}

export async function fetchProjectConversationsRpc(
  projId: number,
  includeDissolved: boolean,
  prevConversations: readonly ConversationItem[] | (() => readonly ConversationItem[]),
): Promise<FetchProjectConversationsResult> {
  const gen = convListHostGeneration;
  const res = await rpcClient.call<{
    items?: Record<string, unknown>[];
    convs?: Record<string, unknown>[];
  }>('chat.conv.list', { proj_id: projId, include_dissolved: includeDissolved });
  const liveConversations =
    typeof prevConversations === 'function' ? prevConversations() : prevConversations;
  if (gen !== convListHostGeneration) {
    return { all: [...liveConversations], projList: [], stale: true };
  }
  const prevById = new Map(liveConversations.map((c) => [c.id, c]));
  // BF-629 / BF-666: Cross-project dm_bot retains original proj_id (ProjA) while also returned under ProjB;
  // deduplicate strictly by conv.id while merging richer members/lastSeq/lastMsgMs/crossProject.
  const dedupById = new Map<number, ConversationItem>();
  for (const raw of res.items ?? res.convs ?? []) {
    const norm = normalizeConv(raw, projId);
    if (norm.id <= 0) continue;
    const base = dedupById.get(norm.id) ?? prevById.get(norm.id);
    dedupById.set(norm.id, mergeConversationItems(base, norm));
  }
  const dedupProjList = Array.from(dedupById.values());
  const preservedDissolved = includeDissolved
    ? []
    : liveConversations.filter(
        (c) => c.projId === projId && c.dissolved === true && !dedupById.has(c.id),
      );
  const other = liveConversations.filter(
    (c) => c.projId !== projId && !dedupById.has(c.id),
  );
  return {
    all: [...other, ...preservedDissolved, ...dedupProjList],
    projList: dedupProjList,
    stale: false,
  };
}

export async function createConversationRpc(input: {
  projId: number;
  title: string;
  isGroup: boolean;
  memberBotIds: number[];
  kind?: ConversationItem['kind'];
}): Promise<ConversationItem> {
  const trimmed = input.title.trim();
  if (!trimmed) throw new Error('会话标题不能为空');
  const convKind =
    input.kind ??
    (input.isGroup ? 'named_group' : input.memberBotIds.length >= 2 ? 'dm_bot' : 'dm_human');
  const res = await rpcClient.call<Record<string, unknown>>('chat.conv.create', {
    proj_id: input.projId,
    kind: convKind,
    title: trimmed,
    is_group: input.isGroup,
    member_bot_ids: input.memberBotIds,
    bots: input.memberBotIds,
  });
  return normalizeConv({
    ...res,
    id: res.id ?? res.conv_id ?? Date.now(),
    proj_id: res.proj_id ?? input.projId,
    kind: res.kind ?? convKind,
    title: res.title ?? trimmed,
    is_group: input.isGroup,
    member_bot_ids: input.memberBotIds,
    bots: input.memberBotIds,
  });
}

export async function updateConversationRpc(
  convId: number,
  patch: { title?: string; pinned?: boolean; memberBotIds?: number[]; markReadSeq?: number },
): Promise<void> {
  const params: Record<string, unknown> = { id: convId, conv_id: convId };
  if (patch.title !== undefined) params.title = patch.title.trim();
  if (patch.pinned !== undefined) params.pinned = patch.pinned;
  if (patch.memberBotIds !== undefined) params.bots = patch.memberBotIds;
  if (typeof patch.markReadSeq === 'number' && Number.isFinite(patch.markReadSeq) && patch.markReadSeq > 0) {
    params.mark_read_seq = Math.floor(patch.markReadSeq);
  }
  await rpcClient.call('chat.conv.update', params);
}

const lastMarkedReadSeqByConv = new Map<number, number>();

export function resetMonotonicMarkReadTracker(): void {
  lastMarkedReadSeqByConv.clear();
}

export function resolveConvReadSeq(
  conv: Pick<ConversationItem, 'lastSeq'> | undefined,
  messages: readonly Pick<ChatMessage, 'convSeq'>[],
  explicitSeq?: number,
): number {
  let best =
    typeof explicitSeq === 'number' && Number.isFinite(explicitSeq) && explicitSeq > 0
      ? Math.floor(explicitSeq)
      : 0;
  if (typeof conv?.lastSeq === 'number' && Number.isFinite(conv.lastSeq) && conv.lastSeq > best) {
    best = Math.floor(conv.lastSeq);
  }
  for (const m of messages) {
    if (typeof m.convSeq === 'number' && Number.isFinite(m.convSeq) && m.convSeq > best) {
      best = Math.floor(m.convSeq);
    }
  }
  return best;
}

export function dispatchMonotonicMarkRead(convId: number, seq: number): boolean {
  if (!Number.isSafeInteger(convId) || convId <= 0) return false;
  const targetSeq = Number.isFinite(seq) ? Math.floor(seq) : 0;
  if (targetSeq <= 0) return false;
  const prev = lastMarkedReadSeqByConv.get(convId) ?? 0;
  if (targetSeq <= prev) return false;
  lastMarkedReadSeqByConv.set(convId, targetSeq);
  void updateConversationRpc(convId, { markReadSeq: targetSeq }).catch(() => {
    if (lastMarkedReadSeqByConv.get(convId) === targetSeq) {
      if (prev > 0) lastMarkedReadSeqByConv.set(convId, prev);
      else lastMarkedReadSeqByConv.delete(convId);
    }
  });
  return true;
}

export async function dissolveConversationRpc(convId: number): Promise<void> {
  await rpcClient.call('chat.conv.dissolve', { id: convId, conv_id: convId });
}

export async function cancelActiveTurnRpc(
  convId: number,
  botId: number,
  turnId: number,
  turnUid = '',
  botUid = '',
): Promise<Record<string, unknown> | null> {
  const params: Record<string, unknown> = { conv_id: convId, bot_id: botId };
  if (turnId > 0) params.turn_id = turnId;
  if (turnUid.trim()) params.turn_uid = turnUid.trim();
  if (botUid.trim()) params.bot_uid = botUid.trim();
  const res = await rpcClient.call<Record<string, unknown>>('agent.turn.cancel', params);
  return res && typeof res === 'object' ? res : null;
}

export function computeSendBaseline(list: readonly ChatMessage[]): {
  baselineMsgId: number;
  baselineConvSeq: number;
} {
  let baselineMsgId = 0;
  let baselineConvSeq = 0;
  for (const m of list) {
    if (m.id > baselineMsgId) baselineMsgId = m.id;
    if (m.convSeq > baselineConvSeq) baselineConvSeq = m.convSeq;
  }
  return { baselineMsgId, baselineConvSeq };
}

export function resolveTargetBotIdForSend(
  convMembers: readonly number[],
  opts?: { botId?: number; senderType?: 'human' | 'bot'; senderBotId?: number },
): number {
  if (opts?.senderType === 'bot' && opts.senderBotId) {
    return opts.botId && opts.botId !== opts.senderBotId
      ? opts.botId
      : (convMembers.find((id) => id !== opts.senderBotId) ?? 0);
  }
  return opts?.botId || convMembers[0] || 0;
}

export function findExistingMessageForPush(
  existingList: readonly ChatMessage[],
  rawMsg: Record<string, unknown>,
  msgId: number,
  convSeq: number,
): ChatMessage | undefined {
  const uid = cleanIdentity(rawMsg.msgUid ?? rawMsg.msg_uid);
  const cid = cleanIdentity(rawMsg.clientMsgId ?? rawMsg.client_msg_id);
  return existingList.find((m) => matchesMessageKey(m, uid, cid)) ??
    existingList.find((m) => !hasConflictingPositiveIds(m.id, msgId) &&
      ((msgId > 0 && m.id === msgId) || (convSeq > 0 && m.convSeq === convSeq)));
}

export function isStaleAssistantForOptimistic(
  normalized: ChatMessage,
  curStream: TurnStreamState | null | undefined,
): boolean {
  if (!curStream?.optimistic) return false;
  return Boolean(
    (curStream.baselineConvSeq && normalized.convSeq > 0 && normalized.convSeq <= curStream.baselineConvSeq) ||
      (curStream.baselineMsgId && normalized.id > 0 && normalized.id <= curStream.baselineMsgId),
  );
}

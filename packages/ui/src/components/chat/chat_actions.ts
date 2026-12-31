import { SvelteMap } from 'svelte/reactivity';
import type { VendorId } from '@botflow/core/protocol';
import { buildLiveVendorCatalogForDevice } from '../../bindings/catalog.svelte';
import { chatStore, type MessageDeliveryMode } from '../../bindings/chat.svelte';
import { clusterStore } from '../../bindings/cluster.svelte';
import { draftsStore, resolveConfirmedExecutorDeviceId } from '../../bindings/drafts.svelte';
import { streamStore } from '../../bindings/stream.svelte';
import { workspaceStore, type BotItem } from '../../bindings/workspace.svelte';
import {
  draftAttachmentFromComposerItem,
  uploadPendingDraftAttachments,
} from './attachment_uploader';
import { buildConvTimeline, type ChatTimelineMsg } from './chat_timeline_merge';
import type { ComposerAttachmentItem } from './composer_attachments';
import {
  normalizeComposerServiceTier,
  normalizeModelTierSelection,
  type CodexServiceTier,
} from './composer_selection';

export interface SendChatPayload {
  projId?: number;
  convId: number;
  botId?: number;
  senderType?: 'human' | 'bot';
  senderBotId?: number;
  senderName?: string;
  replyToMsgId?: number;
  text: string;
  vendor: VendorId;
  model: string;
  tier: string;
  deliveryMode?: MessageDeliveryMode;
  attachments?: readonly ComposerAttachmentItem[];
  adoptOptimistic?: boolean;
}

/**
 * Pure in-memory reactive message reactions store (zero localStorage).
 */
const reactionsByMsg = new SvelteMap<number, Record<string, number>>();

export function getMsgReactions(msgId: number): Record<string, number> {
  return reactionsByMsg.get(msgId) ?? {};
}

export function toggleMsgReaction(msgId: number, reactionId: string): void {
  const prev = reactionsByMsg.get(msgId) ?? {};
  const nextCount = (prev[reactionId] ?? 0) > 0 ? 0 : 1;
  const next: Record<string, number> = { ...prev };
  if (nextCount === 0) delete next[reactionId];
  else next[reactionId] = nextCount;
  reactionsByMsg.set(msgId, next);
}

export function isConfirmedLocalExecutionBot(bot: BotItem | null | undefined): boolean {
  const execId = resolveConfirmedExecutorDeviceId(bot);
  if (!execId) return false;
  const node = clusterStore.nodes.find((n) => n.deviceId === execId);
  if (node) return node.isLocal === true;
  const localId = (clusterStore.status.localDeviceId ?? '').trim();
  return localId.length > 0 && execId === localId;
}

export function isRemoteExecutionBot(bot: BotItem | null | undefined): boolean {
  return !isConfirmedLocalExecutionBot(bot);
}

export function isConfirmedRemoteExecutionBot(bot: BotItem | null | undefined): boolean {
  const execId = resolveConfirmedExecutorDeviceId(bot);
  return execId.length > 0 && !isConfirmedLocalExecutionBot(bot);
}

export function isExecDeviceOfflineBot(bot: BotItem | null | undefined): boolean {
  if (!bot?.execDeviceId) return false;
  const node = clusterStore.nodes.find((n) => n.deviceId === bot.execDeviceId);
  return node ? !node.online : false;
}

export function buildCombinedConvMessages(
  convId: number,
  _fallbackBotId?: number,
): ChatTimelineMsg[] {
  return buildConvTimeline(
    chatStore.getMessages(convId),
    streamStore.get(convId),
  );
}

export const DEFAULT_HISTORY_REUSE_TTL_MS = 15_000;
const lastLoadedAtByConv = new Map<number, number>();
const inFlightHistoryLoads = new Map<number, Promise<void>>();

chatStore.onHistoryCacheInvalidate((evicted) => {
  if (evicted === 'all') {
    lastLoadedAtByConv.clear();
  } else {
    for (const id of evicted) lastLoadedAtByConv.delete(id);
  }
});

export async function loadConvHistory(
  convId: number,
  opts?: { force?: boolean; ttlMs?: number; limit?: number },
): Promise<void> {
  if (!convId || convId <= 0) return;
  const force = opts?.force === true;
  const ttlMs = opts?.ttlMs ?? 0;
  const limit = opts?.limit ?? 100;
  if (!force && ttlMs > 0 && chatStore.hasCachedHistory(convId)) {
    const loadedAt = lastLoadedAtByConv.get(convId);
    if (loadedAt !== undefined && Date.now() - loadedAt < ttlMs) return;
  }
  const pending = inFlightHistoryLoads.get(convId);
  if (pending && !force) return pending;

  const task = (async (): Promise<void> => {
    try {
      await chatStore.loadHistory(convId, limit);
      lastLoadedAtByConv.set(convId, Date.now());
    } catch (err) {
      // Disconnected or offline unit-test environment ignores history fetch.
      void err;
    }
  })();

  const tracked = task.finally(() => {
    if (inFlightHistoryLoads.get(convId) === tracked) {
      inFlightHistoryLoads.delete(convId);
    }
  });
  inFlightHistoryLoads.set(convId, tracked);
  return tracked;
}

function resolveBotModelSelectionDiff(
  bot: BotItem | null | undefined,
  sel: {
    vendor: VendorId;
    model: string;
    tier: string;
    permMode?: string;
    serviceTier?: CodexServiceTier;
  },
): {
  changed: boolean;
  botId: number;
  vendor: VendorId;
  model: string;
  reasoningTier: string;
  permMode: string;
  serviceTier: CodexServiceTier;
} | null {
  if (!bot) return null;
  const full = workspaceStore.getBot(bot.id) ?? bot;
  const meta = buildLiveVendorCatalogForDevice(full.execDeviceId).find((v) => v.id === sel.vendor) ?? null;
  const norm = normalizeModelTierSelection({
    vendor: sel.vendor,
    model: sel.model,
    tier: sel.tier,
    meta,
  });
  const nextPerm = sel.permMode ?? full.permMode;
  const nextSvcTier = normalizeComposerServiceTier(
    sel.vendor,
    sel.serviceTier !== undefined ? sel.serviceTier : full.serviceTier,
  );
  const changed = !(
    full.vendor === sel.vendor &&
    full.model === norm.model &&
    full.reasoningTier === norm.tier &&
    full.permMode === nextPerm &&
    (full.serviceTier ?? '') === nextSvcTier
  );
  return {
    changed,
    botId: bot.id,
    vendor: sel.vendor,
    model: norm.model,
    reasoningTier: norm.tier,
    permMode: nextPerm,
    serviceTier: nextSvcTier,
  };
}

export function hasBotModelSelectionChanges(
  bot: BotItem | null | undefined,
  sel: {
    vendor: VendorId;
    model: string;
    tier: string;
    permMode?: string;
    serviceTier?: CodexServiceTier;
  },
): boolean {
  return resolveBotModelSelectionDiff(bot, sel)?.changed === true;
}

export async function syncBotModelSelection(
  bot: BotItem | null | undefined,
  sel: {
    vendor: VendorId;
    model: string;
    tier: string;
    permMode?: string;
    serviceTier?: CodexServiceTier;
  },
): Promise<void> {
  const diff = resolveBotModelSelectionDiff(bot, sel);
  if (!diff || !diff.changed) return;
  await workspaceStore.updateBot(diff.botId, {
    vendor: diff.vendor,
    model: diff.model,
    reasoningTier: diff.reasoningTier,
    permMode: diff.permMode,
    serviceTier: diff.serviceTier,
  });
}

export async function sendConvMessage(payload: SendChatPayload): Promise<void> {
  const projId = payload.projId || workspaceStore.projects[0]?.id || 1;
  const workDir = workspaceStore.getProject(projId)?.workspacePath ?? '';
  const draft = draftsStore.get(payload.convId);

  const allDraftAtts = [...draft.attachments];
  if (payload.attachments && payload.attachments.length > 0) {
    const existingIds = new Set(allDraftAtts.map((a) => a.id));
    for (const item of payload.attachments) {
      if (!existingIds.has(item.id)) {
        allDraftAtts.push(await draftAttachmentFromComposerItem(item));
      }
    }
  }

  const trimmed = payload.text.trim();
  const slashMatch =
    allDraftAtts.length === 0 ? /^\/([a-zA-Z0-9_-]+)(?:\s+([\s\S]*))?$/.exec(trimmed) : null;
  if (slashMatch) {
    await chatStore.execSlashCommand({
      projId,
      convId: payload.convId,
      botId: payload.botId ?? 0,
      cmd: slashMatch[1]!,
      args: slashMatch[2] ?? '',
    });
    return;
  }

  const targetBot = payload.botId ? workspaceStore.getBot(payload.botId) : null;
  const confirmedExecDeviceId = resolveConfirmedExecutorDeviceId(targetBot);
  const connectedPrimaryDeviceId = (clusterStore.status.primaryDeviceId ?? '').trim();
  const savedAttachments =
    allDraftAtts.length > 0
      ? await uploadPendingDraftAttachments({
          projId,
          convId: payload.convId,
          workDir,
          attachments: allDraftAtts,
          ...(payload.botId ? { botId: payload.botId } : {}),
          ...(targetBot?.botUid ? { botUid: targetBot.botUid } : {}),
          ...(confirmedExecDeviceId ? { targetDeviceId: confirmedExecDeviceId } : {}),
          confirmedExecDeviceId,
          connectedPrimaryDeviceId,
          remoteExecution: isRemoteExecutionBot(targetBot),
        })
      : [];

  await chatStore.sendMessage(payload.convId, payload.text, {
    botId: payload.botId || undefined,
    ...(payload.senderType ? { senderType: payload.senderType } : {}),
    ...(payload.senderBotId ? { senderBotId: payload.senderBotId } : {}),
    ...(payload.senderName ? { senderName: payload.senderName } : {}),
    replyToMsgId: payload.replyToMsgId,
    ...(payload.deliveryMode ? { deliveryMode: payload.deliveryMode } : {}),
    ...(payload.adoptOptimistic ? { adoptOptimistic: true } : {}),
    attachments:
      savedAttachments.length > 0
        ? (savedAttachments as unknown as Array<Record<string, unknown>>)
        : undefined,
  });
}

import type { DraftAttachment } from '../../bindings/drafts.svelte';
import { getAttachmentPreviewUrl, inferAttachmentKind, type MsgAttachmentView } from './composer_attachments';

export function buildDraftAttachmentViews(attachments: readonly DraftAttachment[]): MsgAttachmentView[] {
  return attachments.map((att) => {
    const previewUrl =
      getAttachmentPreviewUrl(att.id) ??
      (att.dataBase64 && att.mime.toLowerCase().startsWith('image/')
        ? `data:${att.mime};base64,${att.dataBase64}`
        : undefined);
    return {
      id: att.id,
      name: att.name,
      ...(att.localPath ? { path: att.localPath } : {}),
      mime: att.mime,
      size: att.sizeBytes,
      kind: inferAttachmentKind(att.mime, att.name),
      ...(att.deliveryMode ? { deliveryMode: att.deliveryMode } : {}),
      ...(att.thumbUrl ? { thumbUrl: att.thumbUrl } : {}),
      ...(previewUrl ? { previewUrl } : {}),
    };
  });
}

export function extractSlashPrefix(draftText: string): string | null {
  const match = /(?:^|\s)\/([a-zA-Z0-9_-]*)$/.exec(draftText);
  return match ? match[1]!.toLowerCase() : null;
}

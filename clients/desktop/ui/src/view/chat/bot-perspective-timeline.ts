import type { ConvMemberInfo, ConversationItem } from '../../stores/chat.svelte';
import { workspaceStore, type BotItem } from '../../stores/workspace.svelte';
import type { ChatTimelineMsg } from './chat-timeline-merge';

export interface UnifiedTimelineEntry {
  msg: ChatTimelineMsg;
  anchorMs: number;
  hasIdRank: 0 | 1;
  idOrMax: number;
  convId: number;
  intraIdx: number;
}

export interface BotPerspectiveBadge {
  label: string;
  crossProjectName?: string;
}

function isBotToBot(conv: ConversationItem | null | undefined): boolean {
  if (!conv || conv.isGroup) return false;
  if (conv.kind === 'dm_bot') return true;
  return conv.memberBotIds.length >= 2;
}

function isHumanToBot(conv: ConversationItem | null | undefined): boolean {
  if (!conv) return false;
  return !conv.isGroup && !isBotToBot(conv);
}

/**
 * Pure scalar 5-tuple strict weak ordering comparator for unified Bot timelines.
 * Guarantees transitivity across arbitrary cross-conversation triplets and places
 * persisted messages (id > 0) ahead of same-millisecond synthetic placeholders (id <= 0).
 */
export function compareUnifiedTimelineEntry(
  a: UnifiedTimelineEntry,
  b: UnifiedTimelineEntry,
): number {
  if (a.anchorMs !== b.anchorMs) return a.anchorMs - b.anchorMs;
  if (a.hasIdRank !== b.hasIdRank) return a.hasIdRank - b.hasIdRank;
  if (a.idOrMax !== b.idOrMax) return a.idOrMax - b.idOrMax;
  if (a.convId !== b.convId) return a.convId - b.convId;
  return a.intraIdx - b.intraIdx;
}

/**
 * Merges per-conversation timelines (each already ordered & BF-653 steered-anchored)
 * into a single global Bot-perspective timeline using monotonic prefix anchor timestamps
 * and a strictly transitive 5-tuple comparator.
 */
export function buildUnifiedBotTimeline(
  convTimelines: readonly (readonly ChatTimelineMsg[])[],
): ChatTimelineMsg[] {
  if (convTimelines.length === 0) return [];
  if (convTimelines.length === 1) return [...convTimelines[0]!];

  const entries: UnifiedTimelineEntry[] = [];
  for (const msgs of convTimelines) {
    let prevAnchorMs = 0;
    let prevHasIdRank: 0 | 1 = 0;
    let prevIdOrMax = 0;
    for (let i = 0; i < msgs.length; i += 1) {
      const m = msgs[i]!;
      const rawMs =
        m.createdAtMs > 0
          ? m.createdAtMs
          : m.startedAt && m.startedAt > 0
            ? m.startedAt
            : i > 0
              ? prevAnchorMs < Number.MAX_SAFE_INTEGER
                ? prevAnchorMs + 1
                : prevAnchorMs
              : Number.MAX_SAFE_INTEGER;
      const hasIdRank: 0 | 1 = m.id > 0 ? 0 : 1;
      const idOrMax = m.id > 0 ? m.id : Number.MAX_SAFE_INTEGER;
      let anchorMs: number;
      if (i === 0) {
        anchorMs = rawMs;
      } else if (rawMs > prevAnchorMs) {
        anchorMs = rawMs;
      } else {
        // Preserve intra-conversation order (e.g. BF-653 re-anchored streaming row below steered user
        // or QUEUED user below synthetic stream) without violating scalar tuple transitivity.
        const wouldInvert =
          hasIdRank < prevHasIdRank || (hasIdRank === prevHasIdRank && idOrMax < prevIdOrMax);
        anchorMs =
          wouldInvert && prevAnchorMs < Number.MAX_SAFE_INTEGER ? prevAnchorMs + 1 : prevAnchorMs;
      }
      entries.push({
        msg: m,
        anchorMs,
        hasIdRank,
        idOrMax,
        convId: m.convId,
        intraIdx: i,
      });
      prevAnchorMs = anchorMs;
      prevHasIdRank = hasIdRank;
      prevIdOrMax = idOrMax;
    }
  }
  entries.sort(compareUnifiedTimelineEntry);
  return entries.map((e) => e.msg);
}

/**
 * Selects up to `maxCount` conversations at the oldest visible boundary of a unified
 * Bot timeline that still have unloaded older history.
 */
export function pickOldestLoadMoreConvIds(
  botConvs: readonly ConversationItem[],
  combinedMessages: readonly Pick<ChatTimelineMsg, 'convId'>[],
  hasMoreFn: (convId: number) => boolean,
  maxCount = 2,
): number[] {
  const cap = Math.max(1, maxCount);
  const eligible = botConvs.filter((c) => hasMoreFn(c.id));
  if (eligible.length === 0) return [];
  const eligibleSet = new Set(eligible.map((c) => c.id));
  const picked: number[] = [];
  const pickedSet = new Set<number>();

  for (const m of combinedMessages) {
    if (eligibleSet.has(m.convId) && !pickedSet.has(m.convId)) {
      picked.push(m.convId);
      pickedSet.add(m.convId);
      if (picked.length >= cap) return picked;
    }
  }

  const remaining = eligible
    .filter((c) => !pickedSet.has(c.id))
    .sort((a, b) => (a.lastMsgMs ?? 0) - (b.lastMsgMs ?? 0) || a.id - b.id);
  for (const c of remaining) {
    picked.push(c.id);
    if (picked.length >= cap) break;
  }
  return picked;
}

export function findConvMember(
  conv: ConversationItem | null | undefined,
  botId: number | undefined,
): ConvMemberInfo | null {
  if (!conv?.members || !botId || botId <= 0) return null;
  return conv.members.find((m) => m.botId === botId) ?? null;
}

export function resolveConvPeerMember(
  conv: ConversationItem | null | undefined,
  anchorBotId: number | null | undefined,
): ConvMemberInfo | null {
  if (!conv?.members || conv.members.length === 0) return null;
  if (anchorBotId && anchorBotId > 0) {
    return conv.members.find((m) => m.botId !== anchorBotId) ?? null;
  }
  return conv.members[0] ?? null;
}

export function resolveCrossProjectSenderName(
  botId: number | undefined,
  conv: ConversationItem | null | undefined,
  rawSenderName?: string,
): string {
  const cleanRaw = rawSenderName?.trim() ?? '';
  if (cleanRaw && cleanRaw !== 'Bot') return cleanRaw;
  if (botId && botId > 0) {
    const wsName = workspaceStore.getBot(botId)?.name?.trim();
    if (wsName) return wsName;
    const memberName = findConvMember(conv, botId)?.name?.trim();
    if (memberName) return memberName;
  }
  return cleanRaw || 'Bot';
}

export function resolveBotPerspectiveBadge(opts: {
  srcConv: ConversationItem | null | undefined;
  anchorBot: BotItem | null;
  alignRight: boolean;
  isEn?: boolean;
}): BotPerspectiveBadge | undefined {
  const { srcConv, anchorBot, alignRight, isEn = false } = opts;
  if (!srcConv) return undefined;

  let targetName = srcConv.title;
  let crossProjectName: string | undefined;

  if (srcConv.isGroup) {
    targetName = srcConv.title || (isEn ? 'Group' : '群聊');
  } else if (isBotToBot(srcConv) && anchorBot) {
    const peerId = srcConv.memberBotIds.find((id) => id !== anchorBot.id);
    const peerBot = peerId ? workspaceStore.getBot(peerId) : null;
    const peerMember =
      (peerId ? findConvMember(srcConv, peerId) : null) ??
      resolveConvPeerMember(srcConv, anchorBot.id);
    targetName = peerBot?.name || peerMember?.name || srcConv.title;
    if (srcConv.crossProject || peerMember?.crossProject) {
      const projLabel = peerMember?.projName?.trim();
      if (projLabel) crossProjectName = projLabel;
    }
  } else if (isHumanToBot(srcConv)) {
    targetName = isEn ? 'Me' : '我';
  }

  const label = alignRight
    ? isEn
      ? `Reply to ${targetName}`
      : `回复 给 ${targetName}`
    : isEn
      ? `From ${targetName}`
      : `来自 ${targetName}`;

  return {
    label,
    ...(crossProjectName ? { crossProjectName } : {}),
  };
}

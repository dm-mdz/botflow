/**
 * ChatPane hydration & stream-resume orchestration helpers.
 * Extracted from ChatPane.svelte to keep ChatPane <= 400L (BF-ARCH-05).
 */
import { chatStore, type ConversationItem } from '../../bindings/chat.svelte';
import { isBotPresenceBusy, presenceStore } from '../../bindings/presence.svelte';
import { HEARTBEAT_RESUME_COOLDOWN_MS, streamStore } from '../../bindings/stream.svelte';
import {
  isInConnectingGraceWindow,
  tryAcquireThrottledConvWindow,
} from '../../bindings/stream_turn_helpers';
import type { BotItem } from '../../bindings/workspace.svelte';
import { selectBotPerspectiveResumeTargets } from './bot_perspective_hydrator';
import {
  exportTranscriptArtifact,
  formatTranscriptHtml,
  formatTranscriptMarkdown,
  isHandoffTimelineMsg,
  isTurnTraceTimelineMsg,
} from './chat_pane_controller';
import type { ChatTimelineMsg } from './chat_timeline_merge';
import * as ca from './chat_actions';

export interface HydrateResumeConvOptions {
  convId: number;
  botBusyOrRemote: boolean;
  allowEnterProbe: boolean;
  enterResumeProbeAt: Map<number, number>;
}

export function hydrateOrResumeVisibleConv(opts: HydrateResumeConvOptions): void {
  const { convId: cid, botBusyOrRemote, allowEnterProbe, enterResumeProbeAt } = opts;
  const localStream = streamStore.getHot(cid);
  const needsHydrate = Boolean(
    localStream?.lightweightOnly || localStream?.needsHydrate || localStream?.backgroundDeferred,
  );
  if (!localStream?.active && localStream?.needsHydrate) {
    chatStore.clearStreamingPlaceholder(cid);
    void ca.loadConvHistory(cid, { force: true }).finally(() => streamStore.markHydrated(cid));
    return;
  }
  if (needsHydrate) {
    void streamStore.resumeActiveStreams(cid, { dedup: true }).then((updated) => {
      const latest = streamStore.getHot(cid);
      if (
        (updated === 0 || !latest?.active) &&
        !isInConnectingGraceWindow(latest, botBusyOrRemote, Date.now())
      ) {
        chatStore.clearStreamingPlaceholder(cid);
      }
      return ca.loadConvHistory(cid, { force: true }).finally(() => streamStore.markHydrated(cid));
    });
    return;
  }
  if (
    allowEnterProbe &&
    botBusyOrRemote &&
    !localStream?.active &&
    tryAcquireThrottledConvWindow(enterResumeProbeAt, cid, Date.now(), HEARTBEAT_RESUME_COOLDOWN_MS)
  ) {
    void streamStore.resumeActiveStreams(cid, { dedup: true });
  }
}

export interface RunEnterResumeProbeOptions {
  perspective: 'dialog' | 'bot' | 'session';
  activePerspectiveBot: BotItem | null;
  primaryBot: BotItem | null;
  effectiveConvId: number;
  botConvIdsKey: string;
  activeBotSendTargets: readonly ConversationItem[];
  lastEnterProbeKey: string;
  enterResumeProbeAt: Map<number, number>;
}

export function runChatEnterResumeProbe(opts: RunEnterResumeProbeOptions): string {
  if (opts.perspective === 'bot' && opts.activePerspectiveBot) {
    const probeKey = `bot:${opts.activePerspectiveBot.id}:${opts.botConvIdsKey}`;
    const allowEnterProbe = probeKey !== opts.lastEnterProbeKey;
    const presence = presenceStore.get(opts.activePerspectiveBot.id);
    const botBusyOrRemote =
      isBotPresenceBusy(presence.state) || ca.isConfirmedRemoteExecutionBot(opts.activePerspectiveBot);
    const targets = selectBotPerspectiveResumeTargets(opts.activeBotSendTargets, {
      effectiveConvId: opts.effectiveConvId,
      presenceActiveConvId: presence.activeConvId,
      getHotStream: (cid) => streamStore.getHot(cid),
    });
    for (const cid of targets) {
      hydrateOrResumeVisibleConv({
        convId: cid,
        botBusyOrRemote,
        allowEnterProbe,
        enterResumeProbeAt: opts.enterResumeProbeAt,
      });
    }
    return probeKey;
  }
  if (opts.effectiveConvId <= 0) return '';
  const probeKey = `${opts.perspective}:${opts.effectiveConvId}:${opts.primaryBot?.id ?? 0}`;
  const allowEnterProbe = probeKey !== opts.lastEnterProbeKey;
  const botBusyOrRemote = Boolean(
    opts.primaryBot &&
      (isBotPresenceBusy(presenceStore.get(opts.primaryBot.id).state) ||
        ca.isConfirmedRemoteExecutionBot(opts.primaryBot)),
  );
  hydrateOrResumeVisibleConv({
    convId: opts.effectiveConvId,
    botBusyOrRemote,
    allowEnterProbe,
    enterResumeProbeAt: opts.enterResumeProbeAt,
  });
  return probeKey;
}

export function resolveVisibleSelfHealConvId(opts: {
  isPaneVisible: boolean;
  isDocumentHidden: boolean;
  perspective: 'dialog' | 'bot' | 'session';
  activePerspectiveBotId: number | null;
  renderedVisibleConvIds: ReadonlySet<number>;
  effectiveConvId: number;
  firstBotTargetConvId: number;
}): number {
  if (!opts.isPaneVisible || opts.isDocumentHidden) return 0;
  if (opts.perspective === 'bot' && opts.activePerspectiveBotId) {
    const activeCid = presenceStore.get(opts.activePerspectiveBotId).activeConvId ?? 0;
    if (activeCid > 0 && opts.renderedVisibleConvIds.has(activeCid)) return activeCid;
    return opts.effectiveConvId > 0 ? opts.effectiveConvId : opts.firstBotTargetConvId;
  }
  return opts.effectiveConvId > 0 ? opts.effectiveConvId : 0;
}

export function findLatestAssistantTimelineKey(items: readonly ChatTimelineMsg[]): string {
  for (let i = items.length - 1; i >= 0; i -= 1) {
    const m = items[i]!;
    if (m.senderRole !== 'assistant') continue;
    if (isTurnTraceTimelineMsg(m) || isHandoffTimelineMsg(m)) continue;
    return m.key;
  }
  return '';
}

export async function exportChatPaneTranscript(opts: {
  format: 'Markdown' | 'HTML';
  effectiveConvId: number;
  convTitle?: string;
  botName?: string;
  messages: readonly ChatTimelineMsg[];
  tr: (k: string, vars?: Record<string, string | number>) => string;
}): Promise<string> {
  const title = (opts.convTitle || opts.botName || `chat-${opts.effectiveConvId}`).trim();
  const slug =
    title.replace(/[\\/:*?"<>|\s]+/g, '-').replace(/^-+|-+$/g, '').slice(0, 48) ||
    `chat-${opts.effectiveConvId}`;
  const isMd = opts.format === 'Markdown';
  const content = isMd
    ? formatTranscriptMarkdown(title, opts.messages, opts.botName ?? 'Bot')
    : formatTranscriptHtml(title, opts.messages, opts.botName ?? 'Bot');
  return exportTranscriptArtifact({
    filename: `${slug}.${isMd ? 'md' : 'html'}`,
    content,
    mimeType: isMd ? 'text/markdown;charset=utf-8' : 'text/html;charset=utf-8',
    format: opts.format,
    tr: opts.tr,
  });
}

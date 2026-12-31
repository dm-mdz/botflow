import { findExistingBotConvId, openOrCreateBotConv } from './app_actions';
import { chatStore, isStrictDmHumanConv } from '../bindings/chat.svelte';
import type { BotItem, ProjectItem } from '../bindings/workspace.svelte';

let openReqSeq = 0;

export interface OpenCompactBotDmParams {
  proj: ProjectItem;
  bot?: BotItem;
  onSelectProject: (projId: number) => void;
  onOpenChat: (convId: number, projId: number, botId?: number) => void;
}

function scheduleDeferredConvRefresh(projId: number): void {
  const run = (): void => {
    void chatStore.loadConversations(projId).catch(() => undefined);
  };
  if (typeof globalThis.requestAnimationFrame === 'function') {
    globalThis.requestAnimationFrame(() => {
      queueMicrotask(run);
    });
    return;
  }
  queueMicrotask(run);
}

/**
 * BF-1119: Synchronously resolves a bot's direct human conversation ID from local stores
 * so TaskBoard -> Chat entry avoids serial `onSelectProject` + `await openOrCreateBotConv` waterfall.
 */
export function resolveFastBotDmConvId(projId: number, bot?: BotItem): number {
  if (!bot || bot.id <= 0) return 0;
  const existing = findExistingBotConvId(projId, bot.id);
  if (existing && existing > 0) return existing;
  if (bot.dmConvId && bot.dmConvId > 0) {
    const conv = chatStore.getConversation(bot.dmConvId);
    if (!conv || isStrictDmHumanConv(conv, projId, bot.id)) {
      return bot.dmConvId;
    }
  }
  return 0;
}

export async function openCompactBotDmFast(params: OpenCompactBotDmParams): Promise<void> {
  const mySeq = ++openReqSeq;
  const { proj, bot, onSelectProject, onOpenChat } = params;
  if (!bot) {
    onSelectProject(proj.id);
    return;
  }
  const fastId = resolveFastBotDmConvId(proj.id, bot);
  if (fastId > 0) {
    onOpenChat(fastId, proj.id, bot.id);
    if (!chatStore.getConversation(fastId)) {
      scheduleDeferredConvRefresh(proj.id);
    }
    return;
  }
  onSelectProject(proj.id);
  try {
    const convId = await openOrCreateBotConv(proj.id, bot);
    if (mySeq !== openReqSeq) return;
    if (convId > 0) onOpenChat(convId, proj.id, bot.id);
  } catch (err) {
    void err;
  }
}

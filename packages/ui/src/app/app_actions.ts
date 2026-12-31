import { clientDiagRing } from '../lib/client_diag_ring';
import { hostBridge } from '../rpc/host_bridge';
import { chatStore, isStrictDmHumanConv } from '../bindings/chat.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { todosStore } from '../bindings/todos.svelte';
import { workspaceStore, type BotItem } from '../bindings/workspace.svelte';

export function findExistingBotConvId(projId: number, botId: number, excludeConvId = 0): number | null {
  const convs = chatStore.conversationsByProject(projId, false);
  const strict = convs.find((c) => c.id !== excludeConvId && isStrictDmHumanConv(c, projId, botId));
  if (strict) return strict.id;
  const bot = workspaceStore.getBot(botId);
  if (bot?.dmConvId && bot.dmConvId > 0 && bot.dmConvId !== excludeConvId) {
    const hinted = chatStore.getConversation(bot.dmConvId);
    if (!hinted || isStrictDmHumanConv(hinted, projId, botId)) return bot.dmConvId;
  }
  return null;
}

export async function openOrCreateBotConv(
  projId: number,
  bot: BotItem,
  opts?: { excludeConvId?: number },
): Promise<number> {
  const excludeConvId = opts?.excludeConvId ?? 0;
  const localId = findExistingBotConvId(projId, bot.id, excludeConvId);
  if (localId && localId > 0) {
    clientDiagRing.record('CLI_PUSH', 6, 'DM_HUMAN_ENSURED', {
      proj: projId,
      bot: bot.id,
      conv: localId,
      src: 'local',
    });
    return localId;
  }

  // BF-676: Always invoke chat.conv.list FIRST so Primary lazily self-heals dm_human without duplicate INSERT.
  await chatStore.loadConversations(projId).catch(() => []);
  const healedId = findExistingBotConvId(projId, bot.id, excludeConvId);
  if (healedId && healedId > 0) {
    clientDiagRing.record('CLI_PUSH', 6, 'DM_HUMAN_ENSURED', {
      proj: projId,
      bot: bot.id,
      conv: healedId,
      src: 'list_heal',
    });
    return healedId;
  }

  try {
    const created = await chatStore.createConversation({
      projId,
      title: bot.name,
      isGroup: false,
      memberBotIds: [bot.id],
    });
    if (created.id > 0) {
      clientDiagRing.record('CLI_PUSH', 6, 'DM_HUMAN_ENSURED', {
        proj: projId,
        bot: bot.id,
        conv: created.id,
        src: 'created',
      });
      return created.id;
    }
  } catch (err) {
    // Offline / disconnected: never fall back to dm_bot or raw bot.id.
    void err;
  }

  return 0;
}

export async function answerPendingTodo(todoId: string | number, action: string): Promise<void> {
  const mapped: 'allow_once' | 'allow_always' | 'deny' | 'hand_back' =
    action === 'allow' || action === 'allow_once'
      ? 'allow_once'
      : action === 'allow_always'
        ? 'allow_always'
        : action === 'hand_back'
          ? 'hand_back'
          : 'deny';
  await todosStore.answer(todoId, mapped);
  await workspaceStore.loadSnapshot().catch(() => undefined);
}

export function openExternalSafeUrl(url: string): void {
  void hostBridge.openPathSafe(url);
}

export function handleZoomShortcut(ev: KeyboardEvent): number | null {
  if (!(ev.ctrlKey || ev.metaKey) || ev.altKey) return null;
  if (ev.key === '+' || ev.key === '=' || ev.code === 'NumpadAdd') {
    ev.preventDefault();
    return Math.round(prefsStore.stepZoom(1) * 100);
  }
  if (ev.key === '-' || ev.key === '_' || ev.code === 'NumpadSubtract') {
    ev.preventDefault();
    return Math.round(prefsStore.stepZoom(-1) * 100);
  }
  if (ev.key === '0' || ev.code === 'Numpad0') {
    ev.preventDefault();
    return Math.round(prefsStore.resetZoom() * 100);
  }
  return null;
}

export const handleFontSizeShortcut = handleZoomShortcut;

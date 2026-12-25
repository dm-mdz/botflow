import { untrack } from 'svelte';
import { resolveBotStatusDisplay, resolveUnifiedTurnPhaseLabel } from '../../lib/bot-status';
import { chatStore } from '../../stores/chat.svelte';
import { presenceStore } from '../../stores/presence.svelte';
import { streamStore, type TurnStreamState } from '../../stores/stream.svelte';
import { tasksStore, type TaskDecision, type TaskItem } from '../../stores/tasks.svelte';
import { workspaceStore, type BotItem } from '../../stores/workspace.svelte';

export type HomeTaskFilter = 'active' | 'running' | 'review' | 'pending' | 'done';

export interface LiveRunningEntry {
  key: string;
  kind: 'task' | 'stream';
  title: string;
  bot: BotItem | null;
  phaseLabel: string;
  task?: TaskItem;
}

export interface ReviewDecisionEntry {
  key: string;
  kind: 'task' | 'decision';
  title: string;
  bot: BotItem | null;
  meta: string;
  task?: TaskItem;
  decision?: TaskDecision;
}

export interface HomeTaskBoardData {
  running: LiveRunningEntry[];
  review: ReviewDecisionEntry[];
  pending: TaskItem[];
  done: TaskItem[];
}

export const STRIP_MD_CACHE_LIMIT = 256;
const stripMdCache = new Map<string, string>();

export function clearStripMarkdownCache(): void {
  stripMdCache.clear();
}

export function stripMarkdownToPlainText(raw: string): string {
  if (!raw) return '';
  const hit = stripMdCache.get(raw);
  if (hit !== undefined) {
    stripMdCache.delete(raw);
    stripMdCache.set(raw, hit);
    return hit;
  }
  let text = raw
    .replace(/```[^\n]*\n?/g, ' ')
    .replace(/!\[([^\]]*)\]\([^)]*\)/g, '$1')
    .replace(/\[([^\]]+)\]\([^)]*\)/g, '$1')
    .replace(/^\s{0,3}#{1,6}\s+/gm, '')
    .replace(/^\s*>\s?/gm, '')
    .replace(/^\s*(?:[-*+]|\d+\.)\s+/gm, '')
    .replace(/`([^`]*)`/g, '$1')
    .replace(/\*\*([^*]+)\*\*/g, '$1')
    .replace(/~~([^~]+)~~/g, '$1')
    .replace(/(^|[^\w])__([^_]+)__(?=$|[^\w])/g, '$1$2')
    .replace(/(^|[^\w])\*([^*]+)\*(?=$|[^\w])/g, '$1$2')
    .replace(/(^|[^\w])_([^_]+)_(?=$|[^\w])/g, '$1$2');
  text = text
    .replace(/(?:^|\s)[#*`~]+(?=\s|$)/g, ' ')
    .replace(/\*\*|__/g, '')
    .replace(/`/g, '')
    .replace(/\s+/g, ' ')
    .trim();
  stripMdCache.set(raw, text);
  while (stripMdCache.size > STRIP_MD_CACHE_LIMIT) {
    const oldest = stripMdCache.keys().next().value;
    if (oldest === undefined) break;
    stripMdCache.delete(oldest);
  }
  return text;
}

export function formatTurnPhaseSummary(draft: TurnStreamState): string {
  const liveMsg = chatStore.getStreamingMessage(draft.convId, draft.activeMsgId, draft.turnId);
  const hasRunningTool = Boolean(liveMsg?.toolSteps?.some((s) => s.status === 'running'));
  const hasContent = (liveMsg?.content.trim().length ?? 0) > 0;
  return resolveUnifiedTurnPhaseLabel(draft.phase, hasRunningTool, hasContent);
}

export function buildHomeTaskBoardData(projId: number): HomeTaskBoardData {
  const projBots = workspaceStore.botsByProject(projId);
  const botById = new Map<number, BotItem>(projBots.map((b) => [b.id, b]));
  const projTasks = tasksStore.tasks.filter((t) => t.projId === projId);

  const running: LiveRunningEntry[] = [];
  const runningBotIds = new Set<number>();
  const review: ReviewDecisionEntry[] = [];
  const pending: TaskItem[] = [];
  const done: TaskItem[] = [];

  const activeStreams: TurnStreamState[] = [];
  for (const bot of projBots) {
    if (!streamStore.activeBotPhase[bot.id]) continue;
    const cid = streamStore.getActiveConvIdForBot(bot.id);
    if (cid <= 0) continue;
    const hot = untrack(() => streamStore.getHot(cid));
    if (hot?.active) activeStreams.push(hot);
  }

  for (const task of projTasks) {
    const bot = task.assigneeBotId ? (botById.get(task.assigneeBotId) ?? null) : null;
    if (task.status === 'IN_PROGRESS') {
      if (bot) runningBotIds.add(bot.id);
      const liveDraft = bot ? activeStreams.find((d) => d.botId === bot.id) : undefined;
      running.push({
        key: `task:${task.id}`,
        kind: 'task',
        title: stripMarkdownToPlainText(task.title) || task.title,
        bot,
        phaseLabel: liveDraft ? formatTurnPhaseSummary(liveDraft) : '执行中',
        task,
      });
    } else if (task.status === 'REVIEW' || task.status === 'BLOCKED') {
      review.push({
        key: `wait:${task.id}`,
        kind: 'task',
        title: stripMarkdownToPlainText(task.title) || task.title,
        bot,
        meta: task.status === 'BLOCKED' ? '已暂停' : '待验收',
        task,
      });
    } else if (task.status === 'OPEN') {
      pending.push(task);
    } else if (task.status === 'DONE') {
      done.push(task);
    }
  }

  for (const draft of activeStreams) {
    const bot = botById.get(draft.botId) ?? null;
    if (!bot || runningBotIds.has(bot.id)) continue;
    runningBotIds.add(bot.id);
    const liveMsg = chatStore.getStreamingMessage(draft.convId, draft.activeMsgId, draft.turnId);
    const snippet = stripMarkdownToPlainText(liveMsg?.content ?? '');
    const title = snippet
      ? snippet.length > 48
        ? `${snippet.slice(0, 48)}…`
        : snippet
      : `${bot.name} 正在处理对话`;
    running.push({
      key: `stream:${draft.turnUid || draft.turnId || draft.convId}`,
      kind: 'stream',
      title,
      bot,
      phaseLabel: formatTurnPhaseSummary(draft),
    });
  }

  // BF-674 S6: Presence fallback so busy bots without a hydrated Topic 5 stream still appear in Running.
  for (const bot of projBots) {
    if (runningBotIds.has(bot.id)) continue;
    const disp = resolveBotStatusDisplay(bot);
    if (disp.status !== 'busy' && disp.status !== 'thinking') continue;
    runningBotIds.add(bot.id);
    const p = presenceStore.get(bot.id);
    const phaseLabel =
      p.state === 'TOOL_CALLING'
        ? '调用工具'
        : p.state === 'CANCELLING'
          ? '取消中'
          : p.state === 'STREAMING'
            ? '生成中'
            : '思考中';
    running.push({
      key: `presence:${bot.id}`,
      kind: 'stream',
      title: `${bot.name} 正在处理对话`,
      bot,
      phaseLabel,
    });
  }

  for (const dec of tasksStore.decisions) {
    if (dec.projId !== projId || dec.status !== 'OPEN') continue;
    review.push({
      key: `dec:${dec.id}`,
      kind: 'decision',
      title: stripMarkdownToPlainText(dec.question) || dec.question,
      bot: null,
      meta: `待决策 (${dec.options.length} 项)`,
      decision: dec,
    });
  }

  return { running, review, pending, done };
}

export type HomeTaskActionKind = 'start' | 'submit' | 'accept' | 'reject' | 'toggle-pause';

export async function dispatchHomeTaskAction(
  kind: HomeTaskActionKind,
  task: TaskItem,
): Promise<string> {
  if (kind === 'start') {
    await tasksStore.updateTask(task.id, { status: 'IN_PROGRESS' });
    return `已开始「${task.title}」`;
  }
  if (kind === 'submit') {
    await tasksStore.submitTask(task.id);
    return `已提交验收「${task.title}」`;
  }
  if (kind === 'accept') {
    await tasksStore.acceptTask(task.id);
    return `已通过「${task.title}」`;
  }
  if (kind === 'reject') {
    await tasksStore.rejectTask(task.id, '需补充完善');
    return `已驳回「${task.title}」`;
  }
  const isPaused = task.status === 'BLOCKED' || tasksStore.isScopePaused('task', task.id);
  if (isPaused) {
    await tasksStore.resumeScope('task', task.id);
    return `已恢复「${task.title}」`;
  }
  await tasksStore.pauseScope('task', task.id);
  return `已暂停「${task.title}」`;
}

export async function dispatchHomeDecisionAnswer(
  decision: TaskDecision,
  opt: string,
): Promise<string> {
  await tasksStore.answerDecision(decision.decisionUid || String(decision.id), opt, '');
  return `已确认决策：${opt}`;
}

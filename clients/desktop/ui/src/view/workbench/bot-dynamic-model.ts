import { formatDynamicToolStepTitle } from '../../lib/tool-step-title';
import type { ChatMessage, ConversationItem } from '../../stores/chat.svelte';
import type { TurnStreamState } from '../../stores/stream.svelte';
import type { TaskItem, TaskStatus } from '../../stores/tasks.svelte';
import type { TodoItem } from '../../stores/todos.svelte';
import type { BotItem } from '../../stores/workspace.svelte';

export type DynamicPlanStatus = 'running' | 'blocked' | 'pending' | 'done' | 'cancelled';

export interface DynamicPlanTask {
  id: string;
  projId: number;
  title: string;
  stage: string;
  status: DynamicPlanStatus;
  assigneeBotId: number | null;
  updatedAt: number;
}

export interface CurrentTaskProgress {
  done: number;
  total: number;
  pct: number;
}

export interface CurrentTaskView {
  status: DynamicPlanStatus;
  stage: string;
  title: string;
  detail: string | null;
  /** Real done/total denominator from an active plan; null when no bounded plan exists. */
  progress: CurrentTaskProgress | null;
  /** Completed steps in the current turn (only shown without inventing a denominator). */
  completedSteps: number;
  /** Honest status label when no real plan denominator exists. */
  statusSummary: string;
  isLive: boolean;
}

export interface DynamicTaskState {
  currentTask: CurrentTaskView | null;
  /** Steps belonging to the active turn (plan items or live tool calls). */
  turnSteps: DynamicPlanTask[];
  /** True only when turnSteps carries a real bounded plan denominator. */
  hasRealPlanDenominator: boolean;
  /** Formal project/bot tasks from tasksStore. */
  formalTasks: DynamicPlanTask[];
  /** Whether formalTasks reflects project-wide fallback or bot-specific assignment. */
  formalScope: 'project' | 'bot';
  /** Combined list preserved for callers expecting a single array. */
  planTasks: DynamicPlanTask[];
}

export interface BuildDynamicTaskInput {
  projId: number | null;
  bot: BotItem | null;
  isDirector?: boolean;
  isBusy: boolean;
  formalTasks: readonly TaskItem[];
  botFormalTasks?: readonly TaskItem[] | null;
  botFormalTotalCount?: number | null;
  activeStreams: readonly TurnStreamState[];
  pendingTodos: readonly TodoItem[];
  conversations: readonly ConversationItem[];
  listMsgsByConv: (convId: number) => readonly ChatMessage[];
}

export function mapTaskStatus(status: TaskStatus): DynamicPlanStatus {
  switch (status) {
    case 'IN_PROGRESS':
      return 'running';
    case 'BLOCKED':
    case 'REVIEW':
      return 'blocked';
    case 'DONE':
      return 'done';
    case 'REJECTED':
      return 'cancelled';
    default:
      return 'pending';
  }
}

function summarizePrompt(raw: string | undefined): string | null {
  if (!raw) return null;
  const line = raw
    .split(/\r?\n/)
    .map((part) => part.replace(/\s+/g, ' ').trim())
    .find((part) => part.length > 0);
  if (!line) return null;
  return line.length > 72 ? `${line.slice(0, 71)}…` : line;
}

function resolveTurnPromptTitle(
  turn: TurnStreamState,
  listMsgsByConv: (convId: number) => readonly ChatMessage[],
): string | null {
  const history = listMsgsByConv(turn.convId);
  for (let i = history.length - 1; i >= 0; i -= 1) {
    const msg = history[i];
    if (msg?.senderRole === 'user') {
      const title = summarizePrompt(msg.content);
      if (title) return title;
    }
  }
  return null;
}

function resolveLiveMsgForTurn(
  turn: TurnStreamState,
  listMsgsByConv: (convId: number) => readonly ChatMessage[],
): ChatMessage | null {
  const history = listMsgsByConv(turn.convId);
  if (turn.activeMsgId && turn.activeMsgId > 0) {
    const byId = history.find((m) => m.id === turn.activeMsgId);
    if (byId) return byId;
  }
  for (let i = history.length - 1; i >= 0; i -= 1) {
    const m = history[i];
    if (m?.senderRole === 'assistant' && (m.msgStatus === 'streaming' || (turn.turnId > 0 && m.turnId === turn.turnId))) {
      return m;
    }
  }
  return null;
}

function resolvePhaseStage(turn: TurnStreamState, liveMsg: ChatMessage | null): string {
  const tools = liveMsg?.toolSteps ?? [];
  if (tools.some((step) => step.status === 'running')) return '工具执行';
  if ((liveMsg?.thinking && !liveMsg?.content) || turn.phase === 'thinking') return '推理思考';
  if (liveMsg?.content || turn.phase === 'streaming') return '生成回复';
  return '对话执行';
}

function computePlanProgress(plan: TurnStreamState['plan']): CurrentTaskProgress | null {
  const total = plan.length;
  if (total <= 0) return null;
  const done = plan.filter((item) => item.status === 'done').length;
  return {
    done,
    total,
    pct: Math.round((done / total) * 100),
  };
}

function matchesLiveTurn(
  turn: TurnStreamState,
  bot: BotItem | null,
  projId: number | null,
  convMap: ReadonlyMap<number, ConversationItem>,
): boolean {
  if (!turn.active) return false;
  const conv = convMap.get(turn.convId);
  if (bot) {
    if (turn.botId > 0) return turn.botId === bot.id;
    return conv ? conv.memberBotIds.includes(bot.id) : false;
  }
  if (projId) return conv ? conv.projId === projId : true;
  return true;
}

function mapToolStatus(status: string): DynamicPlanStatus {
  if (status === 'done') return 'done';
  if (status === 'error') return 'blocked';
  return 'running';
}

function mapStreamPlanStatus(
  status: TurnStreamState['plan'][number]['status'],
): DynamicPlanStatus {
  if (status === 'done') return 'done';
  if (status === 'in_progress') return 'running';
  return 'pending';
}

function formalStatusSummary(status: DynamicPlanStatus): string {
  switch (status) {
    case 'running':
      return '执行中';
    case 'blocked':
      return '待确认';
    case 'done':
      return '已完成';
    case 'cancelled':
      return '已取消';
    default:
      return '待开始';
  }
}

export function buildDynamicTaskState(input: BuildDynamicTaskInput): DynamicTaskState {
  const { projId, bot, isBusy, formalTasks, activeStreams, pendingTodos, conversations, listMsgsByConv } =
    input;

  const convMap = new Map(conversations.map((c) => [c.id, c]));
  const toDynamicFormal = (t: TaskItem): DynamicPlanTask => ({
    id: `task:${t.id}`,
    projId: t.projId,
    title: t.title,
    stage: t.status === 'REVIEW' ? '待验收' : '任务',
    status: mapTaskStatus(t.status),
    assigneeBotId: t.assigneeBotId,
    updatedAt: t.updatedAtMs,
  });

  const projFormal: DynamicPlanTask[] = (
    projId ? formalTasks.filter((t) => t.projId === projId) : formalTasks
  ).map(toDynamicFormal);

  const { baseFormal, formalScope } = (() => {
    if (!bot || input.isDirector) return { baseFormal: projFormal, formalScope: 'project' as const };
    if (input.botFormalTasks && typeof input.botFormalTotalCount === 'number') {
      return input.botFormalTotalCount >= 2
        ? { baseFormal: input.botFormalTasks.map(toDynamicFormal), formalScope: 'bot' as const }
        : { baseFormal: projFormal, formalScope: 'project' as const };
    }
    const mine = projFormal.filter((t) => t.assigneeBotId === bot.id);
    return mine.length >= 2
      ? { baseFormal: mine, formalScope: 'bot' as const }
      : { baseFormal: projFormal, formalScope: 'project' as const };
  })();

  const liveTurn =
    activeStreams.find((s) => matchesLiveTurn(s, bot, projId, convMap)) ?? null;
  const liveMsg = liveTurn ? resolveLiveMsgForTurn(liveTurn, listMsgsByConv) : null;
  const liveTools = liveMsg?.toolSteps ?? [];

  const hasBotPendingTodo = bot
    ? pendingTodos.some((td) => td.botId === bot.id)
    : pendingTodos.length > 0;

  const turnSteps: DynamicPlanTask[] = [];
  let hasRealPlanDenominator = false;

  if (liveTurn) {
    const turnProjId = projId ?? convMap.get(liveTurn.convId)?.projId ?? bot?.projId ?? 0;
    const assignee = bot?.id ?? (liveTurn.botId > 0 ? liveTurn.botId : null);
    if (liveTurn.plan.length > 0) {
      hasRealPlanDenominator = true;
      for (const item of liveTurn.plan) {
        turnSteps.push({
          id: `live-plan:${liveTurn.turnId}:${item.id}`,
          projId: turnProjId,
          title: item.title,
          stage: '执行计划',
          status: mapStreamPlanStatus(item.status),
          assigneeBotId: assignee,
          updatedAt: Date.now(),
        });
      }
    } else if (liveTools.length > 0) {
      for (const step of liveTools) {
        turnSteps.push({
          id: `live-step:${liveTurn.turnId}:${step.id}`,
          projId: turnProjId,
          title: formatDynamicToolStepTitle(step),
          stage: '工具调用',
          status: mapToolStatus(step.status),
          assigneeBotId: assignee,
          updatedAt: Date.now(),
        });
      }
    } else {
      const promptTitle = resolveTurnPromptTitle(liveTurn, listMsgsByConv);
      turnSteps.push({
        id: `live-turn:${liveTurn.turnId}`,
        projId: turnProjId,
        title: promptTitle ?? '正在处理当前对话请求',
        stage: resolvePhaseStage(liveTurn, liveMsg),
        status: hasBotPendingTodo ? 'blocked' : 'running',
        assigneeBotId: assignee,
        updatedAt: Date.now(),
      });
    }
  } else if (isBusy) {
    turnSteps.push({
      id: `live-busy:${bot?.id ?? 'bot'}`,
      projId: projId ?? bot?.projId ?? 0,
      title: '正在处理当前任务',
      stage: '对话执行',
      status: hasBotPendingTodo ? 'blocked' : 'running',
      assigneeBotId: bot?.id ?? null,
      updatedAt: Date.now(),
    });
  }

  const planTasks = turnSteps.length > 0 ? [...turnSteps, ...baseFormal] : baseFormal;

  if (liveTurn) {
    const runningFormal = baseFormal.find((t) => t.status === 'running') ?? null;
    const promptTitle = resolveTurnPromptTitle(liveTurn, listMsgsByConv);
    const runningStep =
      [...liveTools].reverse().find((step) => step.status === 'running') ?? null;
    const doneToolSteps = liveTools.filter((step) => step.status === 'done').length;
    const phaseStage = resolvePhaseStage(liveTurn, liveMsg);
    const progress = computePlanProgress(liveTurn.plan);
    const runningStepTitle = runningStep ? formatDynamicToolStepTitle(runningStep) : null;
    const title =
      runningFormal?.title ??
      promptTitle ??
      runningStepTitle ??
      '正在处理当前对话任务';
    let detail: string | null = null;
    if (runningStep && runningStepTitle && runningStepTitle !== title) {
      detail = `正在执行：${runningStepTitle}`;
    } else if (progress) {
      const activePlanItem = liveTurn.plan.find((item) => item.status === 'in_progress');
      if (activePlanItem && activePlanItem.title !== title) {
        detail = activePlanItem.title;
      }
    } else if ((liveMsg?.thinking && !liveMsg?.content) || liveTurn.phase === 'thinking') {
      detail = '正在整理思路与上下文…';
    } else if (liveMsg?.content || liveTurn.phase === 'streaming') {
      detail = '正在流式生成回复…';
    }
    return {
      currentTask: {
        status: hasBotPendingTodo ? 'blocked' : 'running',
        stage: phaseStage,
        title,
        detail,
        progress,
        completedSteps: progress ? progress.done : doneToolSteps,
        statusSummary: hasBotPendingTodo ? '待确认' : phaseStage,
        isLive: true,
      },
      turnSteps,
      hasRealPlanDenominator,
      formalTasks: baseFormal,
      formalScope,
      planTasks,
    };
  }

  const activeFormal =
    baseFormal.find((t) => t.status === 'running') ??
    baseFormal.find((t) => t.status === 'blocked') ??
    baseFormal.find((t) => t.status === 'pending') ??
    null;

  if (activeFormal) {
    return {
      currentTask: {
        status: activeFormal.status,
        stage: activeFormal.stage || '任务',
        title: activeFormal.title,
        detail: null,
        progress: null,
        completedSteps: 0,
        statusSummary: formalStatusSummary(activeFormal.status),
        isLive: false,
      },
      turnSteps,
      hasRealPlanDenominator,
      formalTasks: baseFormal,
      formalScope,
      planTasks,
    };
  }

  if (isBusy) {
    return {
      currentTask: {
        status: hasBotPendingTodo ? 'blocked' : 'running',
        stage: '对话执行',
        title: '正在处理当前任务',
        detail: '等待实时执行步骤同步…',
        progress: null,
        completedSteps: 0,
        statusSummary: hasBotPendingTodo ? '待确认' : '执行中',
        isLive: true,
      },
      turnSteps,
      hasRealPlanDenominator,
      formalTasks: baseFormal,
      formalScope,
      planTasks,
    };
  }

  return {
    currentTask: null,
    turnSteps,
    hasRealPlanDenominator,
    formalTasks: baseFormal,
    formalScope,
    planTasks,
  };
}

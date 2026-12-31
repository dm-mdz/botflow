import { fetchBotDynamicListRpc } from '../../../bindings/actions/chat_rpc_actions';
import { formatDynamicToolStepTitle, sanitizeDisplayPaths } from '../../../lib/tool_step_title';
import type { ChatMessage, ConversationItem } from '../../../bindings/chat.svelte';
import type { TurnStreamState } from '../../../bindings/stream.svelte';
import type { TaskItem, TaskStatus } from '../../../bindings/tasks.svelte';
import type { TodoItem } from '../../../bindings/todos.svelte';
import type { BotItem } from '../../../bindings/workspace.svelte';

export type DynamicPlanStatus = 'running' | 'blocked' | 'pending' | 'done' | 'cancelled';
export interface DynamicPlanTask {
  id: string; projId: number; title: string; stage: string;
  status: DynamicPlanStatus; assigneeBotId: number | null; updatedAt: number;
}
export interface CurrentTaskProgress { done: number; total: number; pct: number }
export interface CurrentTaskView {
  status: DynamicPlanStatus; stage: string; title: string; detail: string | null;
  progress: CurrentTaskProgress | null; completedSteps: number; statusSummary: string; isLive: boolean;
}
export interface DynamicTaskState {
  currentTask: CurrentTaskView | null; turnSteps: DynamicPlanTask[]; hasRealPlanDenominator: boolean;
  formalTasks: DynamicPlanTask[]; formalScope: 'project' | 'bot'; planTasks: DynamicPlanTask[];
}
export interface BuildDynamicTaskInput {
  projId: number | null; bot: BotItem | null; isDirector?: boolean; isBusy: boolean;
  formalTasks: readonly TaskItem[]; botFormalTasks?: readonly TaskItem[] | null; botFormalTotalCount?: number | null;
  activeStreams: readonly TurnStreamState[]; pendingTodos: readonly TodoItem[];
  conversations: readonly ConversationItem[]; listMsgsByConv: (convId: number) => readonly ChatMessage[];
}

export function mapTaskStatus(status: TaskStatus | string): DynamicPlanStatus {
  const s = String(status).toUpperCase();
  if (s === 'IN_PROGRESS' || s === 'RUNNING') return 'running';
  if (s === 'BLOCKED' || s === 'REVIEW') return 'blocked';
  if (s === 'DONE' || s === 'ACCEPTED' || s === 'COMPLETED') return 'done';
  return s === 'REJECTED' || s === 'CANCELLED' ? 'cancelled' : 'pending';
}

/** 5940 `bot.dynamic.list` authoritative server-sorted dynamic activity feed (BF-ARCH-19 compliant). */
export async function fetchBotDynamicFeed(p: { projId?: number | null; botId?: number | null; beforeTsMs?: number; beforeId?: number; limit?: number }): Promise<{ items: DynamicPlanTask[]; nextCursor: { before_ts_ms: number; before_id: number } | null; hasMore: boolean }> {
  const res = await fetchBotDynamicListRpc({ ...(p.projId && p.projId > 0 ? { proj_id: p.projId } : {}), ...(p.botId && p.botId > 0 ? { bot_id: p.botId } : {}), ...(p.beforeTsMs ? { before_ts_ms: p.beforeTsMs } : {}), ...(p.beforeId ? { before_id: p.beforeId } : {}), ...(p.limit ? { limit: p.limit } : {}) });
  const items: DynamicPlanTask[] = (Array.isArray(res?.items) ? res.items : []).map((r, idx) => ({
    id: `${String(r.kind ?? 'dyn')}:${String(r.id ?? idx + 1)}`, projId: p.projId ?? 0,
    title: sanitizeDisplayPaths(String(r.title ?? r.summary ?? '').trim()) || '动态事件', stage: String(r.kind ?? '任务'),
    status: mapTaskStatus(String(r.status ?? 'pending')), assigneeBotId: typeof r.bot_id === 'number' && r.bot_id > 0 ? r.bot_id : null, updatedAt: Number(r.ts_ms ?? 0) || 0,
  }));
  return { items, nextCursor: res?.next_cursor ?? null, hasMore: Boolean(res?.has_more) };
}

const summarizePrompt = (raw: string | undefined): string | null => {
  const line = raw?.split(/\r?\n/).map((p) => sanitizeDisplayPaths(p.replace(/\s+/g, ' ').trim())).find(Boolean);
  return !line ? null : line.length > 72 ? `${line.slice(0, 71)}…` : line;
};
const isQueuedOrPendingUserMsg = (m: ChatMessage): boolean =>
  m.queueState === 'QUEUED' || (m.queueState === undefined && m.status === 'QUEUED') || (m.msgStatus as string | undefined) === 'sending' || m.msgStatus === 'error';

export const resolveTurnPromptTitle = (turn: TurnStreamState, listMsgs: (id: number) => readonly ChatMessage[], liveMsg?: ChatMessage | null): string | null => {
  const history = listMsgs(turn.convId);
  const pick = (from: number, matchTurn: boolean): string | null => {
    for (let i = from; i >= 0; i -= 1) {
      const m = history[i];
      if (!m || m.senderRole !== 'user' || isQueuedOrPendingUserMsg(m)) continue;
      if (matchTurn && m.fedTurnId !== turn.turnId && m.turnId !== turn.turnId) continue;
      const title = summarizePrompt(m.content);
      if (title) return title;
    }
    return null;
  };
  const byTurn = turn.turnId > 0 ? pick(history.length - 1, true) : null;
  if (byTurn) return byTurn;
  const liveIdx = !liveMsg ? -1 : history.indexOf(liveMsg) >= 0 ? history.indexOf(liveMsg) : liveMsg.id > 0 ? history.findIndex((m) => m.id === liveMsg.id) : -1;
  return pick(liveIdx >= 0 ? liveIdx - 1 : history.length - 1, false);
};
const resolveLiveMsg = (turn: TurnStreamState, listMsgs: (id: number) => readonly ChatMessage[]): ChatMessage | null => {
  const history = listMsgs(turn.convId);
  const byId = turn.activeMsgId && turn.activeMsgId > 0 ? history.find((m) => m.id === turn.activeMsgId) : undefined;
  if (byId) return byId;
  for (let i = history.length - 1; i >= 0; i -= 1) {
    const m = history[i];
    if (m?.senderRole === 'assistant' && (m.msgStatus === 'streaming' || (turn.turnId > 0 && m.turnId === turn.turnId))) return m;
  }
  return null;
};
const resolvePhaseStage = (turn: TurnStreamState, msg: ChatMessage | null): string =>
  (msg?.toolSteps ?? []).some((s) => s.status === 'running') ? '工具执行'
    : (msg?.thinking && !msg?.content) || turn.phase === 'thinking' ? '推理思考'
      : msg?.content || turn.phase === 'streaming' ? '生成回复' : '对话执行';
const FORMAL_LABELS: Record<DynamicPlanStatus, string> = { running: '执行中', blocked: '待确认', done: '已完成', cancelled: '已取消', pending: '待开始' };

export function buildDynamicTaskState(input: BuildDynamicTaskInput): DynamicTaskState {
  const { projId, bot, isBusy, formalTasks, activeStreams, pendingTodos, conversations, listMsgsByConv } = input;
  const convMap = new Map(conversations.map((c) => [c.id, c]));
  const toFormal = (t: TaskItem): DynamicPlanTask => ({
    id: `task:${t.id}`, projId: t.projId, title: sanitizeDisplayPaths(t.title), stage: t.status === 'REVIEW' ? '待验收' : '任务',
    status: mapTaskStatus(t.status), assigneeBotId: t.assigneeBotId, updatedAt: t.updatedAtMs,
  });
  const projFormal = (projId ? formalTasks.filter((t) => t.projId === projId) : formalTasks).map(toFormal);
  const useBotPaged = Boolean(bot && !input.isDirector && input.botFormalTasks && typeof input.botFormalTotalCount === 'number' && input.botFormalTotalCount >= 2);
  const mineLocal = bot && !input.isDirector && !input.botFormalTasks ? projFormal.filter((t) => t.assigneeBotId === bot.id) : [];
  const formalScope: 'project' | 'bot' = useBotPaged || mineLocal.length >= 2 ? 'bot' : 'project';
  const baseFormal = useBotPaged ? input.botFormalTasks!.map(toFormal) : formalScope === 'bot' ? mineLocal : projFormal;

  const liveTurn = activeStreams.find((s) => {
    if (!s.active) return false;
    const c = convMap.get(s.convId);
    return bot ? (s.botId > 0 ? s.botId === bot.id : Boolean(c?.memberBotIds.includes(bot.id))) : projId ? (c ? c.projId === projId : true) : true;
  }) ?? null;
  const liveMsg = liveTurn ? resolveLiveMsg(liveTurn, listMsgsByConv) : null;
  const liveTools = liveMsg?.toolSteps ?? [];
  const hasTodo = bot ? pendingTodos.some((td) => td.botId === bot.id) : pendingTodos.length > 0;
  const turnSteps: DynamicPlanTask[] = [];
  let hasRealPlanDenominator = false;
  if (liveTurn) {
    const turnProjId = projId ?? convMap.get(liveTurn.convId)?.projId ?? bot?.projId ?? 0;
    const assignee = bot?.id ?? (liveTurn.botId > 0 ? liveTurn.botId : null);
    if (liveTurn.plan.length > 0) {
      hasRealPlanDenominator = true;
      for (const item of liveTurn.plan) {
        turnSteps.push({ id: `live-plan:${liveTurn.turnId}:${item.id}`, projId: turnProjId, title: sanitizeDisplayPaths(item.title), stage: '执行计划', status: item.status === 'done' ? 'done' : item.status === 'in_progress' ? 'running' : 'pending', assigneeBotId: assignee, updatedAt: Date.now() });
      }
    } else if (liveTools.length > 0) {
      for (const step of liveTools) {
        turnSteps.push({ id: `live-step:${liveTurn.turnId}:${step.id}`, projId: turnProjId, title: formatDynamicToolStepTitle(step), stage: '工具调用', status: step.status === 'done' ? 'done' : step.status === 'error' ? 'blocked' : 'running', assigneeBotId: assignee, updatedAt: Date.now() });
      }
    } else {
      turnSteps.push({ id: `live-turn:${liveTurn.turnId}`, projId: turnProjId, title: resolveTurnPromptTitle(liveTurn, listMsgsByConv, liveMsg) ?? '正在处理当前对话请求', stage: resolvePhaseStage(liveTurn, liveMsg), status: hasTodo ? 'blocked' : 'running', assigneeBotId: assignee, updatedAt: Date.now() });
    }
  } else if (isBusy) {
    turnSteps.push({ id: `live-busy:${bot?.id ?? 'bot'}`, projId: projId ?? bot?.projId ?? 0, title: '正在处理当前任务', stage: '对话执行', status: hasTodo ? 'blocked' : 'running', assigneeBotId: bot?.id ?? null, updatedAt: Date.now() });
  }
  const baseOut = { turnSteps, hasRealPlanDenominator, formalTasks: baseFormal, formalScope, planTasks: turnSteps.length > 0 ? [...turnSteps, ...baseFormal] : baseFormal };
  if (liveTurn) {
    const runningStep = [...liveTools].reverse().find((s) => s.status === 'running') ?? null;
    const runningStepTitle = runningStep ? formatDynamicToolStepTitle(runningStep) : null;
    const phaseStage = resolvePhaseStage(liveTurn, liveMsg);
    const total = liveTurn.plan.length;
    const done = liveTurn.plan.filter((i) => i.status === 'done').length;
    const progress: CurrentTaskProgress | null = total > 0 ? { done, total, pct: Math.round((done / total) * 100) } : null;
    const title = baseFormal.find((t) => t.status === 'running')?.title ?? resolveTurnPromptTitle(liveTurn, listMsgsByConv, liveMsg) ?? runningStepTitle ?? '正在处理当前对话任务';
    const activePlanItem = progress ? liveTurn.plan.find((i) => i.status === 'in_progress') : undefined;
    const detail = runningStepTitle && runningStepTitle !== title ? `正在执行：${runningStepTitle}`
      : activePlanItem && sanitizeDisplayPaths(activePlanItem.title) !== title ? sanitizeDisplayPaths(activePlanItem.title)
      : (liveMsg?.thinking && !liveMsg?.content) || liveTurn.phase === 'thinking' ? '正在整理思路与上下文…'
      : liveMsg?.content || liveTurn.phase === 'streaming' ? '正在流式生成回复…' : null;
    return { ...baseOut, currentTask: { status: hasTodo ? 'blocked' : 'running', stage: phaseStage, title, detail, progress, completedSteps: progress ? progress.done : liveTools.filter((s) => s.status === 'done').length, statusSummary: hasTodo ? '待确认' : phaseStage, isLive: true } };
  }
  const activeFormal = baseFormal.find((t) => t.status === 'running') ?? baseFormal.find((t) => t.status === 'blocked') ?? baseFormal.find((t) => t.status === 'pending') ?? null;
  if (activeFormal) {
    return { ...baseOut, currentTask: { status: activeFormal.status, stage: activeFormal.stage || '任务', title: activeFormal.title, detail: null, progress: null, completedSteps: 0, statusSummary: FORMAL_LABELS[activeFormal.status], isLive: false } };
  }
  return { ...baseOut, currentTask: isBusy ? { status: hasTodo ? 'blocked' : 'running', stage: '对话执行', title: '正在处理当前任务', detail: '等待实时执行步骤同步…', progress: null, completedSteps: 0, statusSummary: hasTodo ? '待确认' : '执行中', isLive: true } : null };
}

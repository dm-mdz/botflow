import type { TaskDecision } from '../stores/tasks.svelte';
import type { TodoItem } from '../stores/todos.svelte';

export interface DedupedPendingResult {
  todos: TodoItem[];
  decisions: TaskDecision[];
  twinTodoByDecisionId: Map<number, TodoItem>;
  totalCount: number;
}

export interface BotPendingEntry {
  id: string;
  source: 'todo' | 'decision';
  title: string;
  todo?: TodoItem;
  decision?: TaskDecision;
}

/**
 * Determines whether an M4 TodoItem is the twin mirror of a TaskDecision.
 */
export function isTodoTwinOfDecision(todo: TodoItem, dec: TaskDecision): boolean {
  if (dec.m4TodoId && String(todo.id) === dec.m4TodoId) return true;
  if (dec.decisionUid) {
    if (todo.decisionUid && todo.decisionUid === dec.decisionUid) return true;
    if (todo.kind === 'decision' && todo.scopePattern && todo.scopePattern === dec.decisionUid) {
      return true;
    }
  }
  if (todo.decisionId && todo.decisionId > 0 && todo.decisionId === dec.id) return true;
  return false;
}

/**
 * Finds the OPEN TaskDecision corresponding to a given M4 TodoItem (if any).
 */
export function findMatchingDecisionForTodo(
  todo: TodoItem | undefined,
  decisions: readonly TaskDecision[],
): TaskDecision | undefined {
  if (!todo) return undefined;
  return decisions.find((d) => d.status === 'OPEN' && isTodoTwinOfDecision(todo, d));
}

/**
 * BF-528 (QA-W1-05): Single-authority deduplication between M4 todos and OPEN task_decisions.
 * When a task_decision has an M4 todo twin, ALWAYS retain the task_decision channel
 * (so answering routes through `task.decision.answer`, closing both DB + M4 todo + waking Bot)
 * and suppress the duplicate M4 todo mirror.
 */
export function dedupePendingItems(
  todos: readonly TodoItem[],
  decisions: readonly TaskDecision[],
): DedupedPendingResult {
  const openDecisions: TaskDecision[] = [];
  const seenDecKey = new Set<string>();
  for (const d of decisions) {
    if (d.status !== 'OPEN') continue;
    const key = d.decisionUid ? `uid:${d.decisionUid}` : `id:${d.id}`;
    if (seenDecKey.has(key)) continue;
    seenDecKey.add(key);
    openDecisions.push(d);
  }

  const twinTodoByDecisionId = new Map<number, TodoItem>();
  const keptTodos: TodoItem[] = [];
  const seenTodoKey = new Set<string>();

  for (const todo of todos) {
    const todoKey = String(todo.id).trim();
    if (!todoKey || seenTodoKey.has(todoKey)) continue;
    const matchedDec = openDecisions.find((d) => isTodoTwinOfDecision(todo, d));
    if (matchedDec) {
      if (!twinTodoByDecisionId.has(matchedDec.id)) {
        twinTodoByDecisionId.set(matchedDec.id, todo);
      }
      seenTodoKey.add(todoKey);
      continue;
    }
    seenTodoKey.add(todoKey);
    keptTodos.push(todo);
  }

  return {
    todos: keptTodos,
    decisions: openDecisions,
    twinTodoByDecisionId,
    totalCount: keptTodos.length + openDecisions.length,
  };
}

/**
 * Filters todos + decisions scoped to a specific conversation (plus convId===0 background
 * items belonging to `botId`), then deduplicates twins in favor of `task_decision`.
 */
export function filterConversationPendingItems(
  todos: readonly TodoItem[],
  decisions: readonly TaskDecision[],
  opts: { projId: number; convId: number; botId?: number },
): DedupedPendingResult {
  const { projId, convId, botId } = opts;
  const scopedTodos =
    convId > 0
      ? todos.filter((t) => {
          if (t.projId === projId && t.convId === convId) return true;
          if (
            t.convId === 0 &&
            botId &&
            botId > 0 &&
            t.botId === botId &&
            (t.projId === 0 || t.projId === projId)
          ) {
            return true;
          }
          return false;
        })
      : [];

  const scopedDecisions = decisions.filter((d) => {
    if (d.status !== 'OPEN') return false;
    if (projId > 0 && d.projId > 0 && d.projId !== projId) return false;
    if (d.convId !== undefined) {
      if (d.convId > 0) return d.convId === convId;
      if (d.convId === 0) {
        return Boolean(botId && botId > 0 && d.botId === botId);
      }
    }
    if (botId && botId > 0 && d.botId && d.botId > 0) {
      return d.botId === botId;
    }
    return true;
  });

  return dedupePendingItems(scopedTodos, scopedDecisions);
}

/**
 * BF-528 (QA-W1-10): Strictly filters pending todos & decisions for a specific Bot's
 * right-hand private workbench panel ("待你确认"), preventing cross-Bot leakage.
 */
export function filterBotPendingItems(
  todos: readonly TodoItem[],
  decisions: readonly TaskDecision[],
  opts: {
    botId: number | null;
    projId: number | null;
    botConvIds?: ReadonlySet<number>;
  },
): { deduped: DedupedPendingResult; entries: BotPendingEntry[] } {
  const { botId, projId, botConvIds } = opts;

  const matchesBotTodo = (t: TodoItem): boolean => {
    if (projId && t.projId > 0 && t.projId !== projId) return false;
    if (botId && botId > 0) {
      if (t.botId > 0) return t.botId === botId;
      return Boolean(t.convId > 0 && botConvIds?.has(t.convId));
    }
    return true;
  };

  const matchesBotDecision = (d: TaskDecision): boolean => {
    if (d.status !== 'OPEN') return false;
    if (projId && d.projId > 0 && d.projId !== projId) return false;
    if (botId && botId > 0) {
      if (d.botId && d.botId > 0) return d.botId === botId;
      return Boolean(d.convId && d.convId > 0 && botConvIds?.has(d.convId));
    }
    return true;
  };

  const deduped = dedupePendingItems(
    todos.filter(matchesBotTodo),
    decisions.filter(matchesBotDecision),
  );

  const entries: BotPendingEntry[] = [
    ...deduped.todos.map((todo) => ({
      id: `todo:${todo.id}`,
      source: 'todo' as const,
      title: todo.title,
      todo,
    })),
    ...deduped.decisions.map((decision) => ({
      id: `decision:${decision.id}`,
      source: 'decision' as const,
      title: decision.question,
      decision,
    })),
  ];

  return { deduped, entries };
}

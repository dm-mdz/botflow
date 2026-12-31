import type { TaskDecision } from '../bindings/tasks.svelte';
import type { TodoItem } from '../bindings/todos.svelte';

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

export function isTodoTwinOfDecision(todo: TodoItem, dec: TaskDecision): boolean {
  if (dec.m4TodoId && String(todo.id) === dec.m4TodoId) return true;
  if (dec.decisionUid && (todo.decisionUid === dec.decisionUid || (todo.kind === 'decision' && todo.scopePattern === dec.decisionUid))) return true;
  return Boolean(todo.decisionId && todo.decisionId > 0 && todo.decisionId === dec.id);
}

export const findMatchingDecisionForTodo = (todo: TodoItem | undefined, decisions: readonly TaskDecision[]): TaskDecision | undefined =>
  (todo ? decisions.find((d) => d.status === 'OPEN' && isTodoTwinOfDecision(todo, d)) : undefined);

/** BF-528 single-authority dedupe: retains task_decision channel and suppresses duplicate M4 todo mirror. */
export function dedupePendingItems(todos: readonly TodoItem[], decisions: readonly TaskDecision[]): DedupedPendingResult {
  const openDecisions: TaskDecision[] = [], seenDec = new Set<string>();
  for (const d of decisions) {
    if (d.status !== 'OPEN') continue;
    const key = d.decisionUid ? `uid:${d.decisionUid}` : `id:${d.id}`;
    if (seenDec.has(key)) continue;
    seenDec.add(key);
    openDecisions.push(d);
  }
  const twinTodoByDecisionId = new Map<number, TodoItem>(), keptTodos: TodoItem[] = [], seenTodo = new Set<string>();
  for (const todo of todos) {
    const key = String(todo.id).trim();
    if (!key || seenTodo.has(key)) continue;
    seenTodo.add(key);
    const matched = openDecisions.find((d) => isTodoTwinOfDecision(todo, d));
    if (matched) {
      if (!twinTodoByDecisionId.has(matched.id)) twinTodoByDecisionId.set(matched.id, todo);
    } else {
      keptTodos.push(todo);
    }
  }
  return { todos: keptTodos, decisions: openDecisions, twinTodoByDecisionId, totalCount: keptTodos.length + openDecisions.length };
}

export function filterConversationPendingItems(
  todos: readonly TodoItem[],
  decisions: readonly TaskDecision[],
  { projId, convId, botId }: { projId: number; convId: number; botId?: number },
): DedupedPendingResult {
  const hasBot = Boolean(botId && botId > 0);
  const scopedTodos = convId > 0
    ? todos.filter((t) => (t.projId === projId && t.convId === convId) || (t.convId === 0 && hasBot && t.botId === botId && (t.projId === 0 || t.projId === projId)))
    : [];
  const scopedDecisions = decisions.filter((d) => {
    if (d.status !== 'OPEN' || (projId > 0 && d.projId > 0 && d.projId !== projId)) return false;
    if (d.convId !== undefined) return d.convId > 0 ? d.convId === convId : Boolean(hasBot && d.botId === botId);
    return !hasBot || !d.botId || d.botId <= 0 || d.botId === botId;
  });
  return dedupePendingItems(scopedTodos, scopedDecisions);
}

/** BF-528 strict Bot-scoped workbench filter preventing cross-Bot leakage. */
export function filterBotPendingItems(
  todos: readonly TodoItem[],
  decisions: readonly TaskDecision[],
  { botId, projId, botConvIds }: { botId: number | null; projId: number | null; botConvIds?: ReadonlySet<number> },
): { deduped: DedupedPendingResult; entries: BotPendingEntry[] } {
  const hasBot = Boolean(botId && botId > 0);
  const inScope = (itemProj: number, itemBot: number, itemConv: number): boolean => {
    if (projId && itemProj > 0 && itemProj !== projId) return false;
    if (!hasBot) return true;
    return itemBot > 0 ? itemBot === botId : Boolean(itemConv > 0 && botConvIds?.has(itemConv));
  };
  const deduped = dedupePendingItems(
    todos.filter((t) => inScope(t.projId, t.botId, t.convId)),
    decisions.filter((d) => d.status === 'OPEN' && inScope(d.projId, d.botId ?? 0, d.convId ?? 0)),
  );
  const entries: BotPendingEntry[] = [
    ...deduped.todos.map((todo) => ({ id: `todo:${todo.id}`, source: 'todo' as const, title: todo.title, todo })),
    ...deduped.decisions.map((decision) => ({ id: `decision:${decision.id}`, source: 'decision' as const, title: decision.question, decision })),
  ];
  return { deduped, entries };
}

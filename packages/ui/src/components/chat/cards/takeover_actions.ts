import { routerStore, type WorkbenchTab } from '../../../bindings/router.svelte';
import { todosStore, type TodoId, type TodoItem } from '../../../bindings/todos.svelte';
import type { ResolvedAppStreamCard } from '../chat_app_stream_model';

let activeTakeoverTodoId: TodoId | null = null;

export function getActiveTakeoverTodoId(): TodoId | null {
  return activeTakeoverTodoId;
}

export function resolveTakeoverTargetTab(todo: TodoItem): 'browser' | 'computer' {
  const rawKind = String(todo.rawKind ?? '').trim().toLowerCase();
  if (rawKind === 'browser_takeover') return 'browser';
  if (
    rawKind === 'cua_takeover' ||
    rawKind === 'computer_takeover' ||
    rawKind === 'desktop_takeover'
  ) {
    return 'computer';
  }
  const haystack = `${todo.title} ${todo.detail} ${todo.scopePattern ?? ''}`;
  if (/browser|浏览器|https?:/i.test(haystack)) return 'browser';
  if (/computer|desktop|cua|电脑|桌面|屏幕/i.test(haystack)) return 'computer';
  return 'browser';
}

export function startTakeoverFromTodo(
  todo: TodoItem,
  onOpen?: ((tab: WorkbenchTab) => void) | (() => void),
): 'browser' | 'computer' {
  const target = resolveTakeoverTargetTab(todo);
  activeTakeoverTodoId = todo.id;
  if (onOpen) onOpen(target);
  else routerStore.openWorkbenchTab(target);
  return target;
}

export function startTakeoverFromStreamCard(
  card: ResolvedAppStreamCard,
  onOpenWorkbenchTab?: (tab: WorkbenchTab) => void,
): void {
  if (card.todoId) {
    activeTakeoverTodoId = card.todoId;
  }
  if (onOpenWorkbenchTab) onOpenWorkbenchTab(card.targetTab);
  else routerStore.openWorkbenchTab(card.targetTab);
}

export async function answerTakeoverTodo(
  todoId: TodoId,
  action: 'deny' | 'hand_back',
): Promise<void> {
  await todosStore.answer(todoId, action);
  if (activeTakeoverTodoId !== null && String(activeTakeoverTodoId) === String(todoId)) {
    activeTakeoverTodoId = null;
  }
}

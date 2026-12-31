import type { Component } from 'svelte';
import type { WorkbenchTab } from '../bindings/router.svelte';
import type { TaskDecision } from '../bindings/tasks.svelte';
import type { TodoItem, TodoKind } from '../bindings/todos.svelte';

export type BuiltinInteractionKind =
  | 'takeover'
  | 'secure_input'
  | 'acp_perm'
  | 'mcp_tool'
  | 'elicitation'
  | 'review_checklist'
  | 'task_decision';

export type InteractionKind = BuiltinInteractionKind | (string & {});

export type InteractionSurface = 'inline_card' | 'modal' | 'workbench' | 'banner';

export type InteractionReceiptAction =
  | 'allow_once'
  | 'allow_always'
  | 'deny'
  | 'hand_back'
  | 'open_modal'
  | 'open_workbench'
  | 'choose'
  | (string & {});

export interface InteractionRequest {
  id: string;
  source: 'todo' | 'decision' | 'custom';
  kind: InteractionKind;
  rawKind: string;
  projId: number;
  convId: number;
  title: string;
  detail: string;
  createdAtMs: number;
  todo?: TodoItem;
  decision?: TaskDecision;
  meta?: Record<string, unknown>;
}

export interface InteractionReceipt {
  requestId: string;
  kind: InteractionKind;
  action: InteractionReceiptAction;
  option?: string;
  note?: string;
  answerJson?: string;
  refId?: string;
  targetTab?: WorkbenchTab;
}

export interface InteractionHostContext {
  projId: number;
  convId: number;
  botId?: number;
  onOpenWorkbenchTab: (tab: WorkbenchTab) => void;
}

export interface InteractionRendererProps {
  request: InteractionRequest;
  context: InteractionHostContext;
  onReceipt: (receipt: InteractionReceipt) => Promise<void>;
}

export interface InteractionRegistration {
  kind: InteractionKind;
  aliases?: readonly string[];
  label: string;
  surface: InteractionSurface;
  order?: number;
  autoOpenModal?: boolean;
  onAutoOpenModal?: (req: InteractionRequest) => void;
  component: Component<InteractionRendererProps>;
  onReceipt?: (
    req: InteractionRequest,
    receipt: InteractionReceipt,
    ctx: InteractionHostContext,
  ) => Promise<void>;
}

const DEFAULT_KIND_ALIASES: Record<string, BuiltinInteractionKind> = {
  takeover: 'takeover',
  browser_takeover: 'takeover',
  cua_takeover: 'takeover',
  computer_takeover: 'takeover',
  desktop_takeover: 'takeover',
  secure_input: 'secure_input',
  secure_store: 'secure_input',
  'secure-input': 'secure_input',
  vault: 'secure_input',
  secret: 'secure_input',
  acp_perm: 'acp_perm',
  approval: 'acp_perm',
  permission: 'acp_perm',
  exec_approval: 'acp_perm',
  mcp_tool: 'mcp_tool',
  mcp: 'mcp_tool',
  tool_approval: 'mcp_tool',
  elicitation: 'elicitation',
  question: 'elicitation',
  clarify: 'elicitation',
  ask_question: 'elicitation',
  review_checklist: 'review_checklist',
  checklist: 'review_checklist',
  review_table: 'review_checklist',
  review_list: 'review_checklist',
  task_decision: 'task_decision',
  decision: 'task_decision',
};

function todoKindToInteractionKind(kind: TodoKind): BuiltinInteractionKind {
  if (kind === 'takeover') return 'takeover';
  if (kind === 'secure_store') return 'secure_input';
  if (kind === 'question') return 'elicitation';
  if (kind === 'decision') return 'task_decision';
  return 'acp_perm';
}

function cleanKind(raw: string | undefined): string {
  return String(raw ?? '').trim().toLowerCase();
}

/**
 * BF-402: Unified desktop interaction card/modal registry.
 * New interaction kinds only register one renderer + receipt handler here,
 * requiring zero modifications to chat/push/sync core flows.
 */
export class InteractionRegistry {
  private entries = new Map<string, InteractionRegistration>();
  private aliasMap = new Map<string, string>();
  private fallbackEntry: InteractionRegistration | null = null;
  private listeners = new Set<() => void>();

  private emitChange(): void {
    for (const fn of this.listeners) {
      fn();
    }
  }

  subscribe(listener: () => void): () => void {
    this.listeners.add(listener);
    return () => {
      this.listeners.delete(listener);
    };
  }

  register(reg: InteractionRegistration): () => void {
    const key = cleanKind(reg.kind);
    if (!key) {
      throw new Error('InteractionRegistry.register requires a non-empty kind');
    }
    this.entries.set(key, { ...reg, kind: key });
    this.aliasMap.set(key, key);
    if (reg.aliases) {
      for (const alias of reg.aliases) {
        const cleanAlias = cleanKind(alias);
        if (cleanAlias) this.aliasMap.set(cleanAlias, key);
      }
    }
    this.emitChange();
    return () => this.unregister(key);
  }

  unregister(kind: InteractionKind): void {
    const key = cleanKind(kind);
    const existing = this.entries.get(key);
    if (!existing) return;
    this.entries.delete(key);
    for (const [alias, target] of this.aliasMap.entries()) {
      if (target === key) this.aliasMap.delete(alias);
    }
    this.emitChange();
  }

  setFallback(reg: InteractionRegistration): void {
    this.fallbackEntry = reg;
    this.emitChange();
  }

  canonicalizeKind(rawKind?: string, fallbackTodoKind?: TodoKind): InteractionKind {
    const cleaned = cleanKind(rawKind);
    if (cleaned) {
      const mappedByRegistry = this.aliasMap.get(cleaned);
      if (mappedByRegistry) return mappedByRegistry;
      const mappedBuiltin = DEFAULT_KIND_ALIASES[cleaned];
      if (mappedBuiltin) return mappedBuiltin;
      return cleaned;
    }
    if (fallbackTodoKind) {
      return todoKindToInteractionKind(fallbackTodoKind);
    }
    return 'acp_perm';
  }

  resolve(kind: InteractionKind): InteractionRegistration | undefined {
    const canonical = this.canonicalizeKind(kind);
    return this.entries.get(canonical);
  }

  resolveOrFallback(kind: InteractionKind): InteractionRegistration | undefined {
    return this.resolve(kind) ?? this.fallbackEntry ?? undefined;
  }

  has(kind: InteractionKind): boolean {
    return this.resolve(kind) !== undefined;
  }

  listRegisteredKinds(): InteractionKind[] {
    return Array.from(this.entries.keys());
  }

  normalizeTodo(todo: TodoItem): InteractionRequest {
    const rawKind = cleanKind(todo.rawKind) || todoKindToInteractionKind(todo.kind);
    const kind = this.canonicalizeKind(todo.rawKind, todo.kind);
    return {
      id: String(todo.id),
      source: 'todo',
      kind,
      rawKind,
      projId: todo.projId,
      convId: todo.convId,
      title: todo.title,
      detail: todo.detail,
      createdAtMs: todo.createdAtMs,
      todo,
    };
  }

  normalizeDecision(decision: TaskDecision, convId = 0): InteractionRequest {
    return {
      id: `decision:${decision.id}`,
      source: 'decision',
      kind: 'task_decision',
      rawKind: 'task_decision',
      projId: decision.projId,
      convId: decision.convId !== undefined ? decision.convId : convId,
      title: decision.question,
      detail: decision.contextText || decision.options.join(' / '),
      createdAtMs: 0,
      decision,
    };
  }

  async dispatchReceipt(
    req: InteractionRequest,
    receipt: InteractionReceipt,
    ctx: InteractionHostContext,
  ): Promise<void> {
    const reg = this.resolveOrFallback(req.kind);
    if (!reg?.onReceipt) return;
    await reg.onReceipt(req, receipt, ctx);
  }
}

export const interactionRegistry = new InteractionRegistry();

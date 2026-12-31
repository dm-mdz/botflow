import {
  interactionRegistry,
  type InteractionHostContext,
  type InteractionReceipt,
  type InteractionRegistry,
  type InteractionRequest,
} from '../../lib/interaction_registry';
import { findMatchingDecisionForTodo } from '../../lib/pending_items';
import { routerStore } from '../../bindings/router.svelte';
import { tasksStore } from '../../bindings/tasks.svelte';
import { todosStore } from '../../bindings/todos.svelte';
import ApprovalTodoCard from './cards/ApprovalTodoCard.svelte';
import ReviewChecklistCard from './cards/ReviewChecklistCard.svelte';
import SecureStoreCard from './cards/SecureStoreCard.svelte';
import StructuredQuestionCard from './cards/StructuredQuestionCard.svelte';
import TakeOverCard from './cards/TakeOverCard.svelte';
import TaskDecisionCard from './cards/TaskDecisionCard.svelte';
import UnknownInteractionCard from './cards/UnknownInteractionCard.svelte';
import { answerTakeoverTodo, startTakeoverFromTodo } from './cards/takeover_actions';

const bootstrappedRegistries = new WeakSet<InteractionRegistry>();

type TodoAnswerAction = 'allow_once' | 'allow_always' | 'deny' | 'hand_back';
type TakeoverAnswerAction = 'deny' | 'hand_back';

function isTodoAnswerAction(action: string): action is TodoAnswerAction {
  return (
    action === 'allow_once' ||
    action === 'allow_always' ||
    action === 'deny' ||
    action === 'hand_back'
  );
}

function isTakeoverAnswerAction(action: string): action is TakeoverAnswerAction {
  return action === 'deny' || action === 'hand_back';
}

async function answerTodoReceipt(
  req: InteractionRequest,
  receipt: InteractionReceipt,
): Promise<void> {
  const targetId = req.todo?.id ?? req.id;
  if (isTodoAnswerAction(receipt.action)) {
    await todosStore.answer(targetId, receipt.action, {
      note: receipt.note,
      answerJson: receipt.answerJson,
      refId: receipt.refId,
    });
  }
}

async function handleTakeoverReceipt(
  req: InteractionRequest,
  receipt: InteractionReceipt,
  ctx: InteractionHostContext,
): Promise<void> {
  if (receipt.action === 'open_workbench') {
    if (req.todo) {
      startTakeoverFromTodo(req.todo, ctx.onOpenWorkbenchTab);
    } else {
      ctx.onOpenWorkbenchTab(receipt.targetTab ?? 'browser');
    }
    return;
  }
  if (isTakeoverAnswerAction(receipt.action)) {
    const targetId = req.todo?.id ?? req.id;
    await answerTakeoverTodo(targetId, receipt.action);
  }
}

/**
 * Idempotently registers all 6 BF-402 built-in desktop interaction kinds
 * plus the generic safe fallback renderer on the target registry.
 */
export function ensureBuiltinInteractions(
  registry: InteractionRegistry = interactionRegistry,
): void {
  if (bootstrappedRegistries.has(registry)) return;
  bootstrappedRegistries.add(registry);

  registry.register({
    kind: 'acp_perm',
    aliases: ['approval', 'permission', 'exec_approval'],
    label: '执行审批',
    surface: 'inline_card',
    order: 10,
    component: ApprovalTodoCard,
    onReceipt: (req, receipt) => answerTodoReceipt(req, receipt),
  });

  registry.register({
    kind: 'mcp_tool',
    aliases: ['mcp', 'tool_approval'],
    label: 'MCP 工具审批',
    surface: 'inline_card',
    order: 12,
    component: ApprovalTodoCard,
    onReceipt: (req, receipt) => answerTodoReceipt(req, receipt),
  });

  registry.register({
    kind: 'elicitation',
    aliases: ['question', 'clarify', 'ask_question'],
    label: '补充确认',
    surface: 'inline_card',
    order: 15,
    component: StructuredQuestionCard,
    onReceipt: (req, receipt) => answerTodoReceipt(req, receipt),
  });

  registry.register({
    kind: 'takeover',
    aliases: ['browser_takeover', 'cua_takeover', 'computer_takeover', 'desktop_takeover'],
    label: '人工接管',
    surface: 'workbench',
    order: 20,
    component: TakeOverCard,
    onReceipt: (req, receipt, ctx) => handleTakeoverReceipt(req, receipt, ctx),
  });

  registry.register({
    kind: 'secure_input',
    aliases: ['secure_store', 'secure-input', 'vault', 'secret'],
    label: '敏感凭据录入',
    surface: 'modal',
    order: 30,
    autoOpenModal: true,
    onAutoOpenModal: (req) => {
      routerStore.openSecureStoreModal(req.todo?.id ?? req.id);
    },
    component: SecureStoreCard,
    onReceipt: async (req, receipt) => {
      if (receipt.action === 'open_modal') {
        routerStore.openSecureStoreModal(req.todo?.id ?? req.id);
      }
    },
  });

  registry.register({
    kind: 'review_checklist',
    aliases: ['checklist', 'review_table', 'review_list'],
    label: '评审清单',
    surface: 'inline_card',
    order: 35,
    component: ReviewChecklistCard,
    onReceipt: (req, receipt) => answerTodoReceipt(req, receipt),
  });

  registry.register({
    kind: 'task_decision',
    aliases: ['decision'],
    label: '任务决策',
    surface: 'inline_card',
    order: 40,
    component: TaskDecisionCard,
    onReceipt: async (req, receipt) => {
      if (req.decision && receipt.action === 'choose' && receipt.option) {
        await tasksStore.answerDecision(
          req.decision.decisionUid || String(req.decision.id),
          receipt.option,
          receipt.note ?? '',
        );
        todosStore.removeByDecision({
          decisionId: req.decision.id,
          decisionUid: req.decision.decisionUid,
          m4TodoId: req.decision.m4TodoId,
        });
        return;
      }
      if (req.source === 'todo') {
        const linkedDec = findMatchingDecisionForTodo(req.todo, tasksStore.decisions);
        if (linkedDec && receipt.action !== 'deny') {
          const chosen = receipt.option || receipt.note || 'confirm';
          await tasksStore.answerDecision(
            linkedDec.decisionUid || String(linkedDec.id),
            chosen,
            receipt.note ?? '',
          );
          todosStore.removeByDecision({
            decisionId: linkedDec.id,
            decisionUid: linkedDec.decisionUid,
            m4TodoId: linkedDec.m4TodoId ?? String(req.todo?.id ?? req.id),
          });
          return;
        }
        await answerTodoReceipt(req, receipt);
      }
    },
  });

  registry.setFallback({
    kind: '__unknown__',
    label: '通用交互请求',
    surface: 'inline_card',
    order: 90,
    component: UnknownInteractionCard,
    onReceipt: (req, receipt) => answerTodoReceipt(req, receipt),
  });
}

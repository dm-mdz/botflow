import { render, waitFor } from '@testing-library/svelte';
import { beforeEach, describe, expect, it } from 'vitest';
import { BF_ERRORS } from '@botflow/core/protocol';
import { reconcileAll } from '../bindings/reconnect_reconcile';
import { routerStore } from '../bindings/router.svelte';
import { isStaleTodoOrDecisionRpcError, tasksStore } from '../bindings/tasks.svelte';
import { normalizeTodoItem, todosStore } from '../bindings/todos.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import NotificationDrawer from '../shells/wide/sidebar/NotificationDrawer.svelte';
import { mockRpcTransport } from './test_harness';

describe('BF-651: Notification Center Ghost Red-Dot Root Fix (Desktop & iPad)', () => {
  beforeEach(() => {
    todosStore.items = [];
    tasksStore.decisions = [];
    tasksStore.tasks = [];
    workspaceStore.projects = [
      { id: 1, name: 'Proj1', description: '', archived: false } as never,
      { id: 2, name: 'Proj2', description: '', archived: false } as never,
    ];
    routerStore.activePane = 'chat';
    routerStore.homeScopeAll = false;
    routerStore.projId = 1;
    routerStore.convId = 0;
  });

  it('T1: C11 cancel push {event:"todo_answered", status:"cancelled", action:"cancel"} immediately evicts & tombstones against stale refresh', async () => {
    todosStore.items = [
      { id: 't1', projId: 1, convId: 10, botId: 2, kind: 'approval', title: 'Approve cmd', detail: '', createdAtMs: Date.now() },
    ];
    todosStore.ingestTodoPush({
      event: 'todo_answered',
      todo_id: 't1',
      status: 'cancelled',
      action: 'cancel',
    });
    expect(todosStore.items).toHaveLength(0);

    // Even if a concurrent stale sec.todo.list still contains t1, tombstone blocks resurrection
    mockRpcTransport(async (req) => {
      if (req.method === 'sec.todo.list') {
        return {
          ok: true,
          result: {
            items: [{ todo_id: 't1', proj_id: 1, conv_id: 10, bot_id: 2, kind: 'approval', title: 'Approve cmd', status: 'pending' }],
          },
        };
      }
      return { ok: true, result: {} };
    });
    await todosStore.refresh();
    expect(todosStore.items).toHaveLength(0);
  });

  it('T2: todosStore.refresh() evicts pre-request ghost items on empty [] while retaining in-flight ingestTodoPush items', async () => {
    todosStore.items = [
      { id: 'ghost_1', projId: 1, convId: 10, botId: 2, kind: 'approval', title: 'Stale Ghost', detail: '', createdAtMs: Date.now() - 60_000 },
    ];

    mockRpcTransport(async (req) => {
      if (req.method === 'sec.todo.list') {
        todosStore.ingestTodoPush({
          todo_id: 'inflight_live',
          proj_id: 1,
          conv_id: 10,
          bot_id: 2,
          kind: 'approval',
          title: 'Arrived in-flight',
          status: 'pending',
        });
        return { ok: true, result: { items: [] } };
      }
      return { ok: true, result: {} };
    });

    await todosStore.refresh();
    expect(todosStore.items.map((t) => String(t.id))).toEqual(['inflight_live']);

    // Next refresh without in-flight push clears even that item if server returns []
    mockRpcTransport(async (req) => {
      if (req.method === 'sec.todo.list') return { ok: true, result: { items: [] } };
      return { ok: true, result: {} };
    });
    await new Promise((r) => setTimeout(r, 5));
    await todosStore.refresh();
    expect(todosStore.items).toHaveLength(0);
  });

  it('T3: todosStore.answer evicts ghost on BF_SEC_E_TODO_GONE(-202003), BF_SEC_E_TICKET_USED(-202002), DM_NOT_FOUND(-100003/-5) & errorName, but preserves on -1001 network timeout', async () => {
    expect(isStaleTodoOrDecisionRpcError({ name: 'RpcError', errorName: 'BF_SEC_E_TODO_GONE', code: -1 }, 'todo')).toBe(true);
    expect(isStaleTodoOrDecisionRpcError({ name: 'RpcError', errorName: '', code: -100003 }, 'todo')).toBe(true);
    expect(isStaleTodoOrDecisionRpcError({ name: 'RpcError', errorName: '', code: -5 }, 'todo')).toBe(true);
    expect(isStaleTodoOrDecisionRpcError({ name: 'RpcError', errorName: 'TIMEOUT', code: -1001 }, 'todo')).toBe(false);

    for (const errShape of [
      { code: BF_ERRORS.BF_SEC_E_TODO_GONE, name: 'BF_SEC_E_TODO_GONE', message: 'gone' },
      { code: BF_ERRORS.BF_SEC_E_TICKET_USED, name: 'BF_SEC_E_TICKET_USED', message: 'used' },
      { code: -100003, name: 'DM_NOT_FOUND', message: 'not found' },
      { code: -5, name: 'DM_NOT_FOUND', message: 'not found legacy' },
    ]) {
      todosStore.items = [
        { id: 'td_ghost', projId: 1, convId: 10, botId: 2, kind: 'approval', title: 'Ghost', detail: '', createdAtMs: Date.now() },
      ];
      mockRpcTransport(async (req) => {
        if (req.method === 'sec.todo.answer') return { ok: false, error: errShape };
        if (req.method === 'sec.todo.list') return { ok: true, result: { items: [] } };
        return { ok: true, result: {} };
      });
      await todosStore.answer('td_ghost', 'allow_once');
      await new Promise((r) => setTimeout(r, 0));
      expect(todosStore.items).toHaveLength(0);
    }

    // Network timeout (-1001) MUST NOT evict the valid pending todo
    todosStore.items = [
      { id: 'td_valid', projId: 1, convId: 10, botId: 2, kind: 'approval', title: 'Valid', detail: '', createdAtMs: Date.now() },
    ];
    mockRpcTransport(async (req) => {
      if (req.method === 'sec.todo.answer') {
        return { ok: false, error: { code: -1001, name: 'RPC_TIMEOUT', message: 'timeout' } };
      }
      return { ok: true, result: {} };
    });
    await expect(todosStore.answer('td_valid', 'allow_once')).rejects.toThrow();
    expect(todosStore.items.map((t) => String(t.id))).toEqual(['td_valid']);
  });

  it('T4: tasksStore.answerDecision evicts ghost on BF_TASK_E_DECISION_CLOSED(-208006), BF_TASK_E_NOT_FOUND(-208001), DM_NOT_FOUND(-100003/-5) and settles twin todo', async () => {
    todosStore.init();
    for (const errShape of [
      { code: BF_ERRORS.BF_TASK_E_DECISION_CLOSED, name: 'BF_TASK_E_DECISION_CLOSED', message: 'closed' },
      { code: BF_ERRORS.BF_TASK_E_NOT_FOUND, name: 'BF_TASK_E_NOT_FOUND', message: 'not found' },
      { code: -100003, name: 'DM_NOT_FOUND', message: 'not found' },
    ]) {
      tasksStore.decisions = [
        { id: 99, decisionUid: 'dec_99', projId: 1, question: 'Ship?', options: [], status: 'OPEN', m4TodoId: 'm4_99' },
      ];
      todosStore.items = [
        { id: 'm4_99', projId: 1, convId: 0, botId: 2, kind: 'decision', decisionId: 99, decisionUid: 'dec_99', title: 'Ship?', detail: '', createdAtMs: Date.now() },
      ];
      mockRpcTransport(async (req) => {
        if (req.method === 'task.decision.answer') return { ok: false, error: errShape };
        return { ok: true, result: {} };
      });
      await tasksStore.answerDecision('dec_99', 'yes', '');
      expect(tasksStore.decisions.find((d) => d.decisionUid === 'dec_99')?.status).toBe('CLOSED');
      expect(todosStore.items).toHaveLength(0);
    }

    // Transient network error preserves OPEN decision
    tasksStore.decisions = [
      { id: 100, decisionUid: 'dec_100', projId: 1, question: 'Keep?', options: [], status: 'OPEN' },
    ];
    mockRpcTransport(async (req) => {
      if (req.method === 'task.decision.answer') {
        return { ok: false, error: { code: -1001, name: 'RPC_TIMEOUT', message: 'timeout' } };
      }
      return { ok: true, result: {} };
    });
    await expect(tasksStore.answerDecision('dec_100', 'yes', '')).rejects.toThrow();
    expect(tasksStore.decisions.find((d) => d.decisionUid === 'dec_100')?.status).toBe('OPEN');
  });

  it('T5: opening NotificationDrawer reconciles sec.todo.list + task.decision.list(6153) clearing ghost todos & OPEN decisions; homeScopeAll reconcileAll also calls 6153', async () => {
    const methods: string[] = [];
    todosStore.items = [
      { id: 'ghost_td', projId: 1, convId: 10, botId: 2, kind: 'approval', title: 'Ghost todo', detail: '', createdAtMs: Date.now() - 5000 },
    ];
    tasksStore.decisions = [
      { id: 77, decisionUid: 'dec_ghost', projId: 3, question: 'Ghost decision', options: [], status: 'OPEN' },
    ];

    mockRpcTransport(async (req) => {
      methods.push(req.method);
      if (req.method === 'sec.todo.list') return { ok: true, result: { items: [] } };
      if (req.method === 'task.decision.list') return { ok: true, result: { items: [] } };
      return { ok: true, result: {} };
    });

    const view = render(NotificationDrawer, { open: true, onClose: () => {} });
    await waitFor(() => {
      expect(todosStore.items).toHaveLength(0);
      expect(tasksStore.decisions.filter((d) => d.status === 'OPEN')).toHaveLength(0);
    });
    expect(methods).toContain('sec.todo.list');
    expect(methods).toContain('task.decision.list');
    expect(methods).not.toContain('task.list');
    view.unmount();

    // homeScopeAll reconcileAll also reconciles task.decision.list
    methods.length = 0;
    routerStore.activePane = 'home';
    routerStore.homeScopeAll = true;
    tasksStore.decisions = [
      { id: 88, decisionUid: 'dec_home_ghost', projId: 2, question: 'Home ghost', options: [], status: 'OPEN' },
    ];
    await reconcileAll('ws_reconnect', { force: true });
    expect(methods).toContain('task.decision.list');
    expect(tasksStore.decisions.filter((d) => d.status === 'OPEN')).toHaveLength(0);
  });

  it('T6 (P1-BF651-2): TOPIC_TODO/TASK sync events and id=0/negative/empty pushes never enqueue phantom red-badge items', async () => {
    const refreshMethods: string[] = [];
    mockRpcTransport(async (req) => {
      refreshMethods.push(req.method);
      if (req.method === 'sec.todo.list') return { ok: true, result: { items: [] } };
      if (req.method === 'task.decision.list') return { ok: true, result: { items: [] } };
      return { ok: true, result: {} };
    });

    // 1. normalizeTodoItem rejects 0 / '0' / negative / empty IDs
    expect(normalizeTodoItem({ id: 0, kind: 'approval', title: 'Ghost 0' })).toBeNull();
    expect(normalizeTodoItem({ todo_id: '0', kind: 'approval', title: 'Ghost str 0' })).toBeNull();
    expect(normalizeTodoItem({ id: -1, kind: 'approval', title: 'Ghost neg' })).toBeNull();
    expect(normalizeTodoItem({ todo_id: '   ', kind: 'approval', title: 'Ghost blank' })).toBeNull();
    expect(normalizeTodoItem({ todo_id: 'td_ok', kind: 'approval', title: 'Real' })?.id).toBe('td_ok');

    // 2. TOPIC_TODO sync pushes (including exact C11 M3 live payload {event:'sync',kind:'sync',id:0,proj_id:0})
    //    reconcile via sec.todo.list and NEVER enqueue phantom todos
    todosStore.ingestTodoPush({ event: 'sync', kind: 'sync', id: 0, proj_id: 0 });
    todosStore.ingestTodoPush({ kind: 'sync', id: 42, proj_id: 1 });
    todosStore.ingestTodoPush({ action: 'sync', todo_id: '0', kind: 'approval', title: 'sync' });
    todosStore.ingestTodoPush({ event: 'todo_sync', id: 0 });
    todosStore.ingestTodoPush({ event: 'sync_applied', id: '0' });
    // 3. Non-sync pushes with id=0 / todo_id=0 / negative id are also blocked even with kind & title
    todosStore.ingestTodoPush({ id: 0, kind: 'approval', title: 'Phantom zero id' });
    todosStore.ingestTodoPush({ todo_id: '0', kind: 'question', title: 'Phantom zero str' });
    todosStore.ingestTodoPush({ todo_id: -5, kind: 'approval', title: 'Phantom neg' });
    expect(todosStore.items).toHaveLength(0);

    await waitFor(() => {
      expect(refreshMethods).toContain('sec.todo.list');
    });

    // 4. TOPIC_TASK sync & id=0/decision_uid='0' never enqueue phantom OPEN decisions
    tasksStore.handleTaskPush({ event: 'sync', id: 0 });
    tasksStore.handleTaskPush({ event: 'decision_created', id: 0, decision_uid: '0', question: 'Ghost dec' });
    tasksStore.handleTaskPush({ event: 'decision_created', id: -2, decision_uid: '-2', question: 'Ghost neg dec' });
    expect(tasksStore.decisions).toHaveLength(0);
    await waitFor(() => {
      expect(refreshMethods).toContain('task.decision.list');
    });
  });
});

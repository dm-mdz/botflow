import { render, waitFor } from '@testing-library/svelte';
import { beforeEach, describe, expect, it, vi } from 'vitest';
import { rpcClient } from '../rpc/client';
import { botTaskPlanStore } from '../bindings/bot_task_plan_cache.svelte';
import { tasksStore, type TaskItem } from '../bindings/tasks.svelte';
import { buildTaskListParams } from '../bindings/tasks_rpc_ops';
import { workspaceStore, type BotItem } from '../bindings/workspace.svelte';
import { normalizeBot } from '../bindings/workspace_normalizers';
import { buildDynamicTaskState } from '../components/workbench/workbench/bot_dynamic_model';
import BotDynamicTab from '../components/workbench/workbench/BotDynamicTab.svelte';

function makeTask(id: number, rawStatus: 'TODO' | 'ACCEPTED', assigneeBotId: number): TaskItem {
  return {
    id,
    projId: 43430,
    batchId: null,
    title: `Task #${id}`,
    description: '',
    status: rawStatus === 'ACCEPTED' ? 'DONE' : 'OPEN',
    assigneeBotId,
    updatedAtMs: 1_700_000_000_000 + id,
  };
}

function makeRawTask(id: number, status: 'TODO' | 'ACCEPTED', assigneeBotId: number): Record<string, unknown> {
  return {
    id,
    proj_id: 43430,
    title: `Task #${id}`,
    status,
    assignee_bot_id: assigneeBotId,
    updated_at_ms: 1_700_000_000_000 + id,
  };
}

function makeBot(id: number, name: string, isManager: boolean): BotItem {
  return normalizeBot({
    id,
    proj_id: 43430,
    name,
    is_manager: isManager,
    org_role: 'worker',
    vendor: 'claude',
    model: 'claude-sonnet-4',
    perm_mode: 'default',
  });
}

describe('BF-685 BotDynamicTab / BotTaskPlanCard per-bot task.list(assignee_bot_id) parity', () => {
  beforeEach(() => {
    vi.restoreAllMocks();
    botTaskPlanStore.reset();
    tasksStore.resetForHostSwitch();
    workspaceStore.bots = [];
    workspaceStore.projects = [];
  });

  it('buildTaskListParams serializes assignee_bot_id when provided and omits it when absent', () => {
    expect(buildTaskListParams(43430, { assigneeBotId: 86887, compact: true, doneLimit: 20 })).toEqual({
      proj_id: 43430,
      assignee_bot_id: 86887,
      done_limit: 20,
      compact: true,
    });
    expect(buildTaskListParams(43430, { compact: true, doneLimit: 20 })).toEqual({
      proj_id: 43430,
      done_limit: 20,
      compact: true,
    });
    expect(buildTaskListParams(43430, { assigneeBotId: 86887, status: 'ACCEPTED', limit: 20, offset: 0 })).toEqual({
      proj_id: 43430,
      assignee_bot_id: 86887,
      status: 'ACCEPTED',
      limit: 20,
      offset: 0,
    });
  });

  it('exposes formalScope project for Director & low-volume Worker (<2), and bot for Worker (>=2)', () => {
    const director = makeBot(86883, 'Director', true);
    const worker = makeBot(86887, 'QC', false);
    const tasks = [
      makeTask(1, 'TODO', 86883),
      makeTask(2, 'TODO', 86883),
      makeTask(3, 'ACCEPTED', 86887),
    ];
    const dirState = buildDynamicTaskState({
      projId: 43430, bot: director, isDirector: true, isBusy: false, formalTasks: tasks,
      activeStreams: [], pendingTodos: [], conversations: [], listMsgsByConv: () => [],
    });
    const workerRichState = buildDynamicTaskState({
      projId: 43430, bot: worker, isDirector: false, isBusy: false, formalTasks: tasks,
      botFormalTasks: [makeTask(10, 'TODO', 86887), makeTask(11, 'ACCEPTED', 86887)],
      botFormalTotalCount: 149,
      activeStreams: [], pendingTodos: [], conversations: [], listMsgsByConv: () => [],
    });
    const workerLowState = buildDynamicTaskState({
      projId: 43430, bot: worker, isDirector: false, isBusy: false, formalTasks: tasks,
      botFormalTasks: [makeTask(3, 'ACCEPTED', 86887)],
      botFormalTotalCount: 1,
      activeStreams: [], pendingTodos: [], conversations: [], listMsgsByConv: () => [],
    });
    expect(dirState.formalScope).toBe('project');
    expect(workerRichState.formalScope).toBe('bot');
    expect(workerLowState.formalScope).toBe('project');
  });

  it('Director stays exact (932/993) with 0 per-bot task.list RPCs before and after Home loadMoreDone', async () => {
    const director = makeBot(86883, 'Director', true);
    workspaceStore.bots = [director];
    tasksStore.tasks = [
      ...Array.from({ length: 61 }, (_, i) => makeTask(i + 1, 'TODO', 86887)),
      ...Array.from({ length: 20 }, (_, i) => makeTask(100 + i, 'ACCEPTED', 86887)),
    ];
    tasksStore.summaryByProj = {
      43430: {
        totalCount: 993,
        activeCount: 61,
        doneTotalCount: 932,
        doneReturned: 20,
        hasMoreDone: true,
        countsByStatus: { todo: 52, review: 9, done: 932 },
      },
    };
    const perBotCalls: Record<string, unknown>[] = [];
    vi.spyOn(rpcClient, 'call').mockImplementation(async (method, params) => {
      if (method === 'task.list') {
        const p = (params ?? {}) as Record<string, unknown>;
        if (p.assignee_bot_id) perBotCalls.push(p);
        if (p.status === 'ACCEPTED') {
          return {
            items: Array.from({ length: 50 }, (_, i) => makeRawTask(500 + i, 'ACCEPTED', 86887)),
            total_count: 932,
            has_more: true,
            compact: true,
          } as never;
        }
      }
      return { content: '' } as never;
    });

    const view = render(BotDynamicTab, { projId: 43430, bot: director });
    const checkCounts = () => {
      const count = view.getByTestId('bot-task-plan-count').textContent?.trim();
      const boardText = (view.getByTestId('bot-task-plan-board').textContent ?? '').replace(/\s+/g, ' ');
      expect(count).toBe('(932/993)');
      expect(boardText).toContain('待做 61');
      expect(boardText).toContain('已完成 932');
      expect(boardText).not.toContain('(20/81)');
    };
    checkCounts();

    await tasksStore.loadMoreDone(43430, 50);
    await Promise.resolve();
    checkCounts();
    expect(perBotCalls).toHaveLength(0);
    view.unmount();
  });

  it('Worker fetches single-flight per-bot task.list(assignee_bot_id), renders exact (144/149) invariant across loadMoreDone, and refreshes only on real task mutation', async () => {
    const worker = makeBot(86887, 'QC', false);
    workspaceStore.bots = [worker];
    const initialProjTasks = [
      ...Array.from({ length: 5 }, (_, i) => makeTask(i + 1, 'TODO', 86887)),
      ...Array.from({ length: 2 }, (_, i) => makeTask(100 + i, 'ACCEPTED', 86887)),
      ...Array.from({ length: 18 }, (_, i) => makeTask(150 + i, 'ACCEPTED', 86886)),
    ];
    tasksStore.tasks = initialProjTasks;
    tasksStore.summaryByProj = {
      43430: {
        totalCount: 993,
        activeCount: 61,
        doneTotalCount: 932,
        doneReturned: 20,
        hasMoreDone: true,
        countsByStatus: { todo: 52, review: 9, done: 932 },
      },
    };

    let botDoneTotal = 144;
    let botActiveTotal = 5;
    const perBotCalls: Record<string, unknown>[] = [];
    vi.spyOn(rpcClient, 'call').mockImplementation(async (method, params) => {
      if (method === 'task.list') {
        const p = (params ?? {}) as Record<string, unknown>;
        if (p.assignee_bot_id === 86887) {
          perBotCalls.push(p);
          return {
            items: [
              ...Array.from({ length: botActiveTotal }, (_, i) => makeRawTask(i + 1, 'TODO', 86887)),
              ...Array.from({ length: 20 }, (_, i) => makeRawTask(1000 + i, 'ACCEPTED', 86887)),
            ],
            active_count: botActiveTotal,
            done_total_count: botDoneTotal,
            total_count: botActiveTotal + botDoneTotal,
            done_returned: 20,
            has_more_done: true,
            counts_by_status: { todo: botActiveTotal, done: botDoneTotal },
            compact: true,
          } as never;
        }
        if (p.status === 'ACCEPTED') {
          return {
            items: Array.from({ length: 8 }, (_, i) => makeRawTask(2000 + i, 'ACCEPTED', 86887)),
            total_count: 932,
            has_more: true,
            compact: true,
          } as never;
        }
      }
      return { content: '' } as never;
    });

    const view = render(BotDynamicTab, { projId: 43430, bot: worker });

    await waitFor(() => {
      expect(view.getByTestId('bot-task-plan-count').textContent?.trim()).toBe('(144/149)');
    });
    const beforeBoard = (view.getByTestId('bot-task-plan-board').textContent ?? '').replace(/\s+/g, ' ');
    expect(beforeBoard).toContain('待做 5');
    expect(beforeBoard).toContain('已完成 144');
    expect(beforeBoard).not.toContain('(2/7)');
    expect(perBotCalls).toEqual([
      { proj_id: 43430, assignee_bot_id: 86887, done_limit: 20, compact: true },
    ]);
    // Must NEVER overwrite project-wide tasksStore.tasks or summaryByProj
    expect(tasksStore.tasks).toHaveLength(initialProjTasks.length);
    expect(tasksStore.summaryByProj[43430]?.totalCount).toBe(993);

    // Home Load More completed adds 8 more DONE rows assigned to worker 86887
    await tasksStore.loadMoreDone(43430, 50);
    await Promise.resolve();

    expect(view.getByTestId('bot-task-plan-count').textContent?.trim()).toBe('(144/149)');
    const afterLoadMoreBoard = (view.getByTestId('bot-task-plan-board').textContent ?? '').replace(/\s+/g, ' ');
    expect(afterLoadMoreBoard).toContain('待做 5');
    expect(afterLoadMoreBoard).toContain('已完成 144');
    expect(afterLoadMoreBoard).not.toContain('(10/15)');
    // Load-more pagination must NOT re-fetch per-bot plan
    expect(perBotCalls).toHaveLength(1);

    // Real task mutation push triggers single-flight refresh to authoritative new SQL totals
    botDoneTotal = 145;
    botActiveTotal = 4;
    tasksStore.handleTaskPush({ event: 'task_accepted', proj_id: 43430 });

    await waitFor(() => {
      expect(view.getByTestId('bot-task-plan-count').textContent?.trim()).toBe('(145/149)');
    });
    expect(perBotCalls).toHaveLength(2);
    view.unmount();
  });

  it('Worker with per-bot total_count < 2 falls back cleanly to project summary (932/993)', async () => {
    const newWorker = makeBot(86899, 'NewBot', false);
    workspaceStore.bots = [newWorker];
    tasksStore.tasks = [makeTask(1, 'TODO', 86899), makeTask(2, 'ACCEPTED', 86887)];
    tasksStore.summaryByProj = {
      43430: {
        totalCount: 993,
        activeCount: 61,
        doneTotalCount: 932,
        doneReturned: 20,
        hasMoreDone: true,
        countsByStatus: { todo: 61, done: 932 },
      },
    };
    vi.spyOn(rpcClient, 'call').mockImplementation(async (method, params) => {
      if (method === 'task.list' && (params as Record<string, unknown>)?.assignee_bot_id === 86899) {
        return {
          items: [makeRawTask(1, 'TODO', 86899)],
          active_count: 1,
          done_total_count: 0,
          total_count: 1,
          done_returned: 0,
          has_more_done: false,
          counts_by_status: { todo: 1 },
          compact: true,
        } as never;
      }
      return { content: '' } as never;
    });

    const view = render(BotDynamicTab, { projId: 43430, bot: newWorker });
    await waitFor(() => {
      expect(view.getByTestId('bot-task-plan-count').textContent?.trim()).toBe('(932/993)');
    });
    const boardText = (view.getByTestId('bot-task-plan-board').textContent ?? '').replace(/\s+/g, ' ');
    expect(boardText).toContain('待做 61');
    expect(boardText).toContain('已完成 932');
    view.unmount();
  });

  it('QA-R1 P2-1: botTaskPlanStore blocks stale out-of-order rev overwrite and allows same-rev retry after transient RPC error', async () => {
    // 1) Transient RPC error clears attemptedRev so same-rev retry succeeds, then cached on success
    let calls = 0;
    const callSpy = vi.spyOn(rpcClient, 'call').mockImplementation(async () => {
      calls += 1;
      if (calls === 1) throw new Error('transient network error');
      return {
        items: [makeRawTask(1, 'TODO', 86887), makeRawTask(2, 'ACCEPTED', 86887)],
        active_count: 1,
        done_total_count: 147,
        total_count: 148,
        done_returned: 1,
        has_more_done: true,
        counts_by_status: { todo: 1, done: 147 },
        compact: true,
      } as never;
    });

    const first = await botTaskPlanStore.ensure(43430, 86887, 0);
    expect(first).toBeNull();
    expect(calls).toBe(1);

    // Retry with same rev=0 MUST execute and succeed
    const retried = await botTaskPlanStore.ensure(43430, 86887, 0);
    expect(retried?.summary?.totalCount).toBe(148);
    expect(calls).toBe(2);

    // Subsequent call at same rev=0 hits cache with 0 extra RPCs
    const cached = await botTaskPlanStore.ensure(43430, 86887, 0);
    expect(cached?.summary?.totalCount).toBe(148);
    expect(calls).toBe(2);

    // 2) Out-of-order late rev=1 response MUST NOT overwrite newer completed rev=2 entry
    let resolveRev1!: (val: unknown) => void;
    let resolveRev2!: (val: unknown) => void;
    callSpy.mockImplementationOnce(() => new Promise((r) => { resolveRev1 = r; }) as never);
    callSpy.mockImplementationOnce(() => new Promise((r) => { resolveRev2 = r; }) as never);

    const pRev1 = botTaskPlanStore.ensure(43430, 86887, 1);
    const pRev2 = botTaskPlanStore.ensure(43430, 86887, 2);

    resolveRev2({
      items: [makeRawTask(10, 'ACCEPTED', 86887)],
      active_count: 0,
      done_total_count: 150,
      total_count: 150,
      done_returned: 1,
      has_more_done: true,
      counts_by_status: { done: 150 },
      compact: true,
    });
    const res2 = await pRev2;
    expect(res2?.rev).toBe(2);
    expect(botTaskPlanStore.get(43430, 86887)?.summary?.doneTotalCount).toBe(150);

    // Late rev=1 arrives after rev=2 -> must be ignored!
    resolveRev1({
      items: [makeRawTask(11, 'TODO', 86887)],
      active_count: 1,
      done_total_count: 149,
      total_count: 150,
      done_returned: 0,
      has_more_done: true,
      counts_by_status: { todo: 1, done: 149 },
      compact: true,
    });
    await pRev1;
    expect(botTaskPlanStore.get(43430, 86887)?.rev).toBe(2);
    expect(botTaskPlanStore.get(43430, 86887)?.summary?.doneTotalCount).toBe(150);
  });
});

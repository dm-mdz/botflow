import { afterEach, describe, expect, it, vi } from 'vitest';
import { mockRpcTransport } from '../../__tests__/test_harness';
import type { RpcTransportRequest } from '../../rpc/client';
import { dispatchHomeDecisionAnswer } from '../../shells/wide/home/home_task_board_helpers';
import { tasksStore } from '../tasks.svelte';
import { normalizeDecision } from '../tasks_normalizers';
import { todosStore } from '../todos.svelte';

function parseParams(req: RpcTransportRequest): Record<string, unknown> {
  if (!req.bodyBytes || req.bodyBytes.byteLength === 0) return {};
  try {
    const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as {
      params?: Record<string, unknown>;
    };
    return parsed.params ?? {};
  } catch {
    return {};
  }
}

describe('BF-638 P0-6, P1-3 & R-4: decision_uid authority, multi-project isolation & todos tombstone', () => {
  afterEach(() => {
    vi.useRealTimers();
    mockRpcTransport(null);
    tasksStore.tasks = [];
    tasksStore.decisions = [];
    tasksStore.schedules = [];
    tasksStore.pausedScopes = [];
    todosStore.items = [];
  });

  it('P0-6 + R-4: answerDecision sends canonical decision_uid on 6155 and home-task-board-helpers passes decisionUid', async () => {
    const dec = normalizeDecision(
      {
        id: 41,
        proj_id: 1,
        decision_uid: 'dec_uid_41',
        question: 'Choose approach',
        options: ['Option A', 'Option B'],
        status: 'OPEN',
      },
      1,
    );
    expect(dec.decisionUid).toBe('dec_uid_41');
    tasksStore.decisions = [dec];

    const calls: Array<{ method: string; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      calls.push({ method: req.method, params: parseParams(req) });
      return { ok: true, result: { ok: true } };
    });

    await dispatchHomeDecisionAnswer(dec, 'Option A');

    const ansCall = calls.find((c) => c.method === 'task.decision.answer');
    expect(ansCall).toBeTruthy();
    expect(ansCall?.params.decision_uid).toBe('dec_uid_41');
    expect(ansCall?.params.opt).toBe('Option A');
    expect(tasksStore.decisions[0]?.status).toBe('ANSWERED');
  });

  it('P1-3: tasksStore.refresh(projB) partition-merges decisions & schedules without wiping projA', async () => {
    mockRpcTransport(async (req) => {
      const p = parseParams(req);
      const pid = Number(p.proj_id ?? 0);
      if (req.method === 'task.list') return { ok: true, result: { items: [] } };
      if (req.method === 'task.decision.list') {
        return {
          ok: true,
          result: {
            items: [{ id: pid * 10, proj_id: pid, decision_uid: `dec_p${pid}`, question: `Q${pid}`, options: ['A'], status: 'OPEN' }],
          },
        };
      }
      if (req.method === 'task.schedule.list') {
        return {
          ok: true,
          result: {
            items: [{ id: pid * 100, proj_id: pid, name: `Sched${pid}`, cron_expr: '0 * * * *', bot_id: 1, prompt: 'run', enabled: true }],
          },
        };
      }
      return { ok: true, result: {} };
    });

    await tasksStore.refresh(1);
    await tasksStore.refresh(2);

    expect(tasksStore.decisions.map((d) => d.decisionUid).sort()).toEqual(['dec_p1', 'dec_p2']);
    expect(tasksStore.schedules.map((s) => s.projId).sort()).toEqual([1, 2]);
  });

  it('P1-3: todosStore.refresh() retains in-flight live-pushed pending todos and suppresses tombstoned answered todos for 15s TTL', async () => {
    vi.useFakeTimers();
    todosStore.items = [
      { id: 'td_to_answer', projId: 1, convId: 10, botId: 2, kind: 'approval', title: 'Answer me', detail: '', createdAtMs: Date.now() },
    ];

    mockRpcTransport(async (req) => {
      if (req.method === 'sec.todo.answer') return { ok: true, result: { ok: true } };
      if (req.method === 'sec.todo.list') {
        // Simulate an in-flight live push arriving while sec.todo.list is executing!
        todosStore.ingestTodoPush({
          todo_id: 'td_live_remote',
          proj_id: 1,
          conv_id: 10,
          bot_id: 2,
          kind: 'approval',
          title: 'Live pushed',
          status: 'pending',
        });
        // Stale server list still contains td_to_answer and omits live-pushed td_live_remote!
        return {
          ok: true,
          result: {
            items: [
              { id: 'td_to_answer', proj_id: 1, conv_id: 10, bot_id: 2, kind: 'approval', title: 'Answer me', status: 'pending' },
              { id: 'td_server_1', proj_id: 1, conv_id: 10, bot_id: 2, kind: 'approval', title: 'Server item', status: 'pending' },
            ],
          },
        };
      }
      return { ok: true, result: {} };
    });

    await todosStore.answer('td_to_answer', 'allow_once');
    await todosStore.refresh();

    const ids = todosStore.items.map((t) => String(t.id)).sort();
    expect(ids).toEqual(['td_live_remote', 'td_server_1']);
    expect(ids).not.toContain('td_to_answer');
  });
});

import { cleanup, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { routerStore } from '../bindings/router.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { todosStore } from '../bindings/todos.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeProject } from '../bindings/workspace_normalizers';
import ApprovalsCenterPane from '../components/workbench/tasks/ApprovalsCenterPane.svelte';
import { mockRpcTransport, resetTestHarness } from './test_harness';

function decodeRpcMethod(req: { bodyBytes: Uint8Array }): string {
  const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { method?: string };
  return parsed.method ?? '';
}

describe('BF-1049 (P1): createDecision + WS decision_created race deduplication (zero Svelte 5 each_key_duplicate)', () => {
  beforeEach(() => {
    resetTestHarness();
    tasksStore.resetForHostSwitch();
    todosStore.items = [];
    const proj = normalizeProject({ id: 7, name: 'RaceProj', work_dir: '/tmp/race', manager_bot_id: 11 });
    workspaceStore.projects = [proj];
    routerStore.projId = 7;
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
  });

  it('1) WS decision_created arriving BEFORE createDecision RPC resolves yields exactly 1 decision and mounted ApprovalsCenterPane renders with 0 errors', async () => {
    let resolveCreateRpc!: (val: { ok: boolean; result: Record<string, unknown> }) => void;
    mockRpcTransport((req) => {
      const method = decodeRpcMethod(req);
      if (method === 'task.decision.create') {
        return new Promise((res) => { resolveCreateRpc = res; });
      }
      if (method === 'task.decision.list') {
        return Promise.resolve({
          ok: true,
          result: {
            items: [{
              id: 901,
              decision_uid: 'dec_901',
              proj_id: 7,
              question: '是否切入 Build 7？',
              options: ['同意', '拒绝'],
              status: 'OPEN',
            }],
          },
        });
      }
      return Promise.resolve({ ok: true, result: { items: [] } });
    });

    // Mount ApprovalsCenterPane on 'decisions' tab (uses {#each openDecisions as d (d.id)})
    const view = render(ApprovalsCenterPane, { projId: 7, initialTab: 'decisions' });
    await tick();

    // Start createDecision RPC (in-flight)
    const createPromise = tasksStore.createDecision(7, '是否切入 Build 7？', ['同意', '拒绝']);

    // Server broadcasts WS decision_created BEFORE the RPC response returns
    tasksStore.handleTaskPush({
      event: 'decision_created',
      proj_id: 7,
      decision: {
        id: 901,
        decision_uid: 'dec_901',
        proj_id: 7,
        question: '是否切入 Build 7？',
        options: ['同意', '拒绝'],
        status: 'OPEN',
      },
    });
    await tick();
    expect(tasksStore.decisions).toHaveLength(1);

    // Now the createDecision RPC resolves with the SAME decision id=901 / decision_uid='dec_901'
    resolveCreateRpc({
      ok: true,
      result: {
        id: 901,
        decision_uid: 'dec_901',
        proj_id: 7,
        question: '是否切入 Build 7？',
        options: ['同意', '拒绝'],
        status: 'OPEN',
      },
    });
    await createPromise;
    await tick();

    // Strictly 1 decision (0 duplicate IDs) and ApprovalsCenterPane stays alive with 1 card
    expect(tasksStore.decisions).toHaveLength(1);
    expect(tasksStore.decisions[0]?.id).toBe(901);
    expect(new Set(tasksStore.decisions.map((d) => d.id)).size).toBe(1);
    expect(screen.getAllByText('是否切入 Build 7？')).toHaveLength(1);
    view.unmount();
  });

  it('2) refreshDecisions deduplicates a projId=0 WS decision_created push against authoritative projId=7 list response', async () => {
    mockRpcTransport((req) => {
      if (decodeRpcMethod(req) === 'task.decision.list') {
        return Promise.resolve({
          ok: true,
          result: {
            items: [
              { id: 902, decision_uid: 'dec_902', proj_id: 7, question: '发布审批', options: ['通过'], status: 'OPEN' },
              { id: 902, decision_uid: 'dec_902', proj_id: 7, question: '发布审批', options: ['通过'], status: 'OPEN' },
            ],
          },
        });
      }
      return Promise.resolve({ ok: true, result: { items: [] } });
    });

    // WS push arrives missing proj_id (normalizes to projId=0)
    tasksStore.handleTaskPush({
      event: 'decision_created',
      decision: { id: 902, decision_uid: 'dec_902', question: '发布审批', options: ['通过'], status: 'OPEN' },
    });
    expect(tasksStore.decisions).toHaveLength(1);
    expect(tasksStore.decisions[0]?.projId).toBe(0);

    // Authoritative refreshDecisions([7]) must merge/dedupe instead of duplicating id=902
    await tasksStore.refreshDecisions([7]);
    expect(tasksStore.decisions).toHaveLength(1);
    expect(tasksStore.decisions[0]?.id).toBe(902);
    expect(tasksStore.decisions[0]?.projId).toBe(7);
  });
});

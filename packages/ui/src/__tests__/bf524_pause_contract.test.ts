import { describe, expect, it } from 'vitest';
import { routerStore } from '../bindings/router.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { mockRpcTransport } from './test_harness';

describe('BF-524 UI: pauseScope/resumeScope proj_id contract, paused_scopes replay & TOPIC_TASK push', () => {
  it('TC-L1-07: sends non-zero proj_id for bot/task/project pauseScope & resumeScope and hydrates paused_scopes on refresh', async () => {
    workspaceStore.projects = [
      {
        id: 9,
        projUid: 'proj-uid-9',
        name: '核心项目',
        description: '',
        workspacePath: '/p9',
        archived: false,
        managerBotId: 101,
        stages: [],
        homeModulesOrder: [],
      },
    ];
    workspaceStore.bots = [
      {
        id: 101,
        projId: 9,
        groupId: null,
        name: '研发',
        role: 'dev',
        vendor: 'claude',
        model: 'claude-sonnet-4-5',
        reasoningTier: 'medium',
        permMode: 'default',
        isManager: true,
        sortOrder: 0,
        hidden: false,
        pinned: false,
        handoffSummary: '',
        execDeviceId: 'dev-1',
        bindEpoch: 1,
        extraDirs: [],
      },
    ];
    routerStore.projId = 9;
    tasksStore.pausedScopes = [];
    tasksStore.tasks = [
      {
        id: 501,
        projId: 9,
        title: 'Task 501',
        description: '',
        status: 'OPEN',
        assigneeBotId: 101,
        batchId: null,
        updatedAtMs: Date.now(),
      },
    ];

    const sentCalls: Array<{ method: string; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      const body =
        req.bodyBytes.byteLength > 0
          ? (JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: Record<string, unknown> })
          : {};
      const params = body.params ?? {};
      sentCalls.push({ method: req.method, params });
      if (req.method === 'task.list') {
        return {
          ok: true,
          result: {
            items: [],
            paused_scopes: [
              { scope_type: 'bot', scope_id: '101', proj_id: 9, reason: '维护', paused_ms: 1700000000000 },
              { scope_type: 'project', scope_id: 'proj-uid-9', proj_id: 9, paused_ms: 1700000000100 },
            ],
          },
        };
      }
      return { ok: true, result: { ok: true, items: [] } };
    });

    await tasksStore.pauseScope('bot', 101);
    await tasksStore.pauseScope('task', 501);
    await tasksStore.pauseScope('project', 9, 9);

    const pauseCalls = sentCalls.filter((c) => c.method === 'task.pause');
    expect(pauseCalls).toHaveLength(3);
    expect(pauseCalls[0]!.params).toMatchObject({ proj_id: 9, scope_type: 'bot', scope_id: '101' });
    expect(pauseCalls[1]!.params).toMatchObject({ proj_id: 9, scope_type: 'task', scope_id: '501' });
    expect(pauseCalls[2]!.params).toMatchObject({ proj_id: 9, scope_type: 'project', scope_id: '9' });
    expect(tasksStore.isScopePaused('bot', 101)).toBe(true);
    expect(tasksStore.isScopePaused('task', 501)).toBe(true);
    expect(tasksStore.isScopePaused('project', 9)).toBe(true);

    await tasksStore.resumeScope('task', 501);
    const resumeCall = sentCalls.find((c) => c.method === 'task.resume');
    expect(resumeCall?.params).toMatchObject({ proj_id: 9, scope_type: 'task', scope_id: '501' });
    expect(tasksStore.isScopePaused('task', 501)).toBe(false);

    // Refresh hydrates paused_scopes from task.list top-level response (survives reload)
    tasksStore.pausedScopes = [];
    await tasksStore.refresh(9);
    expect(tasksStore.isScopePaused('bot', 101)).toBe(true);
    expect(tasksStore.isScopePaused('project', 9)).toBe(true);
  });

  it('TC-L1-09: consumes TOPIC_TASK pause_changed push payloads in real time', () => {
    tasksStore.pausedScopes = [];
    tasksStore.handleTaskPush({
      kind: 'pause_changed',
      proj_id: 9,
      scope_type: 'bot',
      scope_id: '101',
      paused: true,
      reason: '人工暂停',
    });
    expect(tasksStore.isScopePaused('bot', 101)).toBe(true);

    tasksStore.handleTaskPush({
      event: 'pause_changed',
      proj_id: 9,
      scope_type: 'bot',
      scope_id: '101',
      paused: false,
    });
    expect(tasksStore.isScopePaused('bot', 101)).toBe(false);
  });
});

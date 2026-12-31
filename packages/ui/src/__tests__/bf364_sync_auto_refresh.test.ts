import { render } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import App from '../app/App.svelte';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { chatStore } from '../bindings/chat.svelte';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { mockRpcTransport, resetTestHarness } from './test_harness';

describe('BF-364 cross-device sync push auto-refresh', () => {
  beforeEach(() => {
    resetTestHarness();
    vi.useFakeTimers();
    workspaceStore.projects = [];
    workspaceStore.bots = [];
    workspaceStore.groups = [];
    workspaceStore.roles = [];
    chatStore.conversations = [];
    chatStore.messagesByConv = {};
    routerStore.projId = 0;
    routerStore.convId = 0;
    workspaceStore.init();
    chatStore.init();
  });

  afterEach(() => {
    resetTestHarness();
    vi.useRealTimers();
  });

  it('debounces TOPIC_PROJ and TOPIC_BOT sync pushes into chat.snapshot reload', async () => {
    let snapshotCalls = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.snapshot') {
        snapshotCalls += 1;
        return {
          ok: true,
          result: {
            projects: [
              { id: 1, proj_uid: 'proj-demo', name: '临时体验项目 · Demo', manager_bot_id: 2 },
            ],
            bots: [
              { id: 1, proj_id: 1, name: '演示·AGY', vendor: 'agy' },
              { id: 2, proj_id: 1, name: '架构·青岚', vendor: 'claude' },
            ],
            groups: [],
            roles: [],
          },
        };
      }
      return { ok: true, result: {} };
    });

    // Core sends {event:'sync', proj_id:0, proj_uid:''} on TOPIC_PROJ and {event:'sync'} on TOPIC_BOT
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_PROJ,
      payload: { event: 'sync', proj_id: 0, proj_uid: '' },
    });
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_BOT,
      payload: { event: 'sync' },
    });

    expect(snapshotCalls).toBe(0);
    await vi.advanceTimersByTimeAsync(820);

    expect(snapshotCalls).toBe(1);
    expect(workspaceStore.projects).toHaveLength(1);
    expect(workspaceStore.projects[0]?.name).toBe('临时体验项目 · Demo');
    expect(workspaceStore.bots).toHaveLength(2);
    expect(workspaceStore.getBot(2)?.isManager).toBe(true);
    expect(workspaceStore.getBot(1)?.isManager).toBe(false);
  });

  it('debounces TOPIC_CONV and TOPIC_MSG sync pushes to reload conversations and history', async () => {
    routerStore.projId = 1;
    routerStore.convId = 10;
    let convListCalls = 0;
    let historyCalls = 0;

    mockRpcTransport(async (req) => {
      if (req.method === 'chat.conv.list') {
        convListCalls += 1;
        return {
          ok: true,
          result: {
            items: [{ id: 10, proj_id: 1, kind: 'direct', title: '架构·青岚', bots: [2] }],
          },
        };
      }
      if (req.method === 'chat.msg.history') {
        historyCalls += 1;
        return {
          ok: true,
          result: {
            items: [
              {
                id: 100,
                conv_id: 10,
                conv_seq: 1,
                sender_type: 'human',
                body_text: '远端同步到达的真实消息',
                status: 'done',
              },
            ],
          },
        };
      }
      return { ok: true, result: {} };
    });

    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_CONV,
      payload: { event: 'sync' },
    });
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_MSG,
      payload: { event: 'sync' },
    });

    expect(convListCalls).toBe(0);
    expect(historyCalls).toBe(0);
    await vi.advanceTimersByTimeAsync(820);

    expect(convListCalls).toBe(1);
    expect(historyCalls).toBe(1);
    expect(chatStore.conversationsByProject(1)).toHaveLength(1);
    expect(chatStore.getMessages(10)).toHaveLength(1);
    expect(chatStore.getMessages(10)[0]?.content).toBe('远端同步到达的真实消息');
  });

  it('App cold-start auto-selects synced project and loads convs/history on TOPIC_DEV sync_applied', async () => {
    let synced = false;
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.snapshot') {
        if (!synced) {
          return { ok: true, result: { projects: [], bots: [], groups: [], roles: [] } };
        }
        return {
          ok: true,
          result: {
            projects: [
              { id: 1, proj_uid: 'proj-demo', name: '临时体验项目 · Demo', manager_bot_id: 2 },
            ],
            bots: [
              { id: 1, proj_id: 1, name: '演示·AGY', vendor: 'agy' },
              { id: 2, proj_id: 1, name: '架构·青岚', vendor: 'claude' },
            ],
            groups: [],
            roles: [],
          },
        };
      }
      if (req.method === 'chat.conv.list') {
        return {
          ok: true,
          result: {
            items: synced ? [{ id: 11, proj_id: 1, kind: 'direct', title: '架构·青岚', bots: [2] }] : [],
          },
        };
      }
      if (req.method === 'chat.msg.history') {
        return {
          ok: true,
          result: {
            items: synced
              ? [
                  {
                    id: 201,
                    conv_id: 11,
                    conv_seq: 1,
                    sender_type: 'human',
                    body_text: '冷启空屏自动同步消息',
                    status: 'done',
                  },
                ]
              : [],
          },
        };
      }
      return { ok: true, result: { items: [], nodes: [] } };
    });

    const view = render(App);
    try {
      await vi.advanceTimersByTimeAsync(50);
      expect(workspaceStore.projects).toHaveLength(0);
      expect(routerStore.projId).toBe(0);

      // Remote sync completes on core and emits TOPIC_DEV {event:'sync_applied'}
      synced = true;
      await pushRouter.handleMessage({
        topic: TOPICS.TOPIC_DEV,
        payload: { event: 'sync_applied', entity_type: 'delta', count: 28 },
      });

      // BF-638 P2-5 raised scheduleSyncAppliedRefresh debounce from 250ms -> 500ms.
      await vi.advanceTimersByTimeAsync(550);

      expect(workspaceStore.projects).toHaveLength(1);
      expect(routerStore.projId).toBe(1);
      expect(routerStore.convId).toBe(11);
      expect(chatStore.conversationsByProject(1)).toHaveLength(1);
      expect(chatStore.getMessages(11)).toHaveLength(1);
      expect(chatStore.getMessages(11)[0]?.content).toBe('冷启空屏自动同步消息');
    } finally {
      view.unmount();
    }
  });
});

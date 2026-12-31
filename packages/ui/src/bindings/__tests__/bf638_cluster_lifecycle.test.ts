import { afterEach, describe, expect, it, vi } from 'vitest';
import { mockRpcTransport } from '../../__tests__/test_harness';
import { createAppCoreCoordinator } from '../../app/app_lifecycle';
import { pushRouter, TOPICS } from '../../rpc/push_router';
import { chatStore } from '../chat.svelte';
import { clusterStore } from '../cluster.svelte';
import { routerStore } from '../router.svelte';
import { streamStore } from '../stream.svelte';
import { workspaceStore } from '../workspace.svelte';

describe('BF-638 P2-5 & P1-3: TOPIC_DEV topology filtering & sync_applied 500ms debounce without cluster storm', () => {
  afterEach(() => {
    vi.useRealTimers();
    mockRpcTransport(null);
    streamStore.clearConv(63825);
    chatStore.conversations = [];
    chatStore.messagesByConv = {};
    workspaceStore.projects = [];
    workspaceStore.bots = [];
    routerStore.projId = 0;
    routerStore.convId = 0;
  });

  it('TOPIC_DEV sync_applied triggers 0 refreshCluster calls; 5 topology events coalesce into 1 refreshCluster after 300ms', async () => {
    vi.useFakeTimers();
    clusterStore.init();

    const clusterCalls: string[] = [];
    mockRpcTransport(async (req) => {
      if (req.method.startsWith('dev.cluster.') || req.method === 'dev.node.list') {
        clusterCalls.push(req.method);
      }
      return { ok: true, result: { items: [], nodes: [] } };
    });

    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_DEV,
      payload: { event: 'sync_applied', entity_type: 'delta', count: 12 },
    });
    await vi.advanceTimersByTimeAsync(1_000);
    expect(clusterCalls).toHaveLength(0);

    // Burst of 5 topology events coalesces into exactly 1 refreshCluster pass after 300ms
    for (const ev of ['node_online', 'node_updated', 'topology_changed', 'node_updated', 'primary_changed']) {
      await pushRouter.handleMessage({
        topic: TOPICS.TOPIC_DEV,
        payload: { event: ev },
      });
    }
    await vi.advanceTimersByTimeAsync(250);
    expect(clusterCalls).toHaveLength(0);

    await vi.advanceTimersByTimeAsync(100);
    const snapshotCount = clusterCalls.filter((m) => m === 'dev.cluster.status' || m === 'dev.node.list').length;
    expect(snapshotCount).toBeGreaterThanOrEqual(1);
    const firstBatchLen = clusterCalls.length;
    await vi.advanceTimersByTimeAsync(500);
    expect(clusterCalls.length).toBe(firstBatchLen);
  });

  it('app-lifecycle scheduleSyncAppliedRefresh debounces 500ms, skips clusterStore.refreshCluster, and preserves active stream', async () => {
    vi.useFakeTimers();
    const convId = 63825;
    routerStore.projId = 1;
    routerStore.convId = convId;
    streamStore.ingestStreamDelta({
      conv_id: convId,
      turn_id: 501,
      turn_uid: 'turn_sync_501',
      bot_id: 9,
      kind: 'phase',
      phase: 'thinking',
    });

    const methods: string[] = [];
    mockRpcTransport(async (req) => {
      methods.push(req.method);
      if (req.method === 'chat.snapshot') {
        return {
          ok: true,
          result: {
            projects: [{ id: 1, name: 'BF', work_dir: '/repo' }],
            bots: [{ id: 9, proj_id: 1, name: 'B9', vendor: 'agy', model: 'gemini-4-neon-high' }],
            presences: [],
          },
        };
      }
      if (req.method === 'chat.conv.list') {
        return { ok: true, result: { items: [{ id: convId, proj_id: 1, title: 'C1', bots: [9] }] } };
      }
      return { ok: true, result: { items: [] } };
    });

    const coord = createAppCoreCoordinator({ onSyncedProject: () => {} });
    try {
      coord.scheduleSyncAppliedRefresh();
      await vi.advanceTimersByTimeAsync(300);
      expect(methods).toHaveLength(0);

      await vi.advanceTimersByTimeAsync(250);
      expect(methods).toContain('chat.snapshot');
      expect(methods.some((m) => m.startsWith('dev.cluster.'))).toBe(false);
      expect(streamStore.getHot(convId)?.active).toBe(true);
    } finally {
      coord.dispose();
    }
  });
});

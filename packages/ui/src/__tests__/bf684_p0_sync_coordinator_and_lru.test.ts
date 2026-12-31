import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { createAppCoreCoordinator } from '../app/app_lifecycle';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { chatStore } from '../bindings/chat.svelte';
import { CHAT_CONV_HISTORY_LRU_LIMIT } from '../bindings/chat_lru';
import { controlPrimaryRedirector } from '../bindings/control_primary_redirector.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { routerStore } from '../bindings/router.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { createFreshTurnStreamState } from '../bindings/stream_turn_helpers';
import { SyncRefreshScheduler } from '../bindings/sync_refresh_coordinator';
import { tasksStore } from '../bindings/tasks.svelte';
import { todosStore } from '../bindings/todos.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { mockRpcTransport, resetTestHarness } from './test_harness';

function parseReqParams(req: { bodyBytes: Uint8Array }): Record<string, unknown> {
  const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as {
    params?: Record<string, unknown>;
  };
  return parsed.params ?? {};
}

function makeMsg(convId: number, id: number) {
  return {
    id,
    convId,
    convSeq: id,
    senderRole: 'user' as const,
    senderName: 'User',
    content: `msg-${convId}-${id}`,
    msgStatus: 'done' as const,
    status: 'SENT' as const,
    createdAtMs: 1_700_000_000_000 + id,
  };
}

describe('BF-684 P0 SyncRefreshScheduler, Store Coalescing, Task 3-Mode & Chat LRU (FE-BF684-A1)', () => {
  beforeEach(() => {
    resetTestHarness();
    vi.useFakeTimers();
    workspaceStore.init();
    chatStore.init();
    tasksStore.init();
    todosStore.init();
  });

  afterEach(() => {
    vi.useRealTimers();
  });

  it('starts one fresh snapshot on resume and ignores late pre-suspend replies even on native transports', async () => {
    let release!: () => void;
    const held = new Promise<void>((resolve) => { release = resolve; });
    let requests = 0;
    mockRpcTransport(async (req) => {
      if (req.method !== 'chat.snapshot') throw new Error(req.method);
      const id = ++requests;
      if (id === 1) await held;
      return { ok: true, result: { projects: [{ id, name: 'version-' + id }], bots: [] } };
    });
    const stale = workspaceStore.loadSnapshot();
    workspaceStore.setDocumentHidden(true);
    expect(requests).toBe(1);
    workspaceStore.setDocumentHidden(false);
    const fresh = workspaceStore.loadSnapshot();
    const shared = workspaceStore.loadSnapshot();
    expect(requests).toBe(2);
    await Promise.all([fresh, shared]);
    release();
    await stale;
    expect(workspaceStore.projects.map((p) => p.id)).toEqual([2]);
  });

  it('coalesces 200 bursts with strict single-flight, re-arms dirty after rejection, and defers while hidden', async () => {
    let calls = 0;
    let active = 0;
    let maxConcurrent = 0;
    let shouldFailNext = false;
    let resolveInFlight: (() => void) | null = null;

    const sched = new SyncRefreshScheduler({
      initialDebounceMs: 200,
      minCooldownMs: 2000,
      run: async () => {
        calls += 1;
        active += 1;
        maxConcurrent = Math.max(maxConcurrent, active);
        try {
          if (shouldFailNext) {
            shouldFailNext = false;
            throw new Error('transient rpc failure');
          }
          if (calls === 2) {
            await new Promise<void>((res) => {
              resolveInFlight = res;
            });
          }
        } finally {
          active -= 1;
        }
      },
    });

    // 200 rapid bursts -> 1 cold fire after 200ms
    for (let i = 0; i < 200; i += 1) sched.schedule();
    await vi.advanceTimersByTimeAsync(199);
    expect(calls).toBe(0);
    await vi.advanceTimersByTimeAsync(2);
    expect(calls).toBe(1);

    // Next burst waits minCooldownMs=2000ms
    sched.schedule();
    await vi.advanceTimersByTimeAsync(1900);
    expect(calls).toBe(1);
    await vi.advanceTimersByTimeAsync(150);
    expect(calls).toBe(2);
    expect(active).toBe(1);

    // Burst during in-flight sets dirty; zero overlap
    sched.schedule();
    sched.schedule();
    await vi.advanceTimersByTimeAsync(5000);
    expect(calls).toBe(2);
    expect(maxConcurrent).toBe(1);

    // Complete in-flight -> dirty re-arms for 2000ms, then fails cleanly & still re-arms next dirty
    shouldFailNext = true;
    resolveInFlight!();
    await Promise.resolve();
    await vi.advanceTimersByTimeAsync(2050);
    expect(calls).toBe(3);

    // Hidden -> 0 fires during 20 bursts; resume -> 1 coalesced fire
    sched.setHidden(true);
    for (let i = 0; i < 20; i += 1) sched.schedule();
    await vi.advanceTimersByTimeAsync(10_000);
    expect(calls).toBe(3);

    sched.setHidden(false);
    await vi.advanceTimersByTimeAsync(2050);
    expect(calls).toBe(4);
    sched.dispose();
  });

  it('throttles all 4 tasks.svelte.ts push paths, pane-gates off home/tasks, and preserves sibling timers on scoped clear', async () => {
    const taskListCalls: Array<Record<string, unknown>> = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'task.list') {
        const p = parseReqParams(req);
        taskListCalls.push(p);
        return {
          ok: true,
          result: {
            items: [{ id: 101, proj_id: p.proj_id ?? 3, title: 'T1', status: 'DOING' }],
            compact: true,
            total_count: 50,
            active_count: 1,
            done_total_count: 49,
            done_returned: 0,
            has_more_done: true,
            counts_by_status: { DOING: 1, ACCEPTED: 49 },
          },
        };
      }
      return { ok: true, result: { items: [] } };
    });

    routerStore.projId = 3;
    routerStore.activePane = 'chat';
    // Off home/tasks pane -> marks dirty instead of calling task.list
    tasksStore.handleTaskPush({ event: 'task_updated', proj_id: 3 });
    tasksStore.handleTaskPush({ event: 'sync_applied', proj_id: 3 });
    tasksStore.handleTaskPush({ event: 'pause_changed', proj_id: 3 });
    tasksStore.handleTaskPush({ event: 'schedule_fired', proj_id: 3 });
    await vi.advanceTimersByTimeAsync(3000);
    expect(taskListCalls).toHaveLength(0);
    expect(tasksStore.isProjectDirty(3)).toBe(true);

    // Returning to tasks pane and flushing dirty project fetches once with Board Mode compact params
    routerStore.activePane = 'tasks';
    tasksStore.flushDirtyProjectIfNeeded(3);
    await vi.advanceTimersByTimeAsync(10);
    expect(taskListCalls).toHaveLength(1);
    expect(taskListCalls[0]).toEqual({ proj_id: 3, done_limit: 20, compact: true });
    expect(tasksStore.isProjectDirty(3)).toBe(false);
    expect(tasksStore.isCompactTask(101)).toBe(true);
    expect(tasksStore.getProjectSummary(3)?.doneTotalCount).toBe(49);

    // Burst all 4 push paths on tasks pane -> coalesced into 1 refresh after 500ms
    taskListCalls.length = 0;
    for (let i = 0; i < 10; i += 1) {
      tasksStore.handleTaskPush({ event: 'task_updated', proj_id: 3 });
      tasksStore.handleTaskPush({ event: 'pause_changed', proj_id: 3 });
      tasksStore.handleTaskPush({ event: 'schedule_fired', proj_id: 3 });
      tasksStore.handleTaskPush({ event: 'sync', proj_id: 3 });
    }
    // Also schedule sibling proj 4 via pause_changed fallback; scoped clear(3) MUST NOT wipe proj 4
    tasksStore.handleTaskPush({ event: 'pause_changed', proj_id: 4 });
    tasksStore.clearPendingSyncReload(3);
    await vi.advanceTimersByTimeAsync(850);
    expect(taskListCalls.map((p) => p.proj_id)).toEqual([4]);
  });

  it('clears refreshed pids from dirtyTaskProjIds inside refreshAll and preserves Board Mode summary across loadMoreDone', async () => {
    const taskListCalls: Array<Record<string, unknown>> = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'task.list') {
        const p = parseReqParams(req);
        taskListCalls.push(p);
        if (p.include_done === false) {
          return {
            ok: true,
            result: {
              items: [{ id: 1, proj_id: 3, title: 'Active 1', status: 'DOING' }],
              compact: true,
              total_count: 101,
              active_count: 1,
              done_total_count: 100,
              done_returned: 0,
              has_more_done: true,
              counts_by_status: { DOING: 1, ACCEPTED: 100 },
            },
          };
        }
        if (p.status === 'ACCEPTED') {
          return {
            ok: true,
            result: {
              items: [
                { id: 201, proj_id: 3, title: 'Done 1', status: 'ACCEPTED' },
                { id: 202, proj_id: 3, title: 'Done 2', status: 'ACCEPTED' },
              ],
              compact: true,
              total_count: 100,
              has_more: true,
            },
          };
        }
      }
      return { ok: true, result: { items: [] } };
    });

    tasksStore.markProjectDirty(3);
    await tasksStore.refreshAll([3]);
    expect(tasksStore.isProjectDirty(3)).toBe(false);
    expect(taskListCalls[0]).toEqual({ proj_id: 3, include_done: false, compact: true });
    expect(tasksStore.getProjectSummary(3)?.activeCount).toBe(1);
    expect(tasksStore.getProjectSummary(3)?.doneTotalCount).toBe(100);
    expect(tasksStore.hasMoreDone(3)).toBe(true);

    const added = await tasksStore.loadMoreDone(3, 50);
    expect(added).toBe(2);
    expect(taskListCalls[1]).toEqual({ proj_id: 3, status: 'ACCEPTED', limit: 50, offset: 0, compact: true });
    const summaryAfter = tasksStore.getProjectSummary(3);
    expect(summaryAfter?.totalCount).toBe(101);
    expect(summaryAfter?.activeCount).toBe(1);
    expect(summaryAfter?.countsByStatus).toEqual({ DOING: 1, ACCEPTED: 100 });
    expect(summaryAfter?.doneReturned).toBe(2);
    expect(summaryAfter?.hasMoreDone).toBe(true);
  });

  it('suppresses background msg_created reloadHistory and enforces full protected-set chat LRU without getMessages churn', async () => {
    let historyCalls = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.history') {
        historyCalls += 1;
        return { ok: true, result: { items: [] } };
      }
      return { ok: true, result: { items: [] } };
    });

    routerStore.convId = 1;
    streamStore.setVisibleConv(1, true);
    // Background conv 999 bodyless msg_created MUST NOT trigger loadHistory
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_MSG,
      payload: { event: 'msg_created', conv_id: 999, id: 888, conv_seq: 1 },
    });
    expect(historyCalls).toBe(0);

    // Protect specific early convs across all protected categories:
    // conv 1 = active/visible, conv 2 = pinned, conv 3 = dirty draft (replyTo),
    // conv 4 = dirty draft (quotes), conv 5 = active stream, conv 6 = queued msg, conv 7 = loadingOlder
    chatStore.conversations = [
      { id: 2, projId: 1, title: 'Pinned', isGroup: false, pinned: true, dissolved: false, memberBotIds: [1] },
    ];
    draftsStore.setReplyTo(3, { msgId: 10, sender: 'Bot', snippet: 'reply' });
    draftsStore.addQuote(4, { msgId: 11, sender: 'Bot', snippet: 'quote' });
    streamStore.byConv = {
      5: createFreshTurnStreamState({ convId: 5, botId: 1, turnId: 1, active: true, phase: 'streaming', now: Date.now() }),
    };
    chatStore.loadingOlderByConv = { 7: true };

    const evictedLog: Array<readonly number[] | 'all'> = [];
    const unsubInv = chatStore.onHistoryCacheInvalidate((ev) => evictedLog.push(ev));

    // Seed CHAT_CONV_HISTORY_LRU_LIMIT + 10 conversations (conv 6 has a queued message)
    const totalSeed = CHAT_CONV_HISTORY_LRU_LIMIT + 10;
    for (let cid = 1; cid <= totalSeed; cid += 1) {
      const msg = cid === 6
        ? { ...makeMsg(cid, cid * 10), queueState: 'QUEUED' as const, status: 'QUEUED' as const }
        : makeMsg(cid, cid * 10);
      chatStore.upsertMessage(msg, cid === 6 ? { explicitStatus: true } : undefined);
    }

    // Passive getMessages on conv 8 MUST NOT move conv 8 to MRU
    expect(chatStore.getMessages(8)).toEqual([]);

    // Protected convs 1..7 MUST survive eviction
    for (const protectedCid of [1, 2, 3, 4, 5, 6, 7]) {
      expect(chatStore.hasCachedHistory(protectedCid)).toBe(true);
    }
    // Cold convs 8..10 were evicted while latest CHAT_CONV_HISTORY_LRU_LIMIT cold convs 11..totalSeed remain
    expect(chatStore.hasCachedHistory(8)).toBe(false);
    expect(chatStore.hasCachedHistory(9)).toBe(false);
    expect(chatStore.hasCachedHistory(10)).toBe(false);
    expect(chatStore.hasCachedHistory(11)).toBe(true);
    expect(chatStore.hasCachedHistory(totalSeed)).toBe(true);
    expect(Object.keys(chatStore.messagesByConv).length).toBe(CHAT_CONV_HISTORY_LRU_LIMIT + 7);
    expect(evictedLog.length).toBeGreaterThan(0);

    // Host switch resets schedulers and emits 'all' invalidation
    todosStore.ingestTodoPush({ event: 'sync' });
    (controlPrimaryRedirector as unknown as { clearLocalHostCaches: () => void }).clearLocalHostCaches();
    expect(evictedLog[evictedLog.length - 1]).toBe('all');
    expect(Object.keys(chatStore.messagesByConv)).toHaveLength(0);
    unsubInv();

    // Verify coordinator clears child pending sync timers on run
    const coord = createAppCoreCoordinator({ onSyncedProject: () => {} });
    let todoCalls = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'sec.todo.list') todoCalls += 1;
      return { ok: true, result: { items: [], projects: [], bots: [] } };
    });
    coord.scheduleSyncAppliedRefresh();
    await vi.advanceTimersByTimeAsync(10);
    todosStore.ingestTodoPush({ event: 'sync' });
    await vi.advanceTimersByTimeAsync(600);
    expect(todoCalls).toBe(1);
    coord.dispose();
  });
});

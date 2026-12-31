import { fireEvent, render, waitFor } from '@testing-library/svelte';
import { beforeEach, describe, expect, it } from 'vitest';
import type { RpcTransportResponse } from '../rpc/http_transport';
import { chatStore } from '../bindings/chat.svelte';
import { CHAT_CONV_HISTORY_LRU_LIMIT } from '../bindings/chat_lru';
import { routerStore } from '../bindings/router.svelte';
import { tasksStore, type TaskItem } from '../bindings/tasks.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { DEFAULT_HISTORY_REUSE_TTL_MS, loadConvHistory } from '../components/chat/chat_actions';
import HomeCompactCard from '../shells/wide/home/HomeCompactCard.svelte';
import HomePane from '../shells/wide/home/HomePane.svelte';
import HomeProjectCard from '../shells/wide/home/HomeProjectCard.svelte';
import HomeTaskBoard from '../shells/wide/home/HomeTaskBoard.svelte';
import TaskModal from '../components/workbench/tasks/TaskModal.svelte';
import TasksPane from '../components/workbench/tasks/TasksPane.svelte';
import { mockRpcTransport, resetTestHarness } from './test_harness';

function parseParams(req: { bodyBytes: Uint8Array }): Record<string, unknown> {
  const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as {
    params?: Record<string, unknown>;
  };
  return parsed.params ?? {};
}

describe('BF-684 P0 Views, Chat TTL Invalidation, Done-Tab Auto-Load & TaskModal Safe Hydrate (FE-BF684-A2)', () => {
  beforeEach(() => {
    resetTestHarness();
  });

  it('P0-1: immediately refetches history for an LRU-evicted conversation within 15s TTL', async () => {
    const historyFetches: number[] = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.history') {
        const cid = Number(parseParams(req).conv_id ?? 0);
        historyFetches.push(cid);
        return {
          ok: true,
          result: {
            items: [
              {
                id: cid * 100 + 1,
                conv_id: cid,
                conv_seq: 1,
                sender_type: 'human',
                body_text: `hello-${cid}`,
                status: 'done',
              },
            ],
          },
        };
      }
      return { ok: true, result: { items: [] } };
    });

    // Load conv 1 -> cached within 15s TTL
    await loadConvHistory(1, { ttlMs: DEFAULT_HISTORY_REUSE_TTL_MS });
    expect(historyFetches).toEqual([1]);
    await loadConvHistory(1, { ttlMs: DEFAULT_HISTORY_REUSE_TTL_MS });
    expect(historyFetches).toEqual([1]); // reused while cached

    // Evict conv 1 by loading CHAT_CONV_HISTORY_LRU_LIMIT + 5 newer cold conversations
    for (let cid = 2; cid <= CHAT_CONV_HISTORY_LRU_LIMIT + 6; cid += 1) {
      chatStore.upsertMessage({
        id: cid * 10,
        convId: cid,
        convSeq: 1,
        senderRole: 'user',
        senderName: 'U',
        content: `m-${cid}`,
        msgStatus: 'done',
        status: 'SENT',
        createdAtMs: Date.now(),
      });
    }
    expect(chatStore.hasCachedHistory(1)).toBe(false);

    // Re-entering conv 1 within 15s MUST refetch instead of returning blank
    await loadConvHistory(1, { ttlMs: DEFAULT_HISTORY_REUSE_TTL_MS });
    expect(historyFetches).toEqual([1, 1]);
    expect(chatStore.getMessages(1)[0]?.content).toBe('hello-1');
  });

  it('P0-3: HomeTaskBoard avoids Done-tab empty deadlock after include_done=false refreshAll and auto-loads DONE rows', async () => {
    const taskListCalls: Array<Record<string, unknown>> = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'task.list') {
        const p = parseParams(req);
        taskListCalls.push(p);
        if (p.include_done === false) {
          return {
            ok: true,
            result: {
              items: [{ id: 10, proj_id: 3, title: 'Active task', status: 'DOING' }],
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
        if (p.status_group === 'archived' || p.status === 'ACCEPTED') {
          return {
            ok: true,
            result: {
              items: [
                { id: 301, proj_id: 3, title: 'Completed Alpha', status: 'ACCEPTED' },
                { id: 302, proj_id: 3, title: 'Completed Beta', status: 'ACCEPTED' },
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

    await tasksStore.refreshAll([3]);
    expect(tasksStore.tasks.filter((t) => t.status === 'DONE')).toHaveLength(0);
    expect(tasksStore.hasMoreDone(3)).toBe(true);

    const view = render(HomeTaskBoard, { projId: 3, onOpenBotConv: () => {} });
    const doneTab = view.getByTestId('htb-filter-done-3');
    expect(doneTab.textContent).toContain('100');

    await fireEvent.click(doneTab);
    await waitFor(() => {
      expect(view.queryByTestId('htb-empty-3')).toBeNull();
      expect(view.getByTestId('htb-done-301')).toBeTruthy();
      expect(view.getByTestId('home-task-board-load-more-done')).toBeTruthy();
    });
    expect(
      taskListCalls.some(
        (c) => c.status_group === 'archived' && c.status === undefined && c.offset === 0,
      ),
    ).toBe(true);
    expect(tasksStore.getProjectSummary(3)?.totalCount).toBe(101);
    expect(tasksStore.getProjectSummary(3)?.activeCount).toBe(1);
    view.unmount();
  });

  it('P1-1: flushes dirty project tasks on HomePane/TasksPane entry and renders server summary counts on Home cards', async () => {
    const refreshedProjs: number[] = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'task.list') {
        const p = parseParams(req);
        refreshedProjs.push(Number(p.proj_id ?? 0));
        return {
          ok: true,
          result: {
            items: [{ id: 1, proj_id: 7, title: 'Active', status: 'DOING' }],
            compact: true,
            total_count: 55,
            active_count: 5,
            done_total_count: 50,
            done_returned: 0,
            has_more_done: true,
            counts_by_status: { TODO: 2, DOING: 2, REVIEW: 1, ACCEPTED: 50 },
          },
        };
      }
      return { ok: true, result: { items: [] } };
    });

    const proj = {
      id: 7,
      projUid: 'p-7',
      name: 'Alpha',
      description: '',
      workspacePath: '/repo/alpha',
      archived: false,
      sortOrder: 0,
      stage: '',
      stages: [],
      homeModulesOrder: [],
      managerBotId: null,
    };
    workspaceStore.projects = [proj];
    routerStore.projId = 7;

    tasksStore.markProjectDirty(7);
    const homeView = render(HomePane, { scopeProjId: 7 });
    await waitFor(() => {
      expect(refreshedProjs).toContain(7);
      expect(tasksStore.isProjectDirty(7)).toBe(false);
      expect(tasksStore.getProjectSummary(7)?.doneTotalCount).toBe(50);
    });
    homeView.unmount();

    refreshedProjs.length = 0;
    tasksStore.markProjectDirty(7);
    const tasksView = render(TasksPane, { projId: 7 });
    await waitFor(() => {
      expect(refreshedProjs).toContain(7);
      expect(tasksStore.isProjectDirty(7)).toBe(false);
    });
    tasksView.unmount();

    // HomeProjectCard & HomeCompactCard reflect server summary done=50 / total=55
    const cardView = render(HomeProjectCard, {
      proj,
      onOpenProject: () => {},
      onOpenBotConv: () => {},
    });
    expect(cardView.container.textContent).toContain('50');


    const compactView = render(HomeCompactCard, {
      proj,
      leadBot: null,
      subBots: [],
      onOpenBotConv: () => {},
    });
    expect(compactView.container.textContent).toContain('50/55');
    const counts = { todo: 3, doing: 1, review: 0, blocked: 1, done: 50 };
    mockRpcTransport(async () => ({ ok: true, result: { items: [], active_count: 5,
      compact: true, done_returned: 0, counts_by_status: counts } }));
    await tasksStore.refreshAll([7]);
    expect(tasksStore.getProjectSummary(7)?.countsByStatus).toEqual(counts);
    expect(cardView.container.querySelector('.bf-d-p')?.parentElement?.textContent).toMatch(/\b3$/);
    expect(cardView.container.querySelector('.bf-d-r')?.parentElement?.textContent).toMatch(/\b1$/);
    expect(cardView.container.querySelector('.bf-d-v')?.parentElement?.textContent).toMatch(/\b1$/);
    expect(cardView.container.querySelector('.bf-d-d')?.parentElement?.textContent).toMatch(/\b50$/);
    cardView.unmount();
    compactView.unmount();
  });

  it('P1-5: TaskModal locks Save on hydrateError, recovers on Retry, and prevents stale A->B race overwrite', async () => {
    let failFirst = true;
    let resolveTaskA!: (val: RpcTransportResponse) => void;
    let resolveTaskB!: (val: RpcTransportResponse) => void;

    mockRpcTransport(async (req) => {
      if (req.method === 'task.list') {
        const p = parseParams(req);
        if (p.done_limit === 20) {
          return {
            ok: true,
            result: {
              items: [
                { id: 501, proj_id: 3, title: 'Compact A', desc: '', status: 'DOING' },
                { id: 502, proj_id: 3, title: 'Compact B', desc: '', status: 'DOING' },
              ],
              compact: true,
              total_count: 2,
              active_count: 2,
              done_total_count: 0,
              done_returned: 0,
              has_more_done: false,
            },
          };
        }
        if (p.task_id === 501) {
          if (failFirst) {
            failFirst = false;
            return { ok: false, error: { code: -1, name: 'ERR', message: 'net fail' } };
          }
          return await new Promise<RpcTransportResponse>((res) => {
            resolveTaskA = res;
          });
        }
        if (p.task_id === 502) {
          return await new Promise<RpcTransportResponse>((res) => {
            resolveTaskB = res;
          });
        }
      }
      return { ok: true, result: { items: [] } };
    });

    await tasksStore.refresh(3);
    const compactA = tasksStore.tasks.find((t) => t.id === 501) as TaskItem;
    const compactB = tasksStore.tasks.find((t) => t.id === 502) as TaskItem;
    expect(tasksStore.isCompactTask(501)).toBe(true);
    expect(tasksStore.isCompactTask(502)).toBe(true);

    // 1) Initial hydrate failure -> Save locked + Retry button visible
    const view = render(TaskModal, {
      open: true,
      projId: 3,
      editingTask: compactA,
      onClose: () => {},
    });
    await waitFor(() => {
      expect(view.getByTestId('task-modal-hydrate-error')).toBeTruthy();
      expect((view.getByTestId('task-submit-create') as HTMLButtonElement).disabled).toBe(true);
    });

    // 2) Click Retry (starts A hydrate in-flight), then immediately switch to B before A resolves
    await fireEvent.click(view.getByTestId('task-modal-hydrate-retry'));
    await waitFor(() => expect(resolveTaskA).toBeTypeOf('function'));

    await view.rerender({ open: true, projId: 3, editingTask: compactB, onClose: () => {} });
    await waitFor(() => expect(resolveTaskB).toBeTypeOf('function'));

    // Resolve B first, then stale A -> B's full description must remain intact!
    resolveTaskB({
      ok: true,
      result: {
        items: [{ id: 502, proj_id: 3, title: 'Compact B', desc: 'FULL DESC B', accept_criteria: 'AC B', status: 'DOING' }],
        compact: false,
      },
    });
    await waitFor(() => {
      const ta = view.container.querySelector('textarea') as HTMLTextAreaElement;
      expect(ta.value).toBe('FULL DESC B');
      expect((view.getByTestId('task-submit-create') as HTMLButtonElement).disabled).toBe(false);
    });

    resolveTaskA({
      ok: true,
      result: {
        items: [{ id: 501, proj_id: 3, title: 'Compact A', desc: 'STALE DESC A', accept_criteria: 'AC A', status: 'DOING' }],
        compact: false,
      },
    });
    await new Promise((r) => setTimeout(r, 20));
    const taAfter = view.container.querySelector('textarea') as HTMLTextAreaElement;
    expect(taAfter.value).toBe('FULL DESC B');
    view.unmount();
  });

  it('QA-R1 P1-1: HomeTaskBoard cold Done tab renders >6 loaded rows, displays page-2 rows after Load More, and clicking a page-2 task hydrates & opens TaskModal', async () => {
    const page1 = Array.from({ length: 10 }, (_, i) => ({
      id: 700 + i,
      proj_id: 9,
      title: `Page1 Done #${i + 1}`,
      desc: '',
      status: 'ACCEPTED',
    }));
    const page2 = Array.from({ length: 10 }, (_, i) => ({
      id: 800 + i,
      proj_id: 9,
      title: `Page2 Done #${i + 1}`,
      desc: '',
      status: 'ACCEPTED',
    }));
    mockRpcTransport(async (req) => {
      if (req.method === 'task.list') {
        const p = parseParams(req);
        if (p.include_done === false) {
          return {
            ok: true,
            result: {
              items: [{ id: 601, proj_id: 9, title: 'Active 1', status: 'DOING' }],
              compact: true,
              total_count: 21,
              active_count: 1,
              done_total_count: 20,
              done_returned: 0,
              has_more_done: true,
              counts_by_status: { DOING: 1, ACCEPTED: 20 },
            },
          };
        }
        if ((p.status_group === 'archived' || p.status === 'ACCEPTED') && Number(p.offset ?? 0) === 0) {
          return { ok: true, result: { items: page1, compact: true, total_count: 20, has_more: true } };
        }
        if ((p.status_group === 'archived' || p.status === 'ACCEPTED') && Number(p.offset ?? 0) === 10) {
          return { ok: true, result: { items: page2, compact: true, total_count: 20, has_more: false } };
        }
        if (Number(p.task_id ?? 0) === 807) {
          return {
            ok: true,
            result: {
              items: [{ id: 807, proj_id: 9, title: 'Page2 Done #8', desc: 'HYDRATED PAGE2 DETAIL 807', status: 'ACCEPTED' }],
              compact: false,
            },
          };
        }
      }
      return { ok: true, result: { items: [] } };
    });

    await tasksStore.refreshAll([9]);
    const view = render(HomeTaskBoard, { projId: 9, onOpenBotConv: () => {} });

    // Switch to cold Done tab -> all 10 page-1 rows must be visible (not sliced to 6!)
    await fireEvent.click(view.getByTestId('htb-filter-done-9'));
    await waitFor(() => {
      expect(view.getByTestId('htb-done-709')).toBeTruthy();
      expect(view.getByTestId('home-task-board-load-more-done')).toBeTruthy();
    });
    expect(view.container.querySelectorAll('[data-testid^="htb-done-"]')).toHaveLength(10);

    // Click Load More -> all 20 rows (including page-2 task 807) visibly rendered
    await fireEvent.click(view.getByTestId('home-task-board-load-more-done'));
    await waitFor(() => {
      expect(view.getByTestId('htb-done-807')).toBeTruthy();
    });
    expect(view.container.querySelectorAll('[data-testid^="htb-done-"]')).toHaveLength(20);

    // Click specific page-2 task 807 -> opens TaskModal & hydrates full detail
    await fireEvent.click(view.getByTestId('htb-done-807'));
    await waitFor(() => {
      const ta = view.container.querySelector('[role="dialog"] textarea') as HTMLTextAreaElement | null;
      expect(ta?.value).toBe('HYDRATED PAGE2 DETAIL 807');
    });
    view.unmount();
  });
});

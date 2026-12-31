import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { rpcClient } from '../rpc/client';
import { tasksStore } from '../bindings/tasks.svelte';
import { buildTaskListParams } from '../bindings/tasks_rpc_ops';
import { normalizeTask } from '../bindings/tasks_normalizers';
import HomeTaskBoard from '../shells/wide/home/HomeTaskBoard.svelte';
import { resetTestHarness } from './test_harness';

describe('BF-663: HomeTaskBoard declutter, parent rollup & 6145 status_group + updated_after_ms cursor pagination', () => {
  beforeEach(() => {
    resetTestHarness();
    vi.restoreAllMocks();
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
  });

  it('serializes 6145 task.list status_group (active|archived) & updated_after_ms cursor while staying backward-compatible', () => {
    expect(
      buildTaskListParams(43430, { statusGroup: 'active', limit: 20, compact: true }),
    ).toEqual({
      proj_id: 43430,
      status_group: 'active',
      limit: 20,
      compact: true,
    });

    expect(
      buildTaskListParams(43430, {
        status: 'ACCEPTED',
        statusGroup: 'archived',
        updatedAfterMs: 1735000123456,
        limit: 50,
        offset: 50,
        compact: true,
      }),
    ).toEqual({
      proj_id: 43430,
      status: 'ACCEPTED',
      status_group: 'archived',
      updated_after_ms: 1735000123456,
      limit: 50,
      offset: 50,
      compact: true,
    });

    // Legacy call omitting cursor/statusGroup remains identical
    expect(buildTaskListParams(43430, { compact: true, doneLimit: 20 })).toEqual({
      proj_id: 43430,
      done_limit: 20,
      compact: true,
    });
  });

  it('rolls up fine-grained child tasks under parent task row with X/Y count badge and expands on click', async () => {
    tasksStore.tasks = [
      normalizeTask({ id: 500, proj_id: 12, title: 'Parent Train 2-1', status: 'TODO' }),
      normalizeTask({ id: 501, proj_id: 12, title: 'Child Slice A', status: 'TODO', upstream_id: 500 }),
      normalizeTask({ id: 502, proj_id: 12, title: 'Child Slice B', status: 'TODO', upstream_id: 500 }),
      normalizeTask({ id: 503, proj_id: 12, title: 'Standalone Item', status: 'TODO' }),
    ];

    render(HomeTaskBoard, { projId: 12, onOpenBotConv: () => undefined });
    await tick();

    // Parent rollup collapsed by default; children hidden until toggled; standalone remains visible
    expect(screen.getByTestId('htb-rollup-parent:500')).toBeTruthy();
    expect(screen.getByTestId('htb-rollup-count-parent:500').textContent).toContain('0/2');
    expect(screen.queryByTestId('htb-pending-501')).toBeNull();
    expect(screen.getByTestId('htb-pending-503')).toBeTruthy();

    // Expanding parent rollup reveals child tasks
    const toggle = screen.getByTestId('htb-rollup-toggle-parent:500');
    expect(toggle.getAttribute('aria-expanded')).toBe('false');
    await fireEvent.click(toggle);
    expect(toggle.getAttribute('aria-expanded')).toBe('true');
    expect(screen.getByTestId('htb-pending-501')).toBeTruthy();
    expect(screen.getByTestId('htb-pending-502')).toBeTruthy();
  });

  it('wires 6145 archived cursor pagination across pages and falls back gracefully when core omits cursor', async () => {
    const sentParams: Array<Record<string, unknown>> = [];
    let callIdx = 0;
    vi.spyOn(rpcClient, 'call').mockImplementation(async (method, params) => {
      if (method === 'task.list') {
        const p = (params ?? {}) as Record<string, unknown>;
        sentParams.push(p);
        callIdx += 1;
        if (callIdx === 1) {
          return {
            items: [{ id: 901, proj_id: 15, title: 'Archived #1', status: 'ACCEPTED', updated_ms: 1700000010000 }],
            compact: true,
            total_count: 2,
            has_more: true,
            next_updated_after_ms: 1700000010000,
          } as never;
        }
        return {
          items: [{ id: 902, proj_id: 15, title: 'Archived #2', status: 'ACCEPTED', updated_ms: 1700000020000 }],
          compact: true,
          total_count: 2,
          has_more: false,
        } as never;
      }
      return { items: [] } as never;
    });

    tasksStore.summaryByProj = {
      15: {
        totalCount: 2,
        activeCount: 0,
        doneTotalCount: 2,
        doneReturned: 0,
        hasMoreDone: true,
        countsByStatus: { ACCEPTED: 2 },
      },
    };

    const view = render(HomeTaskBoard, { projId: 15, onOpenBotConv: () => undefined });
    await fireEvent.click(view.getByTestId('htb-filter-done-15'));

    await waitFor(() => {
      expect(view.getByTestId('htb-done-901')).toBeTruthy();
      expect(view.getByTestId('home-task-board-archive-cursor')).toBeTruthy();
    });
    expect(sentParams[0]).toMatchObject({ status_group: 'archived', offset: 0 });
    expect(sentParams[0]?.status).toBeUndefined();

    await fireEvent.click(view.getByTestId('home-task-board-load-more-done'));
    await waitFor(() => {
      expect(view.getByTestId('htb-done-902')).toBeTruthy();
    });
    expect(sentParams[1]).toMatchObject({
      status_group: 'archived',
      updated_after_ms: 1700000010000,
      offset: 0,
    });
    expect(sentParams[1]?.status).toBeUndefined();
    view.unmount();

    // No-cursor fallback (older core omitting next_updated_after_ms): offset=existingDoneCount & status omitted when statusGroup set
    const fallbackParams: Array<Record<string, unknown>> = [];
    vi.spyOn(rpcClient, 'call').mockImplementation(async (method, params) => {
      if (method === 'task.list') {
        fallbackParams.push((params ?? {}) as Record<string, unknown>);
        return {
          items: [{ id: 951 + fallbackParams.length, proj_id: 16, title: 'Legacy Done', status: 'ACCEPTED' }],
          compact: true,
          total_count: 2,
          has_more: fallbackParams.length === 1,
        } as never;
      }
      return { items: [] } as never;
    });
    tasksStore.summaryByProj = {
      16: {
        totalCount: 2,
        activeCount: 0,
        doneTotalCount: 2,
        doneReturned: 0,
        hasMoreDone: true,
        countsByStatus: { ACCEPTED: 2 },
      },
    };
    await tasksStore.loadMoreDone(16, 50, { statusGroup: 'archived' });
    await tasksStore.loadMoreDone(16, 50, { statusGroup: 'archived' });
    expect(fallbackParams[0]).toMatchObject({ status_group: 'archived', offset: 0 });
    expect(fallbackParams[0]?.status).toBeUndefined();
    expect(fallbackParams[0]?.updated_after_ms).toBeUndefined();
    expect(fallbackParams[1]).toMatchObject({ status_group: 'archived', offset: 1 });
    expect(fallbackParams[1]?.status).toBeUndefined();
    expect(fallbackParams[1]?.updated_after_ms).toBeUndefined();
  });
});

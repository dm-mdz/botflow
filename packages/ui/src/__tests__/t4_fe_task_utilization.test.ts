// @vitest-environment jsdom
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { prefsStore } from '../bindings/prefs.svelte';
import { tasksStore, type TaskBoardUtilization } from '../bindings/tasks.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { rpcClient } from '../rpc/client';
import CompactMasterStage from '../shells/compact/CompactMasterStage.svelte';
import HomeTaskBoard from '../shells/wide/home/HomeTaskBoard.svelte';
import { resetTestHarness } from './test_harness';

const SAMPLE_UTIL: TaskBoardUtilization = {
  effective_busy: 3,
  effective_total: 5,
  effective_pct: 60,
  total_busy: 3,
  total_bots: 7,
  total_pct: 43,
  excluded_roles: ['qa'],
  excluded_bot_ids: [102],
  updated_at_ms: 1735000001000,
};

describe('T4-ISS-06 (V-T4-FE-06): Task-Board Dual-Utilization Pill, 6160 Whitelist, DM_BUSY Conflict Recovery & BF-891/892', () => {
  beforeEach(() => {
    resetTestHarness();
    prefsStore.setLang('zh-CN');
    workspaceStore.projects = [
      { id: 10, projUid: 'p10', name: 'Train-4', rootDir: '/tmp/p10', archived: false, managerBotId: 101 } as never,
    ];
    workspaceStore.bots = [
      { id: 101, projId: 10, name: 'Director', role: 'director', vendor: 'gemini', status: 'idle', archived: false } as never,
      { id: 102, projId: 10, name: 'QA Auditor', role: 'qa', vendor: 'codex', status: 'idle', archived: false } as never,
      { id: 103, projId: 10, name: 'Core Worker', role: 'worker', vendor: 'gemini', status: 'busy', archived: false } as never,
    ];
    vi.restoreAllMocks();
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
  });

  it('hides utilization badge cleanly when BE omits utilization (0 fake FE math) and avoids duplicate empty new-task buttons (BF-891/892)', async () => {
    render(HomeTaskBoard, { projId: 10, onOpenBotConv: () => undefined });
    await tick();

    expect(screen.queryByTestId('htb-utilization-pill-10')).toBeNull();
    // BF-891: single '+ 新建任务' button in header, never duplicated inside empty box
    expect(screen.getAllByTestId('htb-new-task-10')).toHaveLength(1);
    const emptyEl = screen.getByTestId('htb-empty-10');
    expect(emptyEl.querySelectorAll('button')).toHaveLength(0);

    // BF-892: en-US empty copy switches cleanly
    prefsStore.setLang('en-US');
    await tick();
    expect(emptyEl.textContent).toContain('No active tasks yet');
    await fireEvent.click(screen.getByTestId('htb-filter-review-10'));
    expect(screen.getByTestId('htb-empty-10').textContent).toContain('No tasks match this filter');
  });

  it('ingests 6145/5939/TOPIC_TASK utilization, renders zh/en pill left of + New Task, saves 6160 whitelist & resets', async () => {
    const rpcCalls: Array<{ method: string; params: Record<string, unknown> }> = [];
    vi.spyOn(rpcClient, 'call').mockImplementation(async (method, params) => {
      const p = (params ?? {}) as Record<string, unknown>;
      rpcCalls.push({ method, params: p });
      if (method === 'task.utilization.whitelist.set') {
        const roles = (p.excluded_roles as string[]) ?? [];
        const bots = (p.excluded_bot_ids as number[]) ?? [];
        return {
          ok: true,
          proj_id: 10,
          utilization: {
            ...SAMPLE_UTIL,
            effective_busy: 2,
            effective_total: 4,
            effective_pct: 50,
            excluded_roles: roles,
            excluded_bot_ids: bots,
            updated_at_ms: 1735000002000,
          },
        } as never;
      }
      return { items: [], utilization: SAMPLE_UTIL } as never;
    });

    // 5939 bootstrap snapshot ingestion
    tasksStore.ingestUtilizationSnapshot({ utilization_by_proj: { '10': SAMPLE_UTIL } });
    const view = render(HomeTaskBoard, { projId: 10, onOpenBotConv: () => undefined });
    await tick();

    const pill = screen.getByTestId('htb-utilization-pill-10');
    expect(pill.textContent?.trim()).toBe('负载 3/5');
    expect(pill.getAttribute('title')).toBe('有效 3/5 (60%) · 总 3/7 (43%)');

    // English copy check
    prefsStore.setLang('en-US');
    await tick();
    expect(pill.textContent?.trim()).toBe('Load 3/5');
    expect(pill.getAttribute('title')).toBe('Eff 3/5 (60%) · All 3/7 (43%)');
    prefsStore.setLang('zh-CN');
    await tick();

    // BF-1076: Open popover (bots-only, ZERO role checkboxes), toggle Bot 101, save -> calls 6160 w/ excluded_roles: []
    await fireEvent.click(pill);
    expect(screen.getByTestId('htb-utilization-popover-10')).toBeTruthy();
    expect(screen.queryByTestId('htb-util-role-director')).toBeNull();
    await fireEvent.click(screen.getByTestId('htb-util-bot-101'));
    await fireEvent.click(screen.getByTestId('htb-util-save-10'));

    await waitFor(() => {
      expect(screen.queryByTestId('htb-utilization-popover-10')).toBeNull();
    });
    const setCall = rpcCalls.find((c) => c.method === 'task.utilization.whitelist.set');
    expect(setCall?.params).toEqual({
      proj_id: 10,
      excluded_roles: [],
      excluded_bot_ids: [102, 101],
      expected_updated_at_ms: 1735000001000,
    });
    expect(screen.getByTestId('htb-utilization-pill-10').textContent?.trim()).toBe('负载 2/4');

    // TOPIC_TASK event='utilization_updated' updates reactively without timers
    tasksStore.handleTaskPush({
      event: 'utilization_updated',
      proj_id: 10,
      utilization: { ...SAMPLE_UTIL, effective_busy: 4, effective_total: 5, effective_pct: 80, total_busy: 5, total_bots: 7, total_pct: 71 },
    });
    await tick();
    expect(screen.getByTestId('htb-utilization-pill-10').textContent?.trim()).toBe('负载 4/5');

    // Reset clears exclusions
    await fireEvent.click(screen.getByTestId('htb-utilization-pill-10'));
    await fireEvent.click(screen.getByTestId('htb-util-reset-10'));
    await waitFor(() => {
      const resetCall = rpcCalls.filter((c) => c.method === 'task.utilization.whitelist.set')[1];
      expect(resetCall?.params.excluded_roles).toEqual([]);
      expect(resetCall?.params.excluded_bot_ids).toEqual([]);
    });

    view.unmount();
  });

  it('recovers DM_BUSY (-100005) optimistic lock conflict by refreshing 6145 and showing localized conflict feedback', async () => {
    const freshUtil: TaskBoardUtilization = { ...SAMPLE_UTIL, effective_busy: 1, effective_total: 4, effective_pct: 25, excluded_roles: ['worker'], excluded_bot_ids: [], updated_at_ms: 1735000009000 };
    let refreshed6145 = false;
    vi.spyOn(rpcClient, 'call').mockImplementation(async (method) => {
      if (method === 'task.utilization.whitelist.set') {
        const err = Object.assign(new Error('DM_BUSY'), { code: -100005, errorName: 'DM_BUSY' });
        throw err;
      }
      if (method === 'task.list') {
        refreshed6145 = true;
        return { items: [], utilization: freshUtil } as never;
      }
      return { items: [] } as never;
    });

    tasksStore.utilizationByProj = { 10: SAMPLE_UTIL };
    const view = render(HomeTaskBoard, { projId: 10, onOpenBotConv: () => undefined });
    await fireEvent.click(screen.getByTestId('htb-utilization-pill-10'));
    await fireEvent.click(screen.getByTestId('htb-util-save-10'));

    await waitFor(() => {
      expect(refreshed6145).toBe(true);
      expect(screen.getByTestId('htb-util-feedback-10').textContent).toContain('白名单已被其他端更新');
    });
    expect(screen.getByTestId('htb-utilization-pill-10').textContent?.trim()).toBe('负载 1/4');
    view.unmount();
  });

  it('renders per-project concise utilization badge inside CompactMasterStage (omitting top-bar global utilization)', async () => {
    const view = render(CompactMasterStage, {
      activeProjId: 10,
      onSelectProject: () => undefined,
      onOpenChat: () => undefined,
      onOpenBotSpace: () => undefined,
    });
    expect(screen.queryByTestId('phone-master-utilization')).toBeNull();
    expect(screen.queryByTestId('phone-proj-utilization-10')).toBeNull();

    tasksStore.utilizationByProj = { 10: SAMPLE_UTIL };
    await tick();
    expect(screen.queryByTestId('phone-master-utilization')).toBeNull();
    expect(screen.getByTestId('phone-proj-utilization-10').textContent?.trim()).toBe('负载 3/5');
    expect(screen.getByTestId('phone-proj-utilization-10').getAttribute('title')).toBe('有效 3/5 (60%) · 总 3/7 (43%)');
    view.unmount();
  });
});

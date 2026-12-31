import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { describe, expect, it } from 'vitest';
import { workspaceStore } from '../bindings/workspace.svelte';
import SchedulesTab from '../components/workbench/tasks/SchedulesTab.svelte';
import { mockRpcTransport } from './test_harness';

describe('BF-537 UI: SchedulesTab run status badges, counters, errors & timezone selector', () => {
  it('TC-L1-37: displays last_run_ms, status badges (ok/skipped_busy/skipped_paused/error), run/skip counts, error summary and submits explicit timezone', async () => {
    workspaceStore.bots = [
      {
        id: 10,
        projId: 1,
        groupId: null,
        name: '巡检员',
        role: 'qa',
        vendor: 'claude',
        model: 'claude-sonnet-4-5',
        reasoningTier: 'medium',
        permMode: 'default',
        isManager: false,
        sortOrder: 0,
        hidden: false,
        pinned: false,
        handoffSummary: '',
        execDeviceId: 'dev-1',
        bindEpoch: 1,
        extraDirs: [],
      },
    ];

    const upsertCalls: Array<Record<string, unknown>> = [];
    mockRpcTransport(async (req) => {
      const body =
        req.bodyBytes.byteLength > 0
          ? (JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: Record<string, unknown> })
          : {};
      if (req.method === 'task.schedule.list') {
        return {
          ok: true,
          result: {
            schedules: [
              {
                id: 1, proj_id: 1, bot_id: 10, conv_id: 1, cron_or_sec: '0 9 * * *',
                prompt_text: '每日早报', enabled: true, next_run_ms: 1765000000000,
                timezone: 'Asia/Shanghai', last_run_ms: 1764913600000, last_status: 'ok',
                run_count: 5, skip_count: 1,
              },
              {
                id: 2, proj_id: 1, bot_id: 10, conv_id: 1, cron_or_sec: 'every:300s',
                prompt_text: '高频巡检', enabled: true, next_run_ms: 1765000300000,
                timezone: '', last_run_ms: 1764913900000, last_status: 'skipped_busy',
                run_count: 2, skip_count: 3,
              },
              {
                id: 3, proj_id: 1, bot_id: 10, conv_id: 1, cron_or_sec: '0 18 * * *',
                prompt_text: '封版汇总', enabled: true, next_run_ms: 1765030000000,
                timezone: 'UTC', last_run_ms: 0, last_status: 'skipped_paused',
                run_count: 0, skip_count: 2,
              },
              {
                id: 4, proj_id: 1, bot_id: 10, conv_id: 1, cron_or_sec: '0 22 * * *',
                prompt_text: '夜间备份', enabled: true, next_run_ms: 1765050000000,
                timezone: 'America/Los_Angeles', last_run_ms: 1764920000000, last_status: 'error',
                last_error: 'dm_human delivery timeout', run_count: 1, skip_count: 0,
              },
            ],
          },
        };
      }
      if (req.method === 'task.schedule.upsert') {
        upsertCalls.push(body.params ?? {});
        return { ok: true, result: { ok: true, id: 5 } };
      }
      return { ok: true, result: { ok: true } };
    });

    const view = render(SchedulesTab, { projId: 1, formOpen: true });
    await waitFor(() => expect(screen.getByTestId('schedule-row-1')).toBeTruthy());

    expect(screen.getByTestId('schedule-tz-1').textContent?.trim()).toBe('Asia/Shanghai');
    expect(screen.getByTestId('schedule-last-status-1').textContent?.trim()).toBe('已触发');
    expect(screen.getByTestId('schedule-counts-1').textContent).toContain('累计运行 5');
    expect(screen.getByTestId('schedule-last-run-1')).toBeTruthy();

    expect(screen.getByTestId('schedule-tz-2').textContent?.trim()).toBe('本机时区');
    expect(screen.getByTestId('schedule-last-status-2').textContent?.trim()).toBe('遇忙跳过');
    expect(screen.getByTestId('schedule-counts-2').textContent).toContain('累计跳过 3');

    expect(screen.getByTestId('schedule-last-status-3').textContent?.trim()).toBe('已暂停跳过');

    expect(screen.getByTestId('schedule-last-status-4').textContent?.trim()).toBe('失败');
    expect(screen.getByTestId('schedule-last-error-4').textContent).toContain('dm_human delivery timeout');

    // Creating a schedule submits chosen explicit timezone
    await fireEvent.change(screen.getByTestId('schedule-timezone-select'), {
      target: { value: 'America/Los_Angeles' },
    });
    await fireEvent.input(screen.getByTestId('schedule-prompt-input'), {
      target: { value: '美西早会' },
    });
    await fireEvent.click(screen.getByTestId('schedule-save-btn'));

    await waitFor(() => expect(upsertCalls.length).toBeGreaterThanOrEqual(1));
    expect(upsertCalls[0]).toMatchObject({
      timezone: 'America/Los_Angeles',
      prompt: '美西早会',
    });

    view.unmount();
  });
});

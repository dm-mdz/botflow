// @vitest-environment jsdom
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { hostBridge } from '../app/host_platform_adapter';
import { prefsStore } from '../bindings/prefs.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { streamStore } from '../bindings/stream.svelte';
import {
  formatThroughputRate,
  tasksStore,
  type TaskBoardUtilization,
} from '../bindings/tasks.svelte';
import {
  normalizeTaskBoardUtilization,
  parseUtilizationByProjSnapshot,
} from '../bindings/tasks_rpc_ops';
import { workspaceStore } from '../bindings/workspace.svelte';
import SchedulesTab from '../components/workbench/tasks/SchedulesTab.svelte';
import BotDynamicTab from '../components/workbench/workbench/BotDynamicTab.svelte';
import { rpcClient } from '../rpc/client';
import CompactMasterStage from '../shells/compact/CompactMasterStage.svelte';
import HomeProjectCard from '../shells/wide/home/HomeProjectCard.svelte';
import HomeTaskBoard from '../shells/wide/home/HomeTaskBoard.svelte';
import { resetTestHarness } from './test_harness';

const UTIL_WITH_TP: TaskBoardUtilization = {
  effective_busy: 1,
  effective_total: 5,
  effective_pct: 19,
  total_busy: 1,
  total_bots: 6,
  total_pct: 17,
  excluded_roles: [],
  excluded_bot_ids: [],
  updated_at_ms: 1735000010000,
  throughput: {
    completed_1h: 4,
    completed_today: 18,
    completed_24h: 26,
    completed_7d: 94,
    rate_per_hour: 3.2,
    first_pass_pct: 89,
    avg_lead_ms: 210_000,
    windows: {
      w1h: { accepted: 4, top_level: 2, subtask: 2, rate_per_hour: 4.0, first_pass_pct: 75, avg_lead_ms: 180_000 },
      today: { accepted: 18, top_level: 9, subtask: 9, rate_per_hour: 3.2, first_pass_pct: 89, avg_lead_ms: 210_000 },
      w24h: { accepted: 26, top_level: 12, subtask: 14, rate_per_hour: 1.1, first_pass_pct: 85, avg_lead_ms: 240_000 },
      w7d: { accepted: 94, top_level: 41, subtask: 53, rate_per_hour: 0.6, first_pass_pct: 82, avg_lead_ms: 295_000 },
    },
  },
};

function makeBot(id: number, projId: number, name: string) {
  return {
    id,
    projId,
    groupId: null,
    name,
    role: 'worker',
    vendor: 'gemini' as const,
    model: 'gemini-3-pro',
    reasoningTier: 'medium',
    permMode: 'auto',
    isManager: id === 101,
    sortOrder: id,
    hidden: false,
    pinned: false,
    handoffSummary: '',
    execDeviceId: 'local',
    bindEpoch: 1,
    extraDirs: [],
    dmConvId: 900 + id,
  };
}

describe('Build-9 Carriage D: BF-1084 (2-Line Load+Throughput, 5 Avatars Intact) & BF-1092 (Schedule Run-Now Feedback)', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    prefsStore.setLang('zh-CN');
    Object.defineProperty(window, 'innerWidth', { configurable: true, writable: true, value: 412 });
    workspaceStore.projects = [
      {
        id: 10,
        projUid: 'p10',
        name: 'Build-9',
        description: '',
        workspacePath: '/workspace/b9',
        archived: false,
        managerBotId: 101,
        stages: [],
        homeModulesOrder: ['stages', 'task-board'],
      },
    ];
    workspaceStore.bots = [
      makeBot(101, 10, '巡检官'),
      makeBot(102, 10, 'Worker-2'),
      makeBot(103, 10, 'Worker-3'),
      makeBot(104, 10, 'Worker-4'),
      makeBot(105, 10, 'Worker-5'),
      makeBot(106, 10, 'Worker-6'),
      makeBot(107, 10, 'Worker-7'),
    ];
    vi.restoreAllMocks();
  });

  afterEach(() => {
    vi.useRealTimers();
    cleanup();
    vi.restoreAllMocks();
  });

  it('BF-1084 parser normalizes nested throughput, flat BE keys, and fractional first_pass_rate without fabricating absent metrics', () => {
    expect(formatThroughputRate(3.24)).toBe('3.2/h');
    expect(formatThroughputRate(0)).toBe('0/h');

    const nested = normalizeTaskBoardUtilization({
      effective_busy: 1, effective_total: 5, effective_pct: 19,
      total_busy: 1, total_bots: 5, total_pct: 20,
      throughput: { completed_1h: 4, completed_today: 18, completed_24h: 29, completed_7d: 142, rate_per_hour: 3.2, first_pass_pct: 92 },
    });
    expect(nested?.throughput).toEqual({
      completed_1h: 4, completed_today: 18, completed_24h: 29, completed_7d: 142, rate_per_hour: 3.2, first_pass_pct: 92,
    });

    const flat = parseUtilizationByProjSnapshot({
      proj_id: 10,
      utilization: {
        effective_busy: 2, effective_total: 4, effective_pct: 50,
        total_busy: 2, total_bots: 4, total_pct: 50,
        completed_1h: 3, completed_today: 11, completed_24h: 24, completed_7d: 80,
        tasks_per_hour: 2.5, first_pass_rate: 0.88,
      },
    });
    expect(flat[10]?.throughput).toEqual({
      completed_1h: 3, completed_today: 11, completed_24h: 24, completed_7d: 80, rate_per_hour: 2.5, first_pass_pct: 88,
    });

    const c11Windowed = normalizeTaskBoardUtilization({
      effective_busy: 1, effective_total: 5, effective_pct: 19,
      total_busy: 1, total_bots: 5, total_pct: 20,
      throughput: {
        w1h: { accepted: 4, top_level: 2, subtask: 2, rate_per_hour: 4.0, first_pass_pct: 75, avg_lead_ms: 180000 },
        today: { accepted: 18, top_level: 9, subtask: 9, rate_per_hour: 3.2, first_pass_pct: 89, avg_lead_ms: 210000 },
        w24h: { accepted: 26, top_level: 12, subtask: 14, rate_per_hour: 1.08, first_pass_pct: 85, avg_lead_ms: 240000 },
        w7d: { accepted: 94, top_level: 41, subtask: 53, rate_per_hour: 0.56, first_pass_pct: 82, avg_lead_ms: 295000 },
        computed_at_ms: 1798624800000,
      },
    });
    expect(c11Windowed?.throughput).toMatchObject({
      completed_1h: 4, completed_today: 18, completed_24h: 26, completed_7d: 94,
      rate_per_hour: 3.2, first_pass_pct: 89, avg_lead_ms: 210000, computed_at_ms: 1798624800000,
    });
    expect(c11Windowed?.throughput?.windows?.today).toEqual({
      accepted: 18, top_level: 9, subtask: 9, rate_per_hour: 3.2, first_pass_pct: 89, avg_lead_ms: 210000,
    });

    // Zero today throughput formats cleanly as 0/h
    const zeroToday = normalizeTaskBoardUtilization({
      effective_busy: 0, effective_total: 4, effective_pct: 0,
      total_busy: 0, total_bots: 4, total_pct: 0,
      throughput: {
        w1h: { accepted: 0, top_level: 0, subtask: 0, rate_per_hour: 0, first_pass_pct: 0, avg_lead_ms: 0 },
        today: { accepted: 0, top_level: 0, subtask: 0, rate_per_hour: 0, first_pass_pct: 0, avg_lead_ms: 0 },
        w24h: { accepted: 5, top_level: 3, subtask: 2, rate_per_hour: 0.21, first_pass_pct: 80, avg_lead_ms: 150000 },
        w7d: { accepted: 20, top_level: 10, subtask: 10, rate_per_hour: 0.12, first_pass_pct: 85, avg_lead_ms: 160000 },
        computed_at_ms: 1798624800000,
      },
    });
    expect(zeroToday?.throughput?.rate_per_hour).toBe(0);
    expect(formatThroughputRate(zeroToday?.throughput?.rate_per_hour ?? 0)).toBe('0/h');

    const noTp = normalizeTaskBoardUtilization({
      effective_busy: 1, effective_total: 2, effective_pct: 50,
      total_busy: 1, total_bots: 2, total_pct: 50,
    });
    expect(noTp?.throughput).toBeUndefined();
  });

  it('BF-1084 Portrait CompactMasterStage: keeps ALL 5 bot avatars intact, renders bottom-right 2-line Load/Throughput, switches ultra-narrow <375px & EN, and opens full breakdown sheet', async () => {
    tasksStore.utilizationByProj = { 10: UTIL_WITH_TP };
    const view = render(CompactMasterStage, {
      activeProjId: 10,
      onSelectProject: vi.fn(),
      onOpenChat: vi.fn(),
      onOpenBotSpace: vi.fn(),
    });
    await tick();

    // Boss hard redline + BF-1139: all 7 bot avatars kept intact in scrollable row (>=5 visible + clickable +2 toggle)
    const footer = screen.getByTestId('phone-proj-footer-10');
    expect(footer.querySelectorAll('.ph-proj-bot-chip')).toHaveLength(7);
    expect(footer.querySelectorAll('.ph-proj-bot-chip').length).toBeGreaterThanOrEqual(5);
    expect(footer.textContent).toContain('+2');

    // Bottom-right 2-line compact metric inside project footer (ZH normal width, BF-1126 fraction)
    const utilBtn = screen.getByTestId('phone-proj-utilization-10');
    expect(footer.contains(utilBtn)).toBe(true);
    expect(utilBtn.querySelector('.ph-util-l1')?.textContent?.trim()).toBe('负载 1/5');
    expect(screen.getByTestId('phone-proj-throughput-10').textContent?.trim()).toBe('任务 3.2/h');

    // Ultra-narrow <375px switches cleanly to LD 1/5 / 3.2/h
    Object.defineProperty(window, 'innerWidth', { configurable: true, writable: true, value: 360 });
    window.dispatchEvent(new Event('resize'));
    await tick();
    expect(utilBtn.querySelector('.ph-util-l1')?.textContent?.trim()).toBe('LD 1/5');
    expect(screen.getByTestId('phone-proj-throughput-10').textContent?.trim()).toBe('3.2/h');

    // Restore >375px and switch to EN -> LD 1/5 / 3.2/h
    Object.defineProperty(window, 'innerWidth', { configurable: true, writable: true, value: 412 });
    window.dispatchEvent(new Event('resize'));
    prefsStore.setLang('en-US');
    await tick();
    expect(utilBtn.querySelector('.ph-util-l1')?.textContent?.trim()).toBe('LD 1/5');
    expect(screen.getByTestId('phone-proj-throughput-10').textContent?.trim()).toBe('3.2/h');

    // Tap opens detail sheet with 1h / Today / 24h / 7d + First-Pass + bots-only whitelist
    await fireEvent.click(utilBtn);
    await tick();
    const panel = screen.getByTestId('phone-util-throughput-panel');
    expect(panel.textContent).toContain('Task Throughput');
    expect(panel.textContent).toContain('3.2/h');
    expect(panel.textContent).toContain('18');
    expect(panel.textContent).toContain('94');
    expect(panel.textContent).toContain('89%');
    expect(panel.textContent).toContain('Top 9 / Sub 9');
    expect(panel.textContent).toContain('Avg Lead 3.5m');

    prefsStore.setLang('zh-CN');
    await tick();
    expect(panel.textContent).toContain('任务吞吐量');
    expect(panel.textContent).toContain('近 1h');
    expect(panel.textContent).toContain('今日');
    expect(panel.textContent).toContain('近 24h');
    expect(panel.textContent).toContain('近 7d');
    expect(panel.textContent).toContain('一次通过率');
    expect(panel.textContent).toContain('主 9 / 子 9');
    expect(panel.textContent).toContain('平均耗时 3.5m');
    view.unmount();
  });

  it('BF-1084 Landscape HomeProjectCard & HomeTaskBoard: renders inline Load · Throughput & popover breakdown in ZH and EN', async () => {
    tasksStore.utilizationByProj = { 10: UTIL_WITH_TP };
    const cardView = render(HomeProjectCard, {
      proj: workspaceStore.projects[0]!,
      onOpenProject: vi.fn(),
      onOpenBotConv: vi.fn(),
    });
    await tick();

    const cardPill = screen.getByTestId('proj-card-utilization-pill-10');
    const boardPill = screen.getByTestId('htb-utilization-pill-10');
    expect(cardPill.textContent?.trim()).toBe('负载 1/5 · 任务 3.2/h');
    expect(boardPill.textContent?.trim()).toBe('负载 1/5 · 任务 3.2/h');

    await fireEvent.click(boardPill);
    await tick();
    const tpBox = screen.getByTestId('htb-util-throughput-10');
    expect(tpBox.textContent).toContain('近 1h');
    expect(tpBox.textContent).toContain('今日');
    expect(tpBox.textContent).toContain('近 24h');
    expect(tpBox.textContent).toContain('近 7d');
    expect(tpBox.textContent).toContain('一次通过率');
    expect(tpBox.textContent).toContain('89%');
    expect(tpBox.textContent).toContain('主 9 / 子 9');
    expect(tpBox.textContent).toContain('平均耗时 3.5m');

    prefsStore.setLang('en-US');
    await tick();
    expect(cardPill.textContent?.trim()).toBe('Load 1/5 · 3.2/h');
    expect(boardPill.textContent?.trim()).toBe('Load 1/5 · 3.2/h');
    expect(tpBox.textContent).toContain('Task Throughput');
    expect(tpBox.textContent).toContain('Today');
    expect(tpBox.textContent).toContain('First-Pass');
    expect(tpBox.textContent).toContain('Top 9 / Sub 9');
    expect(tpBox.textContent).toContain('Avg Lead 3.5m');
    cardView.unmount();

    const soloBoard = render(HomeTaskBoard, { projId: 10, onOpenBotConv: vi.fn() });
    await tick();
    expect(screen.getByTestId('htb-utilization-pill-10').textContent?.trim()).toBe('Load 1/5 · 3.2/h');
    soloBoard.unmount();
  });

  it('BF-1092 SchedulesTab: haptic, triggering->triggered 3s cooldown, prominent toast, optimistic run_count/last_run_ms + reload, and live busy badge', async () => {
    vi.useFakeTimers();
    const hapticSpy = vi.spyOn(hostBridge as { triggerHaptic: (style: string) => Promise<{ ok: boolean; style?: string }> }, 'triggerHaptic').mockResolvedValue({ ok: true, style: 'medium' });

    const deferred: { resolve: (() => void) | null } = { resolve: null };
    let runNowCount = 0;
    let listCalls = 0;
    vi.spyOn(rpcClient, 'call').mockImplementation(async (method, params) => {
      if (method === 'task.schedule.list') {
        listCalls += 1;
        return {
          schedules: [
            {
              id: 51, proj_id: 10, bot_id: 101, cron_or_sec: '0 9 * * *', timezone: 'Asia/Shanghai',
              prompt_text: '每日健康巡检', enabled: true, next_run_ms: Date.now() + 3600_000,
              last_run_ms: runNowCount > 0 ? Date.now() : 0, run_count: runNowCount, skip_count: 0,
              last_status: runNowCount > 0 ? 'ok' : '',
            },
          ],
        } as never;
      }
      if (method === 'task.schedule.upsert' && (params as Record<string, unknown>)?.run_now === true) {
        runNowCount += 1;
        await new Promise<void>((resolve) => { deferred.resolve = resolve; });
        return { ok: true } as never;
      }
      return { ok: true } as never;
    });

    const view = render(SchedulesTab, { projId: 10, paneVisible: true });
    await vi.advanceTimersByTimeAsync(10);
    await tick();

    // Target bot idle initially -> no running badge
    expect(screen.queryByTestId('schedule-bot-running-51')).toBeNull();
    const btn = screen.getByTestId('schedule-run-now-51') as HTMLButtonElement;
    expect(btn.textContent?.trim()).toBe('立即运行');
    expect(btn.disabled).toBe(false);

    // Click Run Now -> haptic fires, button enters '触发中…' (disabled)
    await fireEvent.click(btn);
    await tick();
    expect(hapticSpy).toHaveBeenCalledWith('medium');
    expect(btn.textContent?.trim()).toBe('触发中…');
    expect(btn.disabled).toBe(true);

    // Double-tap while in-flight is ignored
    await fireEvent.click(btn);
    expect(runNowCount).toBe(1);

    // Resolve RPC -> transitions to highlighted '已触发' (disabled), toast visible, optimistic counts updated, reload triggered
    deferred.resolve?.();
    await vi.advanceTimersByTimeAsync(10);
    await tick();
    expect(btn.textContent?.trim()).toBe('已触发');
    expect(btn.classList.contains('is-triggered')).toBe(true);
    expect(btn.disabled).toBe(true);
    const toast = screen.getByTestId('schedule-feedback');
    expect(toast.getAttribute('role')).toBe('status');
    expect(toast.textContent).toContain('已触发「巡检官」立即运行，定时规则仍保留按计划巡航');
    expect(screen.getByTestId('schedule-counts-51').textContent).toContain('累计运行 1');
    expect(screen.getByTestId('schedule-last-run-51')).toBeTruthy();
    expect(listCalls).toBeGreaterThanOrEqual(2);

    // Double-tap during 3s cooldown is blocked
    await fireEvent.click(btn);
    expect(runNowCount).toBe(1);

    // Live target bot presence switches to STREAMING -> shows '执行中' badge
    presenceStore.byBot = {
      ...presenceStore.byBot,
      101: {
        botId: 101, state: 'STREAMING', presenceSeq: 2, leaseExpireMs: Date.now() + 60_000,
        bootEpoch: 1, activeTurnId: 1, activeConvId: 901, execDeviceId: 'local', canStop: true,
      },
    };
    await tick();
    expect(screen.getByTestId('schedule-bot-running-51').textContent?.trim()).toBe('执行中');
    prefsStore.setLang('en-US');
    await tick();
    expect(screen.getByTestId('schedule-bot-running-51').textContent?.trim()).toBe('Running');

    // After 3s cooldown -> button resets cleanly back to idle
    await vi.advanceTimersByTimeAsync(3050);
    await tick();
    expect(btn.disabled).toBe(false);
    expect(btn.textContent?.trim()).toBe('Run Now');
    view.unmount();
  });

  it('BF-1092 BotDynamicTab: haptic, triggering->triggered 3s cooldown, prominent ZH/EN toast, optimistic runCount update, and live busy badge', async () => {
    vi.useFakeTimers();
    const hapticSpy = vi.spyOn(hostBridge as { triggerHaptic: (style: string) => Promise<{ ok: boolean; style?: string }> }, 'triggerHaptic').mockResolvedValue({ ok: true, style: 'medium' });

    tasksStore.schedules = [
      {
        id: 77, projId: 10, name: '夜间巡航', cronExpr: '0 2 * * *',
        targetBotId: 101, prompt: '夜间全量巡航', enabled: true, runCount: 2,
      },
    ];
    let runCalls = 0;
    const deferred: { resolve: (() => void) | null } = { resolve: null };
    vi.spyOn(rpcClient, 'call').mockImplementation(async (method, params) => {
      if (method === 'task.schedule.upsert' && (params as Record<string, unknown>)?.run_now === true) {
        runCalls += 1;
        await new Promise<void>((resolve) => { deferred.resolve = resolve; });
        return { ok: true } as never;
      }
      if (method === 'task.schedule.list') {
        return { schedules: [{ id: 77, proj_id: 10, bot_id: 101, name: '夜间巡航', cron_or_sec: '0 2 * * *', prompt_text: '夜间全量巡航', enabled: true, run_count: 3, last_run_ms: Date.now() }] } as never;
      }
      return { items: [] } as never;
    });

    const view = render(BotDynamicTab, { projId: 10, bot: workspaceStore.bots[0]! });
    await tick();

    const btn = screen.getByTestId('dyn-schedule-run-now-77') as HTMLButtonElement;
    expect(btn.textContent?.trim()).toBe('立即运行');
    expect(screen.queryByTestId('dyn-schedule-bot-running-77')).toBeNull();

    // Live busy badge via streamStore activeBotPhase
    streamStore.activeBotPhase = { ...streamStore.activeBotPhase, 101: 'TOOL_CALLING' };
    await tick();
    expect(screen.getByTestId('dyn-schedule-bot-running-77').textContent?.trim()).toBe('执行中');

    await fireEvent.click(btn);
    await tick();
    expect(hapticSpy).toHaveBeenCalledWith('medium');
    expect(btn.textContent?.trim()).toBe('触发中…');
    expect(btn.disabled).toBe(true);

    deferred.resolve?.();
    await vi.advanceTimersByTimeAsync(20);
    await tick();
    expect(btn.textContent?.trim()).toBe('已触发');
    expect(btn.classList.contains('is-triggered')).toBe(true);
    expect(btn.disabled).toBe(true);
    const toast = screen.getByTestId('dyn-schedule-feedback');
    expect(toast.getAttribute('role')).toBe('status');
    expect(toast.textContent).toContain('已触发「巡检官」立即运行，定时规则仍保留按计划巡航');
    expect(screen.getByTestId('dyn-schedule-counts-77').textContent).toContain('累计运行 3');

    // Second tap blocked during 3s cooldown
    await fireEvent.click(btn);
    expect(runCalls).toBe(1);

    // After 3s cooldown -> resets and works in EN too
    await vi.advanceTimersByTimeAsync(3050);
    prefsStore.setLang('en-US');
    await tick();
    expect(btn.disabled).toBe(false);
    expect(btn.textContent?.trim()).toBe('Run Now');
    expect(screen.getByTestId('dyn-schedule-bot-running-77').textContent?.trim()).toBe('Running');
    view.unmount();
  });
});

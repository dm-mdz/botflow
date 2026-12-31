// @vitest-environment jsdom
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { prefsStore } from '../bindings/prefs.svelte';
import { tasksStore, type TaskBoardUtilization } from '../bindings/tasks.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import ChatConvSwitcher from '../components/chat/ChatConvSwitcher.svelte';
import { rpcClient } from '../rpc/client';
import CompactMasterStage from '../shells/compact/CompactMasterStage.svelte';
import HomeTaskUtilizationBadge from '../shells/wide/home/HomeTaskUtilizationBadge.svelte';
import { resetTestHarness } from './test_harness';

const UTIL_SAMPLE: TaskBoardUtilization = {
  effective_busy: 2,
  effective_total: 3,
  effective_pct: 67,
  total_busy: 2,
  total_bots: 4,
  total_pct: 50,
  excluded_roles: ['qa'],
  excluded_bot_ids: [202],
  updated_at_ms: 1735000099000,
};

describe('P1 BF-1067 (Compact Icon-Only Top-Right Switcher) & P1 BF-1076 (Utilization Bots-Only Exclusion)', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    prefsStore.setLang('zh-CN');
    workspaceStore.projects = [
      { id: 20, projUid: 'p20', name: 'Wave-1', description: '', workspacePath: '/workspace/w1', archived: false, managerBotId: 201, stages: [], homeModulesOrder: [] },
    ];
    workspaceStore.bots = [
      { id: 201, projId: 20, name: 'Director', role: 'director', vendor: 'gemini', status: 'idle', archived: false } as never,
      { id: 202, projId: 20, name: 'QA Auditor', role: 'qa', vendor: 'codex', status: 'idle', archived: false } as never,
      { id: 203, projId: 20, name: 'UI Worker', role: 'worker', vendor: 'agy', status: 'busy', archived: false } as never,
    ];
    vi.restoreAllMocks();
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
  });

  it('BF-1067: compact ChatConvSwitcher renders a circular icon-only trigger (0 text label, 0 caret) while opening unified ZH/EN perspective & threads dropdown, keeping desktop trigger intact', async () => {
    const onToggle = vi.fn();
    const onChangePerspective = vi.fn();
    const view = render(ChatConvSwitcher, {
      open: false,
      compact: true,
      perspective: 'dialog',
      recentConvs: [
        { id: 100, projId: 20, title: 'Director DM', isGroup: false, kind: 'dm_human', memberBotIds: [201], pinned: false, dissolved: false, unreadCount: 0 },
      ],
      onToggle,
      onChangePerspective,
      onSelectConv: vi.fn(),
      onCreateDirect: vi.fn(),
      onCreateGroup: vi.fn(),
    });

    const btn = screen.getByTestId('chat-conv-switcher-btn');
    expect(btn.classList.contains('is-compact')).toBe(true);
    expect(btn.classList.contains('is-icon-only')).toBe(true);
    // Strict BF-1067: ZERO text label ('会话'/'Bot 视角') and ZERO '▾' caret on compact trigger
    expect(btn.textContent?.trim()).toBe('');
    expect(btn.querySelector('.bf-conv-drop-lbl')).toBeNull();
    expect(btn.getAttribute('aria-label')).toBeTruthy();
    expect(btn.getAttribute('title')).toBeTruthy();
    expect(btn.querySelector('[data-icon="layers"]')).toBeTruthy();

    // Open menu in ZH -> shows 对话视角 / Bot 视角 / 最近会话
    await view.rerender({
      open: true,
      compact: true,
      perspective: 'bot',
      recentConvs: [
        { id: 100, projId: 20, title: 'Director DM', isGroup: false, kind: 'dm_human', memberBotIds: [201], pinned: false, dissolved: false, unreadCount: 0 },
      ],
      onToggle,
      onChangePerspective,
      onSelectConv: vi.fn(),
      onCreateDirect: vi.fn(),
      onCreateGroup: vi.fn(),
    });
    expect(btn.textContent?.trim()).toBe('');
    expect(btn.querySelector('[data-icon="bot"]')).toBeTruthy();
    const menu = screen.getByTestId('chat-conv-switcher-menu');
    expect(menu.textContent).toContain('对话视角');
    expect(menu.textContent).toContain('Bot 视角');
    expect(menu.textContent).toContain('最近会话');

    // Switch to EN -> 100% ZH/EN parity
    prefsStore.setLang('en-US');
    await tick();
    expect(menu.textContent).toContain('Dialog');
    expect(menu.textContent).toContain('Bot View');
    expect(menu.textContent).toContain('Recent Threads');
    view.unmount();

    // Desktop non-compact trigger keeps label + caret unchanged
    prefsStore.setLang('zh-CN');
    const deskView = render(ChatConvSwitcher, {
      open: false,
      compact: false,
      recentConvs: [],
      onToggle,
      onSelectConv: vi.fn(),
      onCreateDirect: vi.fn(),
      onCreateGroup: vi.fn(),
    });
    const deskBtn = screen.getByTestId('chat-conv-switcher-btn');
    expect(deskBtn.classList.contains('is-icon-only')).toBe(false);
    expect(deskBtn.textContent).toContain('会话');
    expect(deskBtn.textContent).toContain('▾');
    deskView.unmount();
  });

  it('BF-1076: HomeTaskUtilizationBadge & CompactMasterStage remove 按角色排除 completely, show bots-only checkboxes, and always persist excluded_roles: []', async () => {
    const savedCalls: Array<Record<string, unknown>> = [];
    vi.spyOn(rpcClient, 'call').mockImplementation(async (method, params) => {
      if (method === 'task.utilization.whitelist.set') {
        const p = (params ?? {}) as Record<string, unknown>;
        savedCalls.push(p);
        return {
          ok: true,
          proj_id: 20,
          utilization: { ...UTIL_SAMPLE, excluded_roles: [], excluded_bot_ids: (p.excluded_bot_ids as number[]) ?? [], updated_at_ms: Date.now() },
        } as never;
      }
      return { ok: true } as never;
    });

    tasksStore.utilizationByProj = { 20: UTIL_SAMPLE };

    // 1) Desktop HomeTaskUtilizationBadge
    const homeView = render(HomeTaskUtilizationBadge, { projId: 20 });
    await fireEvent.click(screen.getByTestId('htb-utilization-pill-20'));
    const pop = screen.getByTestId('htb-utilization-popover-20');
    expect(pop.textContent).not.toContain('按角色排除');
    expect(pop.textContent).not.toContain('Exclude by role');
    expect(screen.queryByTestId('htb-util-role-director')).toBeNull();
    expect(screen.queryByTestId('htb-util-role-qa')).toBeNull();
    expect(screen.getByTestId('htb-util-bot-201')).toBeTruthy();
    expect(screen.getByTestId('htb-util-bot-202')).toBeTruthy();
    expect(screen.getByTestId('htb-util-bot-203')).toBeTruthy();

    await fireEvent.click(screen.getByTestId('htb-util-bot-203'));
    await fireEvent.click(screen.getByTestId('htb-util-save-20'));
    await waitFor(() => expect(savedCalls).toHaveLength(1));
    expect(savedCalls[0]).toMatchObject({ proj_id: 20, excluded_roles: [], excluded_bot_ids: [202, 203] });
    homeView.unmount();

    // 2) Mobile CompactMasterStage
    tasksStore.utilizationByProj = { 20: UTIL_SAMPLE };
    const mobView = render(CompactMasterStage, {
      activeProjId: 20,
      onSelectProject: vi.fn(),
      onOpenChat: vi.fn(),
      onOpenBotSpace: vi.fn(),
    });
    await tick();
    await fireEvent.click(screen.getByTestId('phone-proj-utilization-20'));
    await tick();
    const sheet = screen.getByTestId('phone-util-whitelist-sheet');
    expect(sheet.textContent).not.toContain('按角色排除');
    expect(sheet.textContent).not.toContain('Exclude by role');
    expect(screen.queryByTestId('phone-util-role-director')).toBeNull();
    expect(screen.queryByTestId('phone-util-role-qa')).toBeNull();
    expect(screen.getByTestId('phone-util-bot-201')).toBeTruthy();
    expect(screen.getByTestId('phone-util-bot-202')).toBeTruthy();
    expect(screen.getByTestId('phone-util-bot-203')).toBeTruthy();

    // Verify EN parity on mobile sheet too
    prefsStore.setLang('en-US');
    await tick();
    expect(sheet.textContent).not.toContain('role');

    await fireEvent.click(screen.getByTestId('phone-util-bot-201'));
    await fireEvent.click(screen.getByTestId('phone-util-save'));
    await waitFor(() => expect(savedCalls).toHaveLength(2));
    expect(savedCalls[1]).toMatchObject({ proj_id: 20, excluded_roles: [], excluded_bot_ids: [202, 201] });
    mobView.unmount();
  });
});

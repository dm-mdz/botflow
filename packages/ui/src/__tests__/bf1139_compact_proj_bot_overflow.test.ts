// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { cleanup, fireEvent, render } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { tasksStore } from '../bindings/tasks.svelte';
import { workspaceStore, type BotItem, type ProjectItem } from '../bindings/workspace.svelte';
import CompactMasterStage from '../shells/compact/CompactMasterStage.svelte';
import { mockHostBridge, mockRpcTransport, resetTestHarness } from './test_harness';

function makeProject(id: number, name: string, managerBotId: number): ProjectItem {
  return {
    id,
    projUid: `proj_${id}`,
    name,
    description: '',
    workspacePath: `/workspace/p${id}`,
    archived: false,
    managerBotId,
    stages: [],
    homeModulesOrder: [],
  };
}

function makeBot(id: number, projId: number, name: string, isDefault = false): BotItem {
  return {
    id,
    botUid: `bot_${id}`,
    projId,
    name,
    vendor: 'claude',
    model: 'claude-sonnet-4',
    reasoningTier: 'medium',
    approvalMode: 'default',
    roleTier: isDefault ? 'director' : 'worker',
    dmConvId: 2000 + id,
    sortOrder: id,
    hidden: false,
    retired: false,
    isDefault,
  } as unknown as BotItem;
}

describe('P1 BF-1139: CompactMasterStage +17 Bot Overflow Scroll & Inline Expand/Collapse', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    mockHostBridge({ apiBaseUrl: 'http://127.0.0.1:41688', formFactor: 'phone' });
    mockRpcTransport(async () => ({ ok: true, result: {} }));
    const bots = Array.from({ length: 22 }, (_, i) => makeBot(201 + i, 1, `Bot-${i + 1}`, i === 0));
    workspaceStore.projects = [makeProject(1, 'MultiBot Swarm', 201)];
    workspaceStore.bots = bots;
    tasksStore.utilizationByProj = {
      1: {
        proj_id: 1,
        effective_busy: 4,
        effective_total: 22,
        effective_pct: 18,
        total_busy: 4,
        total_bots: 22,
        total_pct: 18,
        excluded_bot_ids: [],
        excluded_role_tiers: [],
      } as never,
    };
  });

  afterEach(() => {
    cleanup();
    tasksStore.utilizationByProj = {};
    mockHostBridge(null);
    mockRpcTransport(null);
    vi.restoreAllMocks();
  });

  it('renders scrollable 1-row bot strip with clickable +17 button (stopPropagation) that expands/collapses all 22 bots while keeping util badge intact and allowing DM tap', async () => {
    const onSelectProject = vi.fn();
    const onOpenChat = vi.fn();

    const view = render(CompactMasterStage, {
      activeProjId: 1,
      onSelectProject,
      onOpenChat,
      onOpenBotSpace: vi.fn(),
    });

    const botsRow = view.getByTestId('phone-proj-bots-row-1');
    const moreBtn = view.getByTestId('phone-proj-bot-more-1');
    const utilBtn = view.getByTestId('phone-proj-utilization-1');

    // All 22 bots rendered in scrollable strip; +17 button clickable & collapsed by default; util corner intact
    expect(moreBtn.tagName).toBe('BUTTON');
    expect(moreBtn.textContent?.trim()).toBe('+17');
    expect(moreBtn.getAttribute('aria-expanded')).toBe('false');
    expect(botsRow.classList.contains('is-expanded')).toBe(false);
    expect(botsRow.querySelectorAll('[data-testid^="phone-proj-bot-"]')).toHaveLength(22);
    expect(utilBtn).toBeTruthy();

    // Tapping +17 expands inline multi-row without triggering project DM (stopPropagation)
    await fireEvent.click(moreBtn);
    expect(onOpenChat).not.toHaveBeenCalled();
    expect(moreBtn.getAttribute('aria-expanded')).toBe('true');
    expect(moreBtn.textContent?.trim()).toBe('收起');
    expect(botsRow.classList.contains('is-expanded')).toBe(true);
    expect(view.getByTestId('phone-proj-utilization-1')).toBeTruthy();

    // Tapping the 22nd bot avatar opens its DM cleanly
    await fireEvent.click(view.getByTestId('phone-proj-bot-222'));
    await vi.waitFor(() => {
      expect(onOpenChat).toHaveBeenCalledWith(2222, 1, 222);
    });

    // Tapping 收起 collapses back to 1-row horizontal scroll without extra DM open
    onOpenChat.mockClear();
    await fireEvent.click(moreBtn);
    expect(onOpenChat).not.toHaveBeenCalled();
    expect(moreBtn.getAttribute('aria-expanded')).toBe('false');
    expect(moreBtn.textContent?.trim()).toBe('+17');
    expect(botsRow.classList.contains('is-expanded')).toBe(false);
    view.unmount();

    // Verify horizontal scroll + expanded wrap CSS rules exist in CompactMasterStage.svelte
    const svelteSrc = fs.readFileSync(
      path.resolve(__dirname, '../shells/compact/CompactMasterStage.svelte'),
      'utf-8',
    );
    expect(svelteSrc).toContain('overflow-x: auto; scrollbar-width: none; -webkit-overflow-scrolling: touch;');
    expect(svelteSrc).toContain('.ph-proj-bots-row.is-expanded { flex-wrap: wrap; overflow-x: visible; }');
  });
});

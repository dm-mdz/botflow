// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { cleanup, fireEvent, render } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { presenceStore } from '../bindings/presence.svelte';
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
    dmConvId: 3000 + id,
    sortOrder: id,
    hidden: false,
    retired: false,
    isDefault,
  } as unknown as BotItem;
}

describe('P1 BF-1149: HarmonyOS 360vp Portrait Board Bot-Status Clearance & Overflow-X Bleed', () => {
  const origInnerWidth = window.innerWidth;

  beforeEach(() => {
    cleanup();
    resetTestHarness();
    Object.defineProperty(window, 'innerWidth', { configurable: true, writable: true, value: 360 });
    mockHostBridge({ apiBaseUrl: 'http://127.0.0.1:41688', formFactor: 'phone' });
    mockRpcTransport(async () => ({ ok: true, result: {} }));
    const bots = Array.from({ length: 8 }, (_, i) => makeBot(501 + i, 1, `Bot-${i + 1}`, i === 0));
    workspaceStore.projects = [makeProject(1, 'dao', 501)];
    workspaceStore.bots = bots;
    presenceStore.byBot = {
      501: { state: 'IDLE', updatedAt: Date.now() } as never,
      502: { state: 'THINKING', updatedAt: Date.now() } as never,
      503: { state: 'BUSY', updatedAt: Date.now() } as never,
      504: { state: 'BUSY', updatedAt: Date.now() } as never,
    };
    tasksStore.utilizationByProj = {
      1: {
        proj_id: 1,
        effective_busy: 3,
        effective_total: 8,
        effective_pct: 38,
        total_busy: 3,
        total_bots: 8,
        total_pct: 38,
        excluded_bot_ids: [],
        excluded_role_tiers: [],
      } as never,
    };
  });

  afterEach(() => {
    cleanup();
    presenceStore.byBot = {};
    tasksStore.utilizationByProj = {};
    mockHostBridge(null);
    mockRpcTransport(null);
    Object.defineProperty(window, 'innerWidth', { configurable: true, writable: true, value: origInnerWidth });
    vi.restoreAllMocks();
  });

  it('renders 28px compact BotAvatar at 360px/390px narrow portrait and switches reactively to 32px at 430px while keeping +N & util corner intact', async () => {
    const view = render(CompactMasterStage, {
      activeProjId: 1,
      onSelectProject: vi.fn(),
      onOpenChat: vi.fn(),
      onOpenBotSpace: vi.fn(),
    });
    await tick();

    const botsRow = view.getByTestId('phone-proj-bots-row-1');
    const getRowAvatars = () => Array.from(botsRow.querySelectorAll<HTMLElement>('[data-testid="bot-avatar"]'));

    expect(getRowAvatars()).toHaveLength(8);
    for (const av of getRowAvatars()) {
      expect(av.style.width).toBe('28px');
      expect(av.style.height).toBe('28px');
      expect(av.classList.contains('is-compact')).toBe(true);
    }

    // +3 toggle and fixed util corner both present on 360vp portrait card
    const moreBtn = view.getByTestId('phone-proj-bot-more-1');
    expect(moreBtn.textContent?.trim()).toBe('+3');
    expect(view.getByTestId('phone-proj-utilization-1')).toBeTruthy();

    // 390px iPhone portrait remains 28px
    Object.defineProperty(window, 'innerWidth', { configurable: true, writable: true, value: 390 });
    window.dispatchEvent(new Event('resize'));
    await tick();
    for (const av of getRowAvatars()) {
      expect(av.style.width).toBe('28px');
    }

    // 430px wide phone portrait upgrades cleanly to 32px
    Object.defineProperty(window, 'innerWidth', { configurable: true, writable: true, value: 430 });
    window.dispatchEvent(new Event('resize'));
    await tick();
    for (const av of getRowAvatars()) {
      expect(av.style.width).toBe('32px');
      expect(av.style.height).toBe('32px');
      expect(av.classList.contains('is-compact')).toBe(true);
    }

    // Expanding toggles .is-expanded for multi-row wrap
    await fireEvent.click(moreBtn);
    await tick();
    expect(botsRow.classList.contains('is-expanded')).toBe(true);
  });

  it('enforces >=10px gap, vertical/horizontal bleed padding + offsetting negative margins, expanded row-gap >=12px, and >=4px inter-bot prop clearance math', () => {
    const masterSrc = fs.readFileSync(
      path.resolve(__dirname, '../shells/compact/CompactMasterStage.svelte'),
      'utf-8',
    );
    const groupBarCss = fs.readFileSync(
      path.resolve(__dirname, '../components/common/project_group_bar.css'),
      'utf-8',
    );
    const avatarCss = fs.readFileSync(
      path.resolve(__dirname, '../components/common/bot_avatar.css'),
      'utf-8',
    );

    // 1) CompactMasterStage .ph-proj-bots-row bleed room & >=10px gap + expanded wrap row-gap >=12px
    const projRowMatch = masterSrc.match(/\.ph-proj-bots-row\s*\{([^}]+)\}/);
    expect(projRowMatch).not.toBeNull();
    const projRowBody = projRowMatch![1]!;
    const projGap = Number(projRowBody.match(/\bgap:\s*(\d+)px/)?.[1] ?? 0);
    expect(projGap).toBeGreaterThanOrEqual(10);
    expect(projRowBody).toMatch(/padding:\s*8px\s+6px\s+6px/);
    expect(projRowBody).toMatch(/margin:\s*-8px\s+-6px\s+-6px/);

    const expandedBlocks = Array.from(masterSrc.matchAll(/\.ph-proj-bots-row\.is-expanded\s*\{([^}]+)\}/g)).map(
      (m) => m[1]!,
    );
    const expandedJoined = expandedBlocks.join(' ');
    const expandedRowGap = Number(expandedJoined.match(/row-gap:\s*(\d+)px/)?.[1] ?? 0);
    const expandedColGap = Number(expandedJoined.match(/column-gap:\s*(\d+)px/)?.[1] ?? 0);
    expect(expandedRowGap).toBeGreaterThanOrEqual(12);
    expect(expandedColGap).toBeGreaterThanOrEqual(10);

    // 2) ProjectGroupBar .bf-pg-avatars matching bleed room & >=10px gap
    const pgRowMatch = groupBarCss.match(/\.bf-pg-avatars\s*\{([^}]+)\}/);
    expect(pgRowMatch).not.toBeNull();
    const pgRowBody = pgRowMatch![1]!;
    const pgGap = Number(pgRowBody.match(/\bgap:\s*(\d+)px/)?.[1] ?? 0);
    expect(pgGap).toBeGreaterThanOrEqual(10);
    expect(pgRowBody).toMatch(/padding:\s*7px\s+6px\s+5px/);
    expect(pgRowBody).toMatch(/margin:\s*-7px\s+-6px\s+-5px/);

    // 3) Scoped compact prop overhangs in bot_avatar.css for both .ph-proj-bots-row and .bf-pg-avatars
    const laptopMatch = avatarCss.match(
      /\.ph-proj-bots-row\s+\.bf-avatar\.is-compact\s+\.bf-prop-laptop,\s*\.bf-pg-avatars\s+\.bf-avatar\.is-compact\s+\.bf-prop-laptop\s*\{([^}]+)\}/,
    );
    expect(laptopMatch).not.toBeNull();
    const laptopLeft = Number(laptopMatch![1]!.match(/left:\s*(-?\d+)px/)?.[1] ?? -99);
    const laptopBottom = Number(laptopMatch![1]!.match(/bottom:\s*(-?\d+)px/)?.[1] ?? -99);
    expect(laptopLeft).toBe(-3);
    expect(laptopBottom).toBe(-2);
    expect(laptopMatch![1]).toMatch(/width:\s*14px/);
    expect(laptopMatch![1]).toMatch(/height:\s*10px/);

    const thinkMatch = avatarCss.match(
      /\.ph-proj-bots-row\s+\.bf-avatar\.is-compact\s+\.bf-prop-think,\s*\.bf-pg-avatars\s+\.bf-avatar\.is-compact\s+\.bf-prop-think\s*\{([^}]+)\}/,
    );
    expect(thinkMatch).not.toBeNull();
    const thinkRight = Number(thinkMatch![1]!.match(/right:\s*(-?\d+)px/)?.[1] ?? -99);
    const thinkTop = Number(thinkMatch![1]!.match(/top:\s*(-?\d+)px/)?.[1] ?? -99);
    expect(thinkRight).toBe(-3);
    expect(thinkTop).toBe(-4);

    const waitErrMatch = avatarCss.match(
      /\.ph-proj-bots-row\s+\.bf-avatar\.is-compact\s+\.bf-prop-wait,\s*\.ph-proj-bots-row\s+\.bf-avatar\.is-compact\s+\.bf-prop-error,\s*\.bf-pg-avatars\s+\.bf-avatar\.is-compact\s+\.bf-prop-wait,\s*\.bf-pg-avatars\s+\.bf-avatar\.is-compact\s+\.bf-prop-error\s*\{([^}]+)\}/,
    );
    expect(waitErrMatch).not.toBeNull();
    expect(waitErrMatch![1]).toMatch(/right:\s*-2px/);
    expect(waitErrMatch![1]).toMatch(/top:\s*-3px/);

    // 4) Quantitative clearance proof: adjacent overhangs strictly < gap with >=4px positive air gap
    const horizClearanceProj = projGap - (Math.abs(laptopLeft) + Math.abs(thinkRight));
    const horizClearancePg = pgGap - (Math.abs(laptopLeft) + Math.abs(thinkRight));
    const vertClearanceExpanded = expandedRowGap - (Math.abs(laptopBottom) + Math.abs(thinkTop));
    expect(horizClearanceProj).toBeGreaterThanOrEqual(4);
    expect(horizClearancePg).toBeGreaterThanOrEqual(4);
    expect(vertClearanceExpanded).toBeGreaterThanOrEqual(6);

    // 5) Active busy/thinking animations preserved (0 static downgrade)
    expect(avatarCss).toContain('animation: bf-plush-busy-soft 1.4s ease-in-out infinite');
    expect(avatarCss).toContain('animation: bf-prop-float 1.8s ease-in-out infinite');
    expect(avatarCss).toContain('animation: bf-dot-wave 1.15s ease-in-out infinite');
  });
});

// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { cleanup, fireEvent, render } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { BOARD_LONGPRESS_DELAY_MS } from '../lib/board_longpress_dnd';
import { projectGroupsStore } from '../bindings/project_groups.svelte';
import { workspaceStore, type BotItem, type ProjectItem } from '../bindings/workspace.svelte';
import CompactMasterStage from '../shells/compact/CompactMasterStage.svelte';
import { mockHostBridge, mockRpcTransport, resetTestHarness } from './test_harness';

function makeProject(id: number, name: string, managerBotId: number, sortOrder = id): ProjectItem {
  return {
    id,
    projUid: `proj_${id}`,
    name,
    description: '',
    workspacePath: `/workspace/p${id}`,
    archived: false,
    managerBotId,
    sortOrder,
    stages: [],
    homeModulesOrder: [],
  };
}

function makeBot(id: number, projId: number, name: string, isDirector = true): BotItem {
  return {
    id,
    botUid: `bot_${id}`,
    projId,
    name,
    vendor: 'claude',
    model: 'claude-sonnet-4',
    reasoningTier: 'medium',
    approvalMode: 'default',
    roleTier: isDirector ? 'director' : 'worker',
    dmConvId: 2000 + id,
    sortOrder: id,
    hidden: false,
    retired: false,
    isDefault: isDirector,
  } as unknown as BotItem;
}

function mockRect(el: Element, top: number, height: number): void {
  Object.defineProperty(el, 'getBoundingClientRect', {
    configurable: true,
    value: () => ({
      left: 0,
      right: 360,
      top,
      bottom: top + height,
      width: 360,
      height,
      x: 0,
      y: top,
      toJSON: () => ({}),
    }),
  });
}

function dispatchTouch(el: EventTarget, type: 'touchstart' | 'touchmove' | 'touchend' | 'touchcancel', x: number, y: number): void {
  const touch = { identifier: 1, clientX: x, clientY: y } as Touch;
  const ev = new Event(type, { bubbles: true, cancelable: true }) as TouchEvent;
  Object.defineProperty(ev, 'touches', { value: type === 'touchend' || type === 'touchcancel' ? [] : [touch] });
  Object.defineProperty(ev, 'changedTouches', { value: [touch] });
  el.dispatchEvent(ev);
}

describe('P1 BF-1176 (#1510): Portrait Home Board Long-Press Drag Reorder (Groups + Projects)', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    localStorage.clear();
    projectGroupsStore.setAccountScope('default');
    projectGroupsStore.reset();
    mockHostBridge({ apiBaseUrl: 'http://127.0.0.1:41688', formFactor: 'phone', hostPlatform: 'ios' });
    mockRpcTransport(async () => ({ ok: true, result: {} }));
    workspaceStore.projects = [
      makeProject(1, 'BotFlow', 101, 0),
      makeProject(2, 'Dao', 102, 1),
      makeProject(3, '赚钱项目', 103, 2),
      makeProject(4, '助理', 104, 3),
      makeProject(5, '笔记', 105, 4),
    ];
    workspaceStore.bots = [
      makeBot(101, 1, 'Director BF', true),
      makeBot(102, 2, 'Director Dao', true),
      makeBot(103, 3, 'Director Money', true),
      makeBot(104, 4, '小助理', true),
      makeBot(105, 5, '笔记助手', true),
      makeBot(106, 4, 'Bot 2', false),
      makeBot(107, 4, 'Bot 3', false),
      makeBot(108, 4, 'Bot 4', false),
      makeBot(109, 4, 'Bot 5', false),
      makeBot(110, 4, 'Bot 6', false),
    ];
  });

  afterEach(() => {
    cleanup();
    projectGroupsStore.setAccountScope('default');
    projectGroupsStore.reset();
    localStorage.clear();
    mockHostBridge(null);
    mockRpcTransport(null);
    vi.useRealTimers();
    vi.restoreAllMocks();
  });

  it('reorders groups (code / 搞钱) via long-press drag with lifted visual & drop-line class', async () => {
    const gCode = projectGroupsStore.createGroup('code', [1, 2])!;
    const gMoney = projectGroupsStore.createGroup('搞钱', [3])!;
    projectGroupsStore.toggleCollapsed(gCode.id);
    projectGroupsStore.toggleCollapsed(gMoney.id);

    const view = render(CompactMasterStage, {
      activeProjId: 1,
      onSelectProject: vi.fn(),
      onOpenChat: vi.fn(),
      onOpenBotSpace: vi.fn(),
    });
    await tick();

    const scrollEl = view.getByTestId('phone-master-stage');
    const codeBar = view.getByTestId(`project-group-bar-${gCode.id}`);
    const moneyBar = view.getByTestId(`project-group-bar-${gMoney.id}`);
    mockRect(scrollEl, 0, 700);
    mockRect(codeBar, 80, 50);
    mockRect(moneyBar, 140, 50);

    expect(scrollEl.classList.contains('is-board-dragging')).toBe(false);

    vi.useFakeTimers();
    dispatchTouch(codeBar, 'touchstart', 100, 100);
    vi.advanceTimersByTime(BOARD_LONGPRESS_DELAY_MS + 10);
    await tick();

    expect(scrollEl.classList.contains('is-board-dragging')).toBe(true);
    expect(codeBar.classList.contains('is-dragging')).toBe(true);

    // Drag code bar below the midpoint of 搞钱 bar (bottom half -> after)
    dispatchTouch(scrollEl, 'touchmove', 100, 175);
    await tick();
    expect(moneyBar.classList.contains('is-drop-after')).toBe(true);
    expect(codeBar.style.transform).toMatch(/translate3d\(0(px)?,\s*75px,\s*0(px)?\)/);

    dispatchTouch(scrollEl, 'touchend', 100, 175);
    await tick();

    expect(scrollEl.classList.contains('is-board-dragging')).toBe(false);
    expect(projectGroupsStore.sortedGroups.map((g) => g.name)).toEqual(['搞钱', 'code']);
  });

  it('reorders ungrouped projects (助理 / 笔记) and commits persisted sortOrder via workspaceStore.reorderProjects', async () => {
    const gCode = projectGroupsStore.createGroup('code', [1, 2])!;
    projectGroupsStore.toggleCollapsed(gCode.id);
    const reorderSpy = vi.spyOn(workspaceStore, 'reorderProjects').mockResolvedValue(undefined);

    const view = render(CompactMasterStage, {
      activeProjId: 4,
      onSelectProject: vi.fn(),
      onOpenChat: vi.fn(),
      onOpenBotSpace: vi.fn(),
    });
    await tick();

    const scrollEl = view.getByTestId('phone-master-stage');
    const card4 = view.getByTestId('phone-project-card-4');
    const card5 = view.getByTestId('phone-project-card-5');
    mockRect(scrollEl, 0, 700);
    mockRect(card4, 200, 120);
    mockRect(card5, 330, 120);

    vi.useFakeTimers();
    dispatchTouch(card4, 'touchstart', 120, 240);
    vi.advanceTimersByTime(BOARD_LONGPRESS_DELAY_MS + 10);
    await tick();
    expect(card4.classList.contains('is-dragging')).toBe(true);

    // Drag 助理 (4) after 笔记 (5)
    dispatchTouch(scrollEl, 'touchmove', 120, 415);
    await tick();
    expect(card5.classList.contains('is-drop-after')).toBe(true);

    dispatchTouch(scrollEl, 'touchend', 120, 415);
    await tick();

    expect(reorderSpy).toHaveBeenCalledTimes(1);
    expect(reorderSpy).toHaveBeenCalledWith([1, 2, 3, 5, 4]);
  });

  it('supports intra-group project reorder, dragging ungrouped project INTO a group, and dragging grouped project OUT to ungrouped drop zone', async () => {
    const gCode = projectGroupsStore.createGroup('code', [1, 2])!;
    const reorderSpy = vi.spyOn(workspaceStore, 'reorderProjects').mockResolvedValue(undefined);

    const view = render(CompactMasterStage, {
      activeProjId: 1,
      onSelectProject: vi.fn(),
      onOpenChat: vi.fn(),
      onOpenBotSpace: vi.fn(),
    });
    await tick();

    const scrollEl = view.getByTestId('phone-master-stage');
    const codeBar = view.getByTestId(`project-group-bar-${gCode.id}`);
    const card1 = view.getByTestId('phone-project-card-1');
    const card2 = view.getByTestId('phone-project-card-2');
    const card4 = view.getByTestId('phone-project-card-4');
    mockRect(scrollEl, 0, 900);
    mockRect(codeBar, 60, 50);
    mockRect(card1, 120, 100);
    mockRect(card2, 230, 100);
    mockRect(card4, 360, 100);

    // 1) Intra-group reorder: drag project 1 below project 2 inside 'code'
    vi.useFakeTimers();
    dispatchTouch(card1, 'touchstart', 100, 150);
    vi.advanceTimersByTime(BOARD_LONGPRESS_DELAY_MS + 10);
    await tick();
    dispatchTouch(scrollEl, 'touchmove', 100, 300);
    await tick();
    dispatchTouch(scrollEl, 'touchend', 100, 300);
    await tick();
    expect(projectGroupsStore.sortedGroups.find((g) => g.id === gCode.id)?.projectIds).toEqual([2, 1]);

    // 2) Drag ungrouped project 4 (助理) INTO 'code' group bar
    dispatchTouch(card4, 'touchstart', 100, 400);
    vi.advanceTimersByTime(BOARD_LONGPRESS_DELAY_MS + 10);
    await tick();
    dispatchTouch(scrollEl, 'touchmove', 100, 85);
    await tick();
    expect(codeBar.classList.contains('is-drop-into')).toBe(true);
    dispatchTouch(scrollEl, 'touchend', 100, 85);
    await tick();
    expect(projectGroupsStore.sortedGroups.find((g) => g.id === gCode.id)?.projectIds).toEqual([2, 1, 4]);

    // 3) Put ALL projects into 'code' so ungrouped list is empty, then drag project 4 OUT onto phone-board-ungroup-drop
    projectGroupsStore.moveProjectInGroup(3, gCode.id);
    projectGroupsStore.moveProjectInGroup(5, gCode.id);
    await tick();
    expect(view.queryByTestId('phone-board-ungroup-drop')).toBeNull();

    const groupedCard4 = view.getByTestId('phone-project-card-4');
    mockRect(groupedCard4, 320, 100);
    dispatchTouch(groupedCard4, 'touchstart', 100, 350);
    vi.advanceTimersByTime(BOARD_LONGPRESS_DELAY_MS + 10);
    await tick();

    const ungroupZone = view.getByTestId('phone-board-ungroup-drop');
    mockRect(ungroupZone, 520, 50);
    dispatchTouch(scrollEl, 'touchmove', 100, 545);
    await tick();
    expect(ungroupZone.classList.contains('is-drop-into')).toBe(true);

    dispatchTouch(scrollEl, 'touchend', 100, 545);
    await tick();
    expect(projectGroupsStore.sortedGroups.find((g) => g.id === gCode.id)?.projectIds).not.toContain(4);
    expect(reorderSpy).toHaveBeenCalledWith([2, 1, 3, 5, 4]);
  });

  it('preserves normal tap/open-chat, group collapse toggle, +N expand, PTR when idle, and enforces 0 idle touch-action:none & 0 hardcoded colors', async () => {
    const gCode = projectGroupsStore.createGroup('code', [1, 2])!;
    const onSelectProject = vi.fn();
    const onOpenChat = vi.fn();

    const view = render(CompactMasterStage, {
      activeProjId: 1,
      onSelectProject,
      onOpenChat,
      onOpenBotSpace: vi.fn(),
    });
    await tick();

    const scrollEl = view.getByTestId('phone-master-stage');
    // Normal group collapse tap works immediately
    const codeBar = view.getByTestId(`project-group-bar-${gCode.id}`);
    expect(codeBar.getAttribute('aria-expanded')).toBe('true');
    await fireEvent.click(codeBar);
    await tick();
    expect(codeBar.getAttribute('aria-expanded')).toBe('false');

    // +N bot overflow expand works cleanly
    const moreBtn = view.getByTestId('phone-proj-bot-more-4');
    expect(moreBtn.textContent?.trim()).toBe('+1');
    await fireEvent.click(moreBtn);
    await tick();
    expect(moreBtn.getAttribute('aria-expanded')).toBe('true');

    // Normal card tap opens Bot DM chat (BF-1119 fast path invokes onOpenChat directly when dmConvId>0)
    const card4Btn = view.getByTestId('phone-project-card-4').querySelector('.ph-proj-card-btn')!;
    await fireEvent.click(card4Btn);
    await tick();
    expect(onOpenChat).toHaveBeenCalledWith(2104, 4, 104);

    // Normal downward pull from top triggers PTR (not blocked when dragState.active is false)
    Object.defineProperty(scrollEl, 'scrollTop', { configurable: true, value: 0 });
    dispatchTouch(scrollEl, 'touchstart', 100, 100);
    dispatchTouch(scrollEl, 'touchmove', 100, 260);
    await tick();
    expect(view.getByTestId('phone-master-ptr').getAttribute('data-phase')).toBe('armed');
    dispatchTouch(scrollEl, 'touchend', 100, 260);
    await tick();

    // CSS hygiene: touch-action:none ONLY on .is-board-dragging (never idle), 0 hardcoded hex/rgba, 0 backdrop-filter:blur
    const stageSrc = fs.readFileSync(path.resolve(__dirname, '../shells/compact/CompactMasterStage.svelte'), 'utf8');
    const barCss = fs.readFileSync(path.resolve(__dirname, '../components/common/project_group_bar.css'), 'utf8');
    expect(stageSrc).toContain('.ph-master-scroll.is-board-dragging { touch-action: none;');
    expect(stageSrc).not.toMatch(/\.ph-master-scroll\s*\{[^}]*touch-action:\s*none/);
    expect(stageSrc).not.toMatch(/backdrop-filter\s*:\s*blur/);
    expect(barCss).not.toMatch(/#[0-9a-fA-F]{3,8}\b/);
    expect(barCss).not.toMatch(/rgba?\s*\(/);
    expect(barCss).not.toMatch(/backdrop-filter\s*:\s*blur/);
  });
});

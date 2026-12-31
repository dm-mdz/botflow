import { cleanup, fireEvent, render } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { prefsStore } from '../bindings/prefs.svelte';
import { presenceStore, type BotPresenceEntry } from '../bindings/presence.svelte';
import { tasksStore, type TaskItem } from '../bindings/tasks.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot, normalizeProject } from '../bindings/workspace_normalizers';
import HomeBotStrip from '../shells/wide/home/HomeBotStrip.svelte';
import HomeProjectCard from '../shells/wide/home/HomeProjectCard.svelte';
import HomeTaskBoard from '../shells/wide/home/HomeTaskBoard.svelte';
import {
  clearHomeModuleDrag,
  loadHomeModuleOrder,
  readHomeModuleDrag,
  saveHomeModuleOrder,
} from '../shells/wide/home/home_module_order';
import { resetTestHarness } from './test_harness';

function createMockDT() {
  const store = new Map<string, string>();
  return {
    effectAllowed: 'all',
    dropEffect: 'none',
    setData(type: string, val: string) {
      store.set(type, val);
    },
    getData(type: string) {
      return store.get(type) ?? '';
    },
  };
}

function makePresence(botId: number, state: BotPresenceEntry['state'], activeConvId: number | null = null): BotPresenceEntry {
  return {
    botId,
    state,
    bootEpoch: 1,
    presenceSeq: 1,
    activeTurnId: null,
    activeConvId,
    execDeviceId: '',
    canStop: false,
    leaseExpireMs: 0,
  };
}

describe('BF-723 P0 Subtraction: Home 详情面板 Clicks, Zero Hover-Lock, Grip-Only Module Drag & Preserved Avatar Poke', () => {
  beforeEach(() => {
    resetTestHarness();
    clearHomeModuleDrag();
    presenceStore.byBot = {};
    tasksStore.tasks = [];
    tasksStore.decisions = [];
    prefsStore.setHomeCardOrder(['stages', 'active-bots', 'bot-strip', 'task-board']);
  });

  afterEach(() => {
    cleanup();
    clearHomeModuleDrag();
    vi.restoreAllMocks();
  });

  it('deletes hover-lock completely: live Bot status & Task status updates reflect immediately even while pointer hovers', async () => {
    const bot1 = normalizeBot({ id: 1, proj_id: 10, name: 'BotA', vendor: 'claude', model: 'm', perm_mode: 'default', sort_order: 0 });
    const bot2 = normalizeBot({ id: 2, proj_id: 10, name: 'BotB', vendor: 'codex', model: 'm', perm_mode: 'default', sort_order: 1 });
    workspaceStore.bots = [bot1, bot2];
    presenceStore.byBot = {
      1: makePresence(1, 'IDLE'),
      2: makePresence(2, 'IDLE'),
    };

    const strip = render(HomeBotStrip, {
      projId: 10,
      projName: 'Alpha',
      bots: [bot1, bot2],
      onOpenBotConv: vi.fn(),
    });
    await tick();

    // Pointer enters Bot grid -> live transition of BotA to STREAMING MUST reflect immediately (0 hover-lock!)
    await fireEvent.pointerEnter(strip.getByTestId('home-bot-grid-10'));
    presenceStore.byBot = {
      ...presenceStore.byBot,
      1: makePresence(1, 'STREAMING', 90),
    };
    await tick();
    expect(strip.queryByTestId('home-bot-work-1')).not.toBeNull();
    expect(strip.queryByTestId('home-bot-pill-1')).toBeNull();
    strip.unmount();

    // Task board: pointer enters lanes -> task status change OPEN -> IN_PROGRESS reflects immediately!
    const t1: TaskItem = {
      id: 501, projId: 10, title: 'Task One', description: '', status: 'OPEN', assigneeBotId: 1,
      batchId: null, updatedAtMs: 1000,
    };
    tasksStore.tasks = [t1];
    const board = render(HomeTaskBoard, { projId: 10, onOpenBotConv: vi.fn() });
    await tick();
    expect(board.queryByTestId('htb-pending-501')).not.toBeNull();
    await fireEvent.pointerEnter(board.getByTestId('htb-lanes-10'));
    tasksStore.tasks = [{ ...t1, status: 'IN_PROGRESS', updatedAtMs: 2000 }];
    await tick();
    expect(board.queryByTestId('htb-run-task:501')).not.toBeNull();
    expect(board.queryByTestId('htb-pending-501')).toBeNull();
    board.unmount();
  });

  it('preserves <BotAvatar interactive={true}> poke & Enter/Space keyboard interaction on both working and idle HomeBotStrip cards', async () => {
    const botWork = normalizeBot({ id: 11, proj_id: 10, name: 'WorkerA', vendor: 'claude', model: 'm', perm_mode: 'default' });
    const botIdle = normalizeBot({ id: 12, proj_id: 10, name: 'IdleB', vendor: 'codex', model: 'm', perm_mode: 'default' });
    workspaceStore.bots = [botWork, botIdle];
    presenceStore.byBot = {
      11: makePresence(11, 'STREAMING', 91),
      12: makePresence(12, 'IDLE'),
    };

    const onOpenBotConv = vi.fn();
    const strip = render(HomeBotStrip, {
      projId: 10,
      projName: 'Alpha',
      bots: [botWork, botIdle],
      onOpenBotConv,
    });
    await tick();

    const avatars = strip.getAllByTestId('bot-avatar');
    expect(avatars).toHaveLength(2);
    for (const av of avatars) {
      expect(av.classList.contains('is-interactive')).toBe(true);
      expect(av.getAttribute('role')).toBe('button');
      expect(av.getAttribute('tabindex')).toBe('0');
    }

    // Click poke on working avatar shows poke bubble
    await fireEvent.click(avatars[0]!);
    await tick();
    expect(strip.queryAllByTestId('bot-poke-bubble').length).toBeGreaterThanOrEqual(1);

    // Keyboard Enter on idle avatar triggers poke bubble
    await fireEvent.keyDown(avatars[1]!, { key: 'Enter' });
    await tick();
    expect(strip.queryAllByTestId('bot-poke-bubble').length).toBeGreaterThanOrEqual(2);

    // Clicking Bot cards fires onOpenBotConv cleanly
    onOpenBotConv.mockClear();
    await fireEvent.click(strip.getByTestId('home-bot-work-11'));
    await fireEvent.click(strip.getByTestId('home-bot-pill-12'));
    expect(onOpenBotConv).toHaveBeenCalledTimes(2);
    strip.unmount();
  });

  it('restricts module drag strictly to .bf-hm-grip, preserves mode:* tags on reorder, keeps bot-card DnD separate, and sets pointer-events:none on hidden pane', async () => {
    const proj = normalizeProject({ id: 10, name: 'Alpha', sort_order: 0 });
    const bot1 = normalizeBot({ id: 21, proj_id: 10, name: 'B1', vendor: 'claude', model: 'm', perm_mode: 'default', sort_order: 0 });
    const bot2 = normalizeBot({ id: 22, proj_id: 10, name: 'B2', vendor: 'codex', model: 'm', perm_mode: 'default', sort_order: 1 });
    workspaceStore.projects = [proj];
    workspaceStore.bots = [bot1, bot2];
    prefsStore.setHomeCardOrder(['stages', 'active-bots', 'bot-strip', 'task-board', 'mode:detailed']);

    const onOpenBotConv = vi.fn();
    const card = render(HomeProjectCard, {
      proj,
      onOpenProject: vi.fn(),
      onOpenBotConv,
    });
    await tick();

    // 1) Outer .bf-hm-slot has NO draggable attribute; grip has draggable="true"
    const slotStrip = card.getByTestId('home-module-10-bot-strip');
    const gripStrip = card.getByTestId('home-module-grip-10-bot-strip');
    const slotBoard = card.getByTestId('home-module-10-task-board');
    expect(slotStrip.getAttribute('draggable')).toBeNull();
    expect(gripStrip.getAttribute('draggable')).toBe('true');

    // 2) Dragging Bot card inside HomeBotStrip NEVER starts a module drag
    const botDt = createMockDT();
    await fireEvent.dragStart(card.getByTestId('home-bot-pill-21'), { dataTransfer: botDt as unknown as DataTransfer });
    expect(readHomeModuleDrag(botDt as unknown as DataTransfer)).toBeNull();
    await fireEvent.dragEnd(card.getByTestId('home-bot-pill-21'));

    // 3) Dragging .bf-hm-grip reorders modules AND preserves mode:detailed in prefsStore.homeCardOrder!
    const modDt = createMockDT();
    slotBoard.getBoundingClientRect = () =>
      ({ top: 0, left: 0, bottom: 100, right: 300, width: 300, height: 100, x: 0, y: 0, toJSON: () => ({}) }) as DOMRect;
    await fireEvent.dragStart(gripStrip, { dataTransfer: modDt as unknown as DataTransfer });
    expect(readHomeModuleDrag(modDt as unknown as DataTransfer)).toEqual({ projId: 10, moduleId: 'bot-strip' });
    await fireEvent.dragOver(slotBoard, { dataTransfer: modDt as unknown as DataTransfer, clientY: 5 });
    await fireEvent.drop(slotBoard, { dataTransfer: modDt as unknown as DataTransfer, clientY: 5 });
    await fireEvent.dragEnd(gripStrip);
    await tick();
    expect(loadHomeModuleOrder(10)).toEqual(['stages', 'active-bots', 'task-board', 'bot-strip']);
    expect(prefsStore.homeCardOrder).toContain('mode:detailed');

    // 4) Direct saveHomeModuleOrder preserves mode:* tags too
    saveHomeModuleOrder(10, ['task-board', 'stages', 'active-bots', 'bot-strip']);
    expect(prefsStore.homeCardOrder).toContain('mode:detailed');

    // 5) Bot card click inside HomeProjectCard fires cleanly
    await fireEvent.click(card.getByTestId('home-bot-pill-22'));
    expect(onOpenBotConv).toHaveBeenCalledWith(10, expect.objectContaining({ id: 22 }));
    card.unmount();

    // 6) Hidden pane slot declares pointer-events: none in app.css
    const fsId: string = 'node:fs';
    const pathId: string = 'node:path';
    const fsMod = (await import(/* @vite-ignore */ fsId)) as { readFileSync: (p: string, enc: 'utf-8') => string };
    const pathMod = (await import(/* @vite-ignore */ pathId)) as { resolve: (...s: string[]) => string };
    const cwd = (globalThis as unknown as { process: { cwd(): string } }).process.cwd();
    const css = fsMod.readFileSync(pathMod.resolve(cwd, 'src/styles/app.css'), 'utf-8');
    expect(css).toMatch(/\.bf-pane-slot\.bf-pane-hidden\s*\{[^}]*pointer-events:\s*none;/s);
  });
});

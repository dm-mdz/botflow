import fs from 'node:fs';
import path from 'node:path';
import { fireEvent, render, screen } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { chatStore } from '../bindings/chat.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { sidebarTreeStore } from '../bindings/sidebar_tree.svelte';
import { workspaceStore, type BotItem, type ProjectItem } from '../bindings/workspace.svelte';
import { normalizeBot, normalizeProject } from '../bindings/workspace_normalizers';
import SidebarProjectTree from '../shells/wide/sidebar/SidebarProjectTree.svelte';
import { resetTestHarness } from './test_harness';

const SIDEBAR_ITEMS_CSS_PATH = path.resolve(
  __dirname,
  '../shells/wide/sidebar/bot_sidebar_items.css',
);

function makeProject(overrides: Record<string, unknown> = {}): ProjectItem {
  return normalizeProject({
    id: 1,
    proj_uid: 'proj-uid-1100-a',
    name: 'Project Alpha',
    work_dir: '/workspace/alpha',
    manager_bot_id: 10,
    sort_order: 0,
    ...overrides,
  });
}

function makeBot(overrides: Record<string, unknown> = {}): BotItem {
  return normalizeBot({
    id: 10,
    bot_uid: 'bot-uid-1100-lead',
    proj_id: 1,
    name: 'Director',
    role: 'Director',
    vendor: 'agy',
    model: 'gemini-4-neon-high',
    perm_mode: 'auto',
    is_manager: true,
    sort_order: 0,
    dm_conv_id: 100,
    ...overrides,
  });
}

function mockTouchMatchMedia(isTouch: boolean): () => void {
  const orig = window.matchMedia;
  Object.defineProperty(window, 'matchMedia', {
    configurable: true,
    writable: true,
    value: vi.fn((query: string) => ({
      matches: isTouch && /hover:\s*none|pointer:\s*coarse/i.test(query),
      media: query,
      onchange: null,
      addListener: vi.fn(),
      removeListener: vi.fn(),
      addEventListener: vi.fn(),
      removeEventListener: vi.fn(),
      dispatchEvent: vi.fn(),
    })),
  });
  return () => {
    Object.defineProperty(window, 'matchMedia', {
      configurable: true,
      writable: true,
      value: orig,
    });
  };
}

describe('P1 BF-1100: Touch/iPad Reachability for Sidebar +/... Actions + Desktop Zero-Idle-Gap', () => {
  let restoreMatchMedia: (() => void) | null = null;

  beforeEach(() => {
    resetTestHarness();
    prefsStore.setLang('zh-CN');
    vi.useFakeTimers();
  });

  afterEach(() => {
    vi.useRealTimers();
    restoreMatchMedia?.();
    restoreMatchMedia = null;
  });

  it('CSS reveals .bf-tree-act & .bf-edit-bot on @media (hover: none), (pointer: coarse) for active/current and .is-actions-open rows while idle rows stay width: 0', () => {
    const css = fs.readFileSync(SIDEBAR_ITEMS_CSS_PATH, 'utf8');
    expect(css).toMatch(/\.bf-tree-act\s*\{[^}]*width:\s*0;[^}]*opacity:\s*0;[^}]*pointer-events:\s*none;/s);
    expect(css).toMatch(/\n\.bf-edit-bot\s*\{[^}]*width:\s*0;[^}]*opacity:\s*0;[^}]*pointer-events:\s*none;/s);
    expect(css).toMatch(/@media\s*\(hover:\s*none\),\s*\(pointer:\s*coarse\)\s*\{[^}]*\.bf-tree-proj-row\.is-current\s+\.bf-tree-act,\s*\.bf-tree-proj-row\.is-actions-open\s+\.bf-tree-act/s);
    expect(css).toMatch(/@media\s*\(hover:\s*none\),\s*\(pointer:\s*coarse\)\s*\{[^}]*\.bf-tree-lead-wrap\.is-active\s+\.bf-edit-bot,\s*\.bf-tree-sub-wrap\.is-active\s+\.bf-edit-bot/s);
    expect(css).toMatch(/@media\s*\(hover:\s*none\),\s*\(pointer:\s*coarse\)\s*\{[^}]*\.bf-bot-wrap\.is-active\s+\.bf-edit-bot,\s*\.bf-bot-wrap\.is-actions-open\s+\.bf-edit-bot/s);
    expect(css).toMatch(/\.bf-sidebar\.is-portrait\s+\.bf-tree-proj-row\.is-current\s+\.bf-tree-act\s*\{[^}]*width:\s*28px;[^}]*height:\s*28px;/s);
  });

  it('touch tap-expand reveals .is-actions-open on non-current project rows while desktop click keeps rows flush', async () => {
    const projA = makeProject({ id: 1, name: 'Alpha', manager_bot_id: 10 });
    const projB = makeProject({ id: 2, proj_uid: 'proj-uid-1100-b', name: 'Beta', manager_bot_id: 0, sort_order: 1 });
    workspaceStore.projects = [projA, projB];
    workspaceStore.bots = [makeBot({ id: 10, proj_id: 1 })];
    sidebarTreeStore.projExpandOverrides = { 1: true, 2: false };
    sidebarTreeStore.initialExpandSeeded = true;

    restoreMatchMedia = mockTouchMatchMedia(true);
    const view = render(SidebarProjectTree, {
      activeProjId: 1,
      activeConvId: 100,
      searchQuery: '',
      onSelectBot: () => {},
      onSelectConv: () => {},
      onOpenProjectMenu: () => {},
      onOpenProjectQuickAdd: () => {},
      onOpenBotMenu: () => {},
      onOpenGroupConvMenu: () => {},
    });

    const betaBtn = screen.getByTestId('sidebar-proj-toggle-2');
    const betaRow = betaBtn.closest('.bf-tree-proj-row') as HTMLElement;
    expect(betaRow.classList.contains('is-current')).toBe(false);
    expect(betaRow.classList.contains('is-actions-open')).toBe(false);

    // Touch tap expands Beta and opens .is-actions-open so + and ... are immediately reachable
    await fireEvent.click(betaBtn);
    expect(betaRow.classList.contains('is-actions-open')).toBe(true);

    // Collapsing Beta clears .is-actions-open cleanly
    await fireEvent.click(betaBtn);
    expect(betaRow.classList.contains('is-actions-open')).toBe(false);

    // On desktop fine-pointer, expanding Beta does NOT set .is-actions-open (hover-only stays flush)
    restoreMatchMedia();
    restoreMatchMedia = mockTouchMatchMedia(false);
    await fireEvent.click(betaBtn);
    expect(betaRow.classList.contains('is-actions-open')).toBe(false);

    view.unmount();
  });

  it('touch long-press toggles .is-actions-open on project and inactive bot rows without triggering click, and cancels on drag move', async () => {
    const proj = makeProject({ id: 1, name: 'Alpha', manager_bot_id: 10 });
    const proj2 = makeProject({ id: 2, proj_uid: 'proj-uid-1100-b', name: 'Beta', manager_bot_id: 0, sort_order: 1 });
    const lead = makeBot({ id: 10, proj_id: 1, name: 'Director', is_manager: true, dm_conv_id: 100 });
    const sub = makeBot({ id: 20, bot_uid: 'bot-uid-1100-sub', proj_id: 1, name: 'Worker', is_manager: false, dm_conv_id: 200 });
    workspaceStore.projects = [proj, proj2];
    workspaceStore.bots = [lead, sub];
    chatStore.conversations = [
      { id: 100, projId: 1, title: 'Director', isGroup: false, kind: 'dm_human', memberBotIds: [10], pinned: false, dissolved: false, unreadCount: 0 },
      { id: 200, projId: 1, title: 'Worker', isGroup: false, kind: 'dm_human', memberBotIds: [20], pinned: false, dissolved: false, unreadCount: 0 },
    ];
    sidebarTreeStore.projExpandOverrides = { 1: true, 2: false };
    sidebarTreeStore.initialExpandSeeded = true;

    let selectedBotId: number | null = null;
    restoreMatchMedia = mockTouchMatchMedia(true);
    const view = render(SidebarProjectTree, {
      activeProjId: 1,
      activeConvId: 100,
      searchQuery: '',
      onSelectBot: (_pid: number, bot: BotItem) => { selectedBotId = bot.id; },
      onSelectConv: () => {},
      onOpenProjectMenu: () => {},
      onOpenProjectQuickAdd: () => {},
      onOpenBotMenu: () => {},
      onOpenGroupConvMenu: () => {},
    });

    // Long-press non-current project row Beta -> reveals .is-actions-open without expanding it
    const betaBtn = screen.getByTestId('sidebar-proj-toggle-2');
    const betaRow = betaBtn.closest('.bf-tree-proj-row') as HTMLElement;
    await fireEvent.pointerDown(betaBtn, { pointerType: 'touch', clientX: 20, clientY: 20 });
    vi.advanceTimersByTime(430);
    await Promise.resolve();
    expect(betaRow.classList.contains('is-actions-open')).toBe(true);
    // Trailing synthetic click is suppressed so Beta stays collapsed
    await fireEvent.click(betaBtn);
    expect(betaBtn.getAttribute('aria-expanded')).toBe('false');

    // Dragging finger >8px cancels long-press cleanly
    const subBtn = screen.getByTestId('sidebar-bot-20');
    const subWrap = subBtn.closest('.bf-bot-wrap') as HTMLElement;
    await fireEvent.pointerDown(subBtn, { pointerType: 'touch', clientX: 10, clientY: 10 });
    await fireEvent.pointerMove(subBtn, { pointerType: 'touch', clientX: 10, clientY: 30 });
    vi.advanceTimersByTime(450);
    await Promise.resolve();
    expect(subWrap.classList.contains('is-actions-open')).toBe(false);

    // Proper long-press on inactive bot row reveals .is-actions-open without switching active bot
    await fireEvent.pointerDown(subBtn, { pointerType: 'touch', clientX: 10, clientY: 10 });
    vi.advanceTimersByTime(430);
    await Promise.resolve();
    expect(subWrap.classList.contains('is-actions-open')).toBe(true);
    await fireEvent.click(subBtn);
    expect(selectedBotId).toBeNull();

    view.unmount();
  });
});

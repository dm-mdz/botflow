import fs from 'node:fs';
import path from 'node:path';
import { fireEvent, render, screen } from '@testing-library/svelte';
import { beforeEach, describe, expect, it } from 'vitest';
import { chatStore } from '../bindings/chat.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { sidebarTreeStore } from '../bindings/sidebar_tree.svelte';
import { workspaceStore, type BotItem, type ProjectItem } from '../bindings/workspace.svelte';
import { normalizeBot, normalizeProject } from '../bindings/workspace_normalizers';
import SidebarProjectTree from '../shells/wide/sidebar/SidebarProjectTree.svelte';
import { assertTargetFilesZeroCssIssues } from './css_isolation_audit';
import { resetTestHarness } from './test_harness';

const UI_SRC_ROOT = path.resolve(__dirname, '..');

function readUiSrc(relPath: string): string {
  return fs.readFileSync(path.join(UI_SRC_ROOT, relPath), 'utf8');
}

function extractSvelteStyles(src: string): string {
  const blocks: string[] = [];
  const re = /<style\b[^>]*>([\s\S]*?)<\/style>/gi;
  let m: RegExpExecArray | null;
  while ((m = re.exec(src)) !== null) {
    blocks.push(m[1] ?? '');
  }
  return blocks.join('\n');
}

function isFineHoverMediaPrelude(prelude: string): boolean {
  const norm = prelude.replace(/\s+/g, ' ').trim().toLowerCase();
  if (!norm.startsWith('@media')) return false;
  return /\(\s*hover\s*:\s*hover\s*\)/.test(norm) && /\(\s*pointer\s*:\s*fine\s*\)/.test(norm);
}

/**
 * Parses CSS block structure (stripping comments) and returns every selector containing
 * `:hover` that is NOT nested inside `@media (hover: hover) and (pointer: fine)`.
 */
function findUnguardedHoverRules(rawCss: string): string[] {
  const css = rawCss.replace(/\/\*[\s\S]*?\*\//g, '');
  const unguarded: string[] = [];
  const stack: Array<{ isFineHoverGuard: boolean }> = [];
  let buf = '';
  let inSingle = false;
  let inDouble = false;

  for (let i = 0; i < css.length; i += 1) {
    const ch = css[i];
    const prev = i > 0 ? css[i - 1] : '';
    if (!inDouble && ch === "'" && prev !== '\\') {
      inSingle = !inSingle;
      buf += ch;
      continue;
    }
    if (!inSingle && ch === '"' && prev !== '\\') {
      inDouble = !inDouble;
      buf += ch;
      continue;
    }
    if (inSingle || inDouble) {
      buf += ch;
      continue;
    }

    if (ch === '{') {
      const prelude = buf.replace(/\s+/g, ' ').trim();
      buf = '';
      const isAtRule = prelude.startsWith('@');
      const guarded = stack.some((frame) => frame.isFineHoverGuard);
      if (!isAtRule && /:hover\b/.test(prelude) && !guarded) {
        unguarded.push(prelude);
      }
      stack.push({ isFineHoverGuard: isAtRule && isFineHoverMediaPrelude(prelude) });
    } else if (ch === '}') {
      buf = '';
      stack.pop();
    } else if (ch === ';') {
      buf = '';
    } else {
      buf += ch;
    }
  }
  return unguarded;
}

function stripTouchOnlyMediaBlocks(rawCss: string): string {
  const css = rawCss.replace(/\/\*[\s\S]*?\*\//g, '');
  let out = '';
  let i = 0;
  const re = /@media\s*\(\s*hover\s*:\s*none\s*\)\s*,\s*\(\s*pointer\s*:\s*coarse\s*\)\s*\{/g;
  let m: RegExpExecArray | null;
  while ((m = re.exec(css)) !== null) {
    out += css.slice(i, m.index);
    let depth = 1;
    let j = m.index + m[0].length;
    while (j < css.length && depth > 0) {
      if (css[j] === '{') depth += 1;
      else if (css[j] === '}') depth -= 1;
      j += 1;
    }
    i = j;
    re.lastIndex = j;
  }
  out += css.slice(i);
  return out;
}

function makeProject(overrides: Record<string, unknown> = {}): ProjectItem {
  return normalizeProject({
    id: 1,
    proj_uid: 'proj-uid-1008',
    name: 'BotFlow Mobile',
    work_dir: '/repo/botflow',
    manager_bot_id: 10,
    sort_order: 0,
    ...overrides,
  });
}

function makeBot(overrides: Record<string, unknown> = {}): BotItem {
  return normalizeBot({
    id: 10,
    bot_uid: 'bot-uid-1008-lead',
    proj_id: 1,
    name: '总监',
    role: '主控',
    vendor: 'agy',
    model: 'gemini-4-neon-high',
    perm_mode: 'auto',
    is_manager: true,
    sort_order: 0,
    dm_conv_id: 100,
    ...overrides,
  });
}

const GUARDED_CSS_FILES = [
  'shells/wide/sidebar/bot_sidebar_items.css',
  'shells/wide/sidebar/bot_sidebar.css',
  'shells/wide/sidebar/profile_menu.css',
  'shells/wide/sidebar/activity_rail.css',
  'shells/compact/compact_shell.css',
  'shells/compact/compact_chrome.css',
  'shells/compact/compact_drawer.css',
  'components/common/context_menu.css',
  'components/workbench/tasks/approvals_center_pane.css',
  'components/workbench/workbench/bot_library_tab.css',
  'components/workbench/workbench/bot_devices_tab.css',
  'components/workbench/workbench/bot_dynamic_tab.css',
  'components/workbench/workbench/workbench_pane.css',
  'components/workbench/files/files_pane_tree.css',
  'components/chat/message_bubble.css',
] as const;

const GUARDED_SVELTE_FILES = [
  'components/workbench/workbench/DeviceSquareCard.svelte',
] as const;

describe('BF-1008: Class-Wide iOS Sticky-Hover Isolation & Touch Single-Tap Regression Gate', () => {
  beforeEach(() => {
    resetTestHarness();
    prefsStore.setLang('zh-CN');
  });

  it('parser flags unguarded :hover selectors and accepts @media (hover: hover) and (pointer: fine)', () => {
    const dirty = `
      .bf-tree-proj-row:hover .bf-tree-act { opacity: 1; }
      @media (hover: hover) and (pointer: fine) {
        .bf-bot-row:hover { background: red; }
      }
      @media (max-width: 600px) {
        .bf-lib-row:hover { background: blue; }
      }
    `;
    expect(findUnguardedHoverRules(dirty)).toEqual([
      '.bf-tree-proj-row:hover .bf-tree-act',
      '.bf-lib-row:hover',
    ]);
  });

  it('enforces zero unguarded :hover rules across sidebar, compact shell (excl. WB-A/WB-B chat/md), and shared list-row CSS', () => {
    const violations: Array<{ file: string; selectors: string[] }> = [];

    for (const rel of GUARDED_CSS_FILES) {
      const unguarded = findUnguardedHoverRules(readUiSrc(rel));
      if (unguarded.length > 0) {
        violations.push({ file: rel, selectors: unguarded });
      }
    }

    for (const rel of GUARDED_SVELTE_FILES) {
      const css = extractSvelteStyles(readUiSrc(rel));
      const unguarded = findUnguardedHoverRules(css);
      if (unguarded.length > 0) {
        violations.push({ file: rel, selectors: unguarded });
      }
    }

    const compactDir = path.join(UI_SRC_ROOT, 'shells/compact');
    for (const entry of fs.readdirSync(compactDir)) {
      if (!entry.endsWith('.svelte')) continue;
      const rel = `shells/compact/${entry}`;
      const css = extractSvelteStyles(readUiSrc(rel));
      const unguarded = findUnguardedHoverRules(css);
      if (unguarded.length > 0) {
        violations.push({ file: rel, selectors: unguarded });
      }
    }

    expect(violations).toEqual([]);
  });

  it('BF-1059: preserves desktop pointer hover & keyboard :focus-within while keeping .bf-tree-act, .bf-edit-bot & .bf-fe-row-act hidden by default on unselected touch/portrait rows', () => {
    const itemsCss = readUiSrc('shells/wide/sidebar/bot_sidebar_items.css');
    const sidebarCss = readUiSrc('shells/wide/sidebar/bot_sidebar.css');
    const filesTreeCss = readUiSrc('components/workbench/files/files_pane_tree.css');
    const bubbleCss = readUiSrc('components/chat/message_bubble.css');

    // Desktop fine-pointer hover remains intact
    expect(itemsCss).toContain('@media (hover: hover) and (pointer: fine)');
    expect(itemsCss).toContain('.bf-tree-proj-row:hover .bf-tree-act');
    expect(itemsCss).toContain('.bf-tree-lead-wrap:hover .bf-edit-bot');
    expect(itemsCss).toContain('.bf-tree-sub-wrap:hover .bf-edit-bot');
    expect(itemsCss).toContain('.bf-bot-wrap:hover');
    expect(sidebarCss).toContain('@media (hover: hover) and (pointer: fine)');
    expect(sidebarCss).toContain('.bf-bot-row:hover');
    expect(sidebarCss).toContain('.bf-bot-row:active');

    // Unselected row actions stay hidden (opacity: 0) by default — NO forced always-visible opacity: 0.78/0.72/0.85!
    expect(itemsCss).not.toMatch(/opacity:\s*0\.78\b/);
    expect(itemsCss).not.toMatch(/opacity:\s*0\.72\b/);
    expect(filesTreeCss).not.toMatch(/opacity:\s*0\.85\b/);
    expect(itemsCss).toMatch(/\.bf-tree-act\s*\{[^}]*opacity:\s*0;/s);
    expect(itemsCss).toMatch(/\.bf-edit-bot\s*\{[^}]*opacity:\s*0;/s);
    expect(filesTreeCss).toMatch(/\.bf-fe-row-act\s*\{[^}]*opacity:\s*0;/s);

    // BF-1063 + BF-1100: Desktop/base CSS keeps 0 .is-current/.is-active forced-visible rules (hidden collapsed to width: 0),
    // while @media (hover: none), (pointer: coarse) restores touch/iPad reachability on active & .is-actions-open rows.
    const desktopBaseCss = stripTouchOnlyMediaBlocks(itemsCss);
    expect(desktopBaseCss).not.toMatch(/\.bf-tree-proj-row\.is-current\s+\.bf-tree-act/s);
    expect(desktopBaseCss).not.toMatch(/\.bf-tree-lead-wrap\.is-(?:active|current)\s+\.bf-edit-bot/s);
    expect(desktopBaseCss).not.toMatch(/\.bf-bot-wrap\.is-(?:active|current)\s+\.bf-edit-bot\s*[,{]/s);
    expect(itemsCss).toMatch(/\.bf-tree-proj-row:focus-within\s+\.bf-tree-act[^{]*\{[^}]*opacity:\s*1;/s);
    expect(itemsCss).toMatch(/\.bf-tree-lead-wrap:focus-within\s+\.bf-edit-bot,\s*\.bf-tree-sub-wrap:focus-within\s+\.bf-edit-bot[^{]*\{[^}]*opacity:\s*1;/s);
    expect(itemsCss).toMatch(/\.bf-bot-wrap:focus-within\s+\.bf-edit-bot[^{]*\{[^}]*opacity:\s*1;/s);
    expect(itemsCss).toMatch(/\.bf-sidebar\.is-portrait\s+\.bf-tree-proj-row:focus-within\s+\.bf-tree-act[^{]*\{[^}]*width:\s*28px;/s);
    expect(itemsCss).toMatch(/@media\s*\(hover:\s*none\),\s*\(pointer:\s*coarse\)\s*\{[^}]*\.bf-tree-proj-row\.is-current\s+\.bf-tree-act[^{]*\{[^}]*width:\s*26px;[^}]*opacity:\s*1;[^}]*pointer-events:\s*auto;/s);
    expect(filesTreeCss).toMatch(/\.bf-fe-tr\.is-selected\s+\.bf-fe-row-act,\s*\.bf-fe-tr\.is-current\s+\.bf-fe-row-act,\s*\.bf-fe-tr:focus-within\s+\.bf-fe-row-act\s*\{[^}]*opacity:\s*1;/s);

    expect(bubbleCss).toMatch(/@media\s*\(hover:\s*none\),\s*\(pointer:\s*coarse\)\s*\{[^}]*\.bf-bubble-actions\s*\{[^}]*opacity:\s*1;/s);
  });

  it('activates Project expand/collapse, Bot select, and row actions on single click without prior hover', async () => {
    const proj = makeProject({ id: 1, name: 'Alpha' });
    const lead = makeBot({ id: 10, proj_id: 1, name: '总监', is_manager: true, dm_conv_id: 100 });
    const sub = makeBot({ id: 20, bot_uid: 'bot-uid-1008-sub', proj_id: 1, name: '内核研发', is_manager: false, dm_conv_id: 200 });

    workspaceStore.projects = [proj];
    workspaceStore.bots = [lead, sub];
    chatStore.conversations = [
      { id: 100, projId: 1, title: '总监', isGroup: false, kind: 'dm_human', memberBotIds: [10], pinned: false, dissolved: false, unreadCount: 0 },
      { id: 200, projId: 1, title: '内核研发', isGroup: false, kind: 'dm_human', memberBotIds: [20], pinned: false, dissolved: false, unreadCount: 1 },
    ];
    sidebarTreeStore.projExpandOverrides = { 1: false };
    sidebarTreeStore.initialExpandSeeded = true;

    let selectedBotId: number | null = null;
    let quickAddProjId: number | null = null;
    let menuProjId: number | null = null;
    let menuBotId: number | null = null;

    const view = render(SidebarProjectTree, {
      activeProjId: 1,
      activeConvId: 100,
      searchQuery: '',
      onSelectBot: (_pid: number, bot: BotItem) => { selectedBotId = bot.id; },
      onSelectConv: () => {},
      onOpenProjectMenu: (_ev: MouseEvent, p: ProjectItem) => { menuProjId = p.id; },
      onOpenProjectQuickAdd: (_ev: MouseEvent, p: ProjectItem) => { quickAddProjId = p.id; },
      onOpenBotMenu: (_ev: MouseEvent, _pid: number, bot: BotItem) => { menuBotId = bot.id; },
      onOpenGroupConvMenu: () => {},
    });

    const projBtn = screen.getByTestId('sidebar-proj-toggle-1');
    expect(projBtn.getAttribute('aria-expanded')).toBe('false');

    // Single tap expands project immediately
    await fireEvent.click(projBtn);
    expect(projBtn.getAttribute('aria-expanded')).toBe('true');

    // Single tap on project row actions works directly
    await fireEvent.click(screen.getByTestId('sidebar-proj-add-1'));
    expect(quickAddProjId).toBe(1);
    await fireEvent.click(screen.getByTestId('sidebar-proj-more-1'));
    expect(menuProjId).toBe(1);

    // Single tap on bot row selects immediately without double-tap
    await fireEvent.click(screen.getByTestId('sidebar-bot-20'));
    expect(selectedBotId).toBe(20);

    // Single tap on bot more button opens menu without triggering row selection again
    selectedBotId = null;
    await fireEvent.click(screen.getByTestId('sidebar-bot-more-20'));
    expect(menuBotId).toBe(20);
    expect(selectedBotId).toBeNull();

    view.unmount();
  });

  it('introduces zero CSS collisions, zero :global() in plain .css, and zero Svelte style orphans across modified files', () => {
    const res = assertTargetFilesZeroCssIssues(UI_SRC_ROOT, [
      ...GUARDED_CSS_FILES,
      ...GUARDED_SVELTE_FILES,
    ]);
    expect(res.collisionsInvolvingTargets).toEqual([]);
    expect(res.globalInCssInTargets).toEqual([]);
    expect(res.orphansInTargets).toEqual([]);
  });
});

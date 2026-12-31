import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it } from 'vitest';
import { acctUsageStore } from '../bindings/acct_usage.svelte';
import { catalogStore, normalizeHarnessDiagItem } from '../bindings/catalog.svelte';
import { chatStore } from '../bindings/chat.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { routerStore } from '../bindings/router.svelte';
import { sidebarTreeStore } from '../bindings/sidebar_tree.svelte';
import { workspaceStore, type BotItem, type ProjectItem } from '../bindings/workspace.svelte';
import { normalizeBot, normalizeProject } from '../bindings/workspace_normalizers';
import QuotaPopover from '../shells/wide/sidebar/QuotaPopover.svelte';
import SidebarProjectTree from '../shells/wide/sidebar/SidebarProjectTree.svelte';
import { clearQuotaSwrCache } from '../lib/quota_fetch_helper';
import { mockRpcTransport, resetTestHarness } from './test_harness';

async function readUiFile(relPath: string): Promise<string> {
  const fsModName = ['node', 'fs'].join(':');
  const fsMod = (await import(/* @vite-ignore */ fsModName)) as {
    readFileSync: (filePath: string, encoding: 'utf-8') => string;
  };
  return fsMod.readFileSync(relPath, 'utf-8');
}

function makeProject(overrides: Record<string, unknown> = {}): ProjectItem {
  return normalizeProject({
    id: 1,
    proj_uid: 'proj-uid-1',
    name: 'BotFlow Core',
    work_dir: '/repo/botflow',
    manager_bot_id: 10,
    sort_order: 0,
    ...overrides,
  });
}

function makeBot(overrides: Record<string, unknown> = {}): BotItem {
  return normalizeBot({
    id: 10,
    bot_uid: 'bot-uid-10',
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

describe('BF-618: ANOM-7 QuotaPopover top-row deduplication & ANOM-8 sidebar more-button slot avoidance', () => {
  beforeEach(() => {
    resetTestHarness();
    clearQuotaSwrCache();
    prefsStore.setLang('zh-CN');
    acctUsageStore.providers = [];
    acctUsageStore.quotaByProvider = {};
    acctUsageStore.usageRecords = [];
    catalogStore.harnessDiag = {};
    workspaceStore.projects = [];
    workspaceStore.bots = [];
    chatStore.conversations = [];
    routerStore.selectedBotId = 0;
    sidebarTreeStore.projExpandOverrides = {};
    sidebarTreeStore.leadExpandOverrides = {};
    sidebarTreeStore.initialExpandSeeded = false;
  });

  afterEach(() => {
    clearQuotaSwrCache();
    prefsStore.setLang('zh-CN');
  });

  it('ANOM-7: hides redundant top-row percentage when bucketGroups exist and clearly labels todayTok', async () => {
    acctUsageStore.providers = [
      { id: 1, vendor: 'agy', label: 'Antigravity', active: true, hasSecret: false, authKind: 'cli' },
    ];
    catalogStore.harnessDiag = {
      agy: normalizeHarnessDiagItem({
        vendor: 'agy',
        cli: 'agy',
        path: '/usr/local/bin/agy',
        status: 'ok',
        logged_in: true,
        installed: true,
        version: '1.6.0',
      }),
    };
    workspaceStore.bots = [makeBot({ id: 10, vendor: 'agy', model: 'gemini-4-neon-high' })];
    routerStore.selectedBotId = 10;

    const nowMs = Date.now();
    mockRpcTransport(async (req) => {
      if (req.method === 'acct.quota.get' || req.method === 'acct.quota.probe') {
        return {
          ok: true,
          result: {
            vendor: 'agy',
            valid: true,
            stale: false,
            data_source: 'exact',
            plan: 'Antigravity',
            buckets: [
              { group: 'Gemini Models', window: '7d', remaining_ratio: 1.0 },
              { group: 'Gemini Models', window: '5h', remaining_ratio: 0.65 },
            ],
          },
        };
      }
      if (req.method === 'acct.usage.query') {
        return {
          ok: true,
          result: {
            turns: [{ vendor: 'agy', input_tokens: 800_000, output_tokens: 32_000, created_ms: nowMs }],
          },
        };
      }
      return { ok: true, result: {} };
    });

    const qp = render(QuotaPopover, { open: true, onClose: () => {} });
    await waitFor(() => {
      expect(screen.getByTestId('quota-channel-today-agy').textContent?.trim()).toBe('今日 832K tok');
    });
    // Top row must NOT show duplicated / confusing 5h 65% or 100% badge
    expect(screen.queryByTestId('quota-channel-badge-agy')).toBeNull();
    const topRow = screen.getByTestId('quota-channel-agy').querySelector('.bf-qp-top');
    expect(topRow?.textContent).not.toContain('65%');
    expect(topRow?.textContent).not.toContain('100%');
    // Lower bucket rows still accurately show both 7d 100% and 5h 65%
    const poolText = screen.getByTestId('quota-pool-current').textContent ?? '';
    expect(poolText).toContain('7d');
    expect(poolText).toContain('100%');
    expect(poolText).toContain('5h');
    expect(poolText).toContain('65%');
    qp.unmount();

    // en-US mode renders English today label with zero CJK
    clearQuotaSwrCache();
    prefsStore.setLang('en-US');
    const qpEn = render(QuotaPopover, { open: true, onClose: () => {} });
    await waitFor(() => {
      expect(screen.getByTestId('quota-channel-today-agy').textContent?.trim()).toBe('Today 832K tok');
    });
    expect(screen.queryByTestId('quota-channel-badge-agy')).toBeNull();
    qpEn.unmount();
  });

  it('ANOM-7: leaves top-right empty when bucketGroups exist and todayTok is 0, while preserving cumulative token badge when no buckets exist', async () => {
    acctUsageStore.providers = [
      { id: 1, vendor: 'agy', label: 'Antigravity', active: true, hasSecret: false, authKind: 'cli' },
      { id: 2, vendor: 'claude', label: 'Claude', active: true, hasSecret: true, authKind: 'api_key' },
    ];
    catalogStore.harnessDiag = {
      agy: normalizeHarnessDiagItem({
        vendor: 'agy',
        cli: 'agy',
        path: '/usr/local/bin/agy',
        status: 'ok',
        logged_in: true,
        installed: true,
        version: '1.6.0',
      }),
    };

    const yesterdayMs = Date.now() - 36 * 3600_000;
    mockRpcTransport(async (req) => {
      const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as {
        params?: { vendor?: string };
      };
      if (req.method === 'acct.quota.get' || req.method === 'acct.quota.probe') {
        if (parsed.params?.vendor === 'agy') {
          return {
            ok: true,
            result: {
              vendor: 'agy',
              valid: true,
              stale: false,
              data_source: 'exact',
              buckets: [
                { group: 'Gemini Models', window: '7d', remaining_ratio: 0.9 },
                { group: 'Gemini Models', window: '5h', remaining_ratio: 0.8 },
              ],
            },
          };
        }
        return { ok: true, result: { vendor: 'claude', valid: false, buckets: [] } };
      }
      if (req.method === 'acct.usage.query') {
        return {
          ok: true,
          result: {
            turns: [{ vendor: 'claude', input_tokens: 40_000, output_tokens: 5_000, created_ms: yesterdayMs }],
          },
        };
      }
      return { ok: true, result: {} };
    });

    const qp = render(QuotaPopover, { open: true, onClose: () => {} });
    await waitFor(() => {
      expect(screen.getByTestId('quota-buckets-agy')).toBeTruthy();
      expect(screen.getByTestId('quota-channel-badge-claude').textContent?.trim()).toBe('累计 45K tok');
    });
    // agy has bucketGroups and todayTok === 0 -> top-right completely empty
    expect(screen.queryByTestId('quota-channel-badge-agy')).toBeNull();
    expect(screen.queryByTestId('quota-channel-today-agy')).toBeNull();
    const agyTop = screen.getByTestId('quota-channel-agy').querySelector('.bf-qp-top');
    expect(agyTop?.querySelector('.bf-qp-right-meta')).toBeNull();
    // claude has no bucketGroups -> keeps cumulative token badge without duplicating today label
    expect(screen.queryByTestId('quota-channel-today-claude')).toBeNull();
    qp.unmount();
  });

  it('ANOM-8: sidebar more-button uses solid flex right-slot avoidance instead of translucent absolute overlay', async () => {
    const css = `${await readUiFile('src/shells/wide/sidebar/bot_sidebar.css')}\n${await readUiFile('src/shells/wide/sidebar/bot_sidebar_items.css')}`;

    // Must NOT revert to translucent absolute overlay covering ephemeral tag / unread dot
    expect(css).not.toContain('opacity: 0.92;');
    expect(css).not.toContain('box-shadow: -6px 0 8px var(--color-surface-hover);');

    const treeEditBlockIdx = css.indexOf('.bf-tree-lead-wrap .bf-edit-bot');
    expect(treeEditBlockIdx).toBeGreaterThan(-1);
    const treeEditSection = css.slice(treeEditBlockIdx, treeEditBlockIdx + 1200);
    expect(treeEditSection).toContain('position: static;');
    expect(treeEditSection).not.toContain('position: absolute;');
    expect(treeEditSection).toContain('opacity: 1;');
    expect(treeEditSection).toContain('background: var(--color-surface-hover);');
    expect(treeEditSection).toContain('background: var(--color-surface-active);');

    // Keep sidebar vibrancy/solid background token untouched
    expect(css).toContain('background: var(--color-bg-sidebar);');
  });

  it('ANOM-8: renders ephemeral tag, unread dot and more button in non-overlapping sibling slots and triggers menu without selecting row', async () => {
    const proj = makeProject();
    const lead = makeBot({ id: 10, bot_uid: 'uid-lead', name: '总监', role: '主控', is_manager: true, dm_conv_id: 100 });
    const dev = makeBot({ id: 20, bot_uid: 'uid-dev', name: '前端与壳层', role: '开发', is_manager: false, dm_conv_id: 200 });
    const worker = makeBot({
      id: 31,
      bot_uid: 'uid-w31',
      name: '前端与壳层-2',
      role: '开发',
      is_manager: false,
      parent_bot_id: 20,
      parent_bot_uid: 'uid-dev',
      ephemeral: true,
      retired_ms: 0,
      dm_conv_id: 310,
    });

    workspaceStore.projects = [proj];
    workspaceStore.bots = [lead, dev, worker];
    chatStore.conversations = [
      { id: 100, projId: 1, title: '总监', isGroup: false, kind: 'dm_human', memberBotIds: [10], pinned: false, dissolved: false, unreadCount: 0 },
      { id: 310, projId: 1, title: '前端与壳层-2', isGroup: false, kind: 'dm_human', memberBotIds: [31], pinned: false, dissolved: false, unreadCount: 3 },
    ];
    sidebarTreeStore.projExpandOverrides = { 1: true };
    sidebarTreeStore.leadExpandOverrides = { 10: true };
    sidebarTreeStore.initialExpandSeeded = true;

    let selectedId: number | null = null;
    let menuBotId: number | null = null;

    const baseProps = {
      activeProjId: 1,
      searchQuery: '',
      onSelectBot: (_projId: number, bot: BotItem) => { selectedId = bot.id; },
      onSelectConv: () => {},
      onOpenProjectMenu: () => {},
      onOpenProjectQuickAdd: () => {},
      onOpenBotMenu: (_ev: MouseEvent, _projId: number, bot: BotItem) => { menuBotId = bot.id; },
      onOpenGroupConvMenu: () => {},
    };
    const tree = render(SidebarProjectTree, { ...baseProps, activeConvId: 310 });

    const rowBtn = screen.getByTestId('sidebar-bot-31');
    const wrap = rowBtn.closest('.bf-tree-sub-wrap');
    const tag = screen.getByTestId('sidebar-bot-ephemeral-tag-31');
    const moreBtn = screen.getByTestId('sidebar-bot-more-31');

    // BF-646: active conversation immediately hides sidebar unread dot
    expect(wrap?.classList.contains('is-active')).toBe(true);
    expect(rowBtn.contains(tag)).toBe(true);
    expect(rowBtn.querySelector('.bf-unread-dot')).toBeNull();
    // More button sits as a direct sibling slot inside wrap, outside rowBtn
    expect(moreBtn.parentElement).toBe(wrap);
    expect(rowBtn.contains(moreBtn)).toBe(false);
    expect(moreBtn.contains(tag)).toBe(false);

    // When viewing another conversation (activeConvId: 100), unread dot renders inside rowBtn while moreBtn stays outside
    await tree.rerender({ ...baseProps, activeConvId: 100 });
    const inactiveDot = screen.getByTestId('sidebar-bot-31').querySelector('.bf-unread-dot');
    expect(inactiveDot).not.toBeNull();
    expect(screen.getByTestId('sidebar-bot-31').contains(inactiveDot)).toBe(true);
    expect(screen.getByTestId('sidebar-bot-more-31').contains(inactiveDot)).toBe(false);

    await fireEvent.click(moreBtn);
    expect(menuBotId).toBe(31);
    expect(selectedId).toBeNull();
    tree.unmount();
  });
});

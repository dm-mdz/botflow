import { cleanup, render, screen } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { chatStore, type ChatMessage, type ConversationItem } from '../bindings/chat.svelte';
import { filterConversationsForBot } from '../bindings/chat_history';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore, type BotItem } from '../bindings/workspace.svelte';
import { normalizeBot, normalizeProject } from '../bindings/workspace_normalizers';
import ChatConvSwitcher from '../components/chat/ChatConvSwitcher.svelte';
import { buildSwitcherConvRows, listBotConvs, listSwitcherConvs } from '../components/chat/bot_perspective';
import { resetTestHarness } from './test_harness';

function makeBot(id: number, projId: number, name: string, dmConvId: number): BotItem {
  return normalizeBot({
    id,
    proj_id: projId,
    name,
    role: name,
    vendor: 'claude',
    model: 'claude-sonnet-4-6',
    perm_mode: 'default',
    is_manager: id === 101,
    dm_conv_id: dmConvId,
  });
}

function makeConv(partial: Partial<ConversationItem> & { id: number; title: string }): ConversationItem {
  return {
    projId: 1,
    kind: 'dm_human',
    isGroup: false,
    dissolved: false,
    lastSeq: 0,
    lastMsgMs: 0,
    memberBotIds: [101],
    ...partial,
  };
}

function makeMsg(convId: number, id: number, content: string, ts = 1_700_000_100_000): ChatMessage {
  return {
    id,
    convId,
    convSeq: id,
    senderRole: 'user',
    senderName: '我',
    content,
    status: 'SENT',
    queueState: 'SENT',
    msgStatus: 'done',
    createdAtMs: ts,
    finishedAtMs: ts + 10,
  };
}

describe('BF-1027 (P1): ChatConvSwitcher & filterConversationsForBot duplicate empty DM dedupe', () => {
  beforeEach(() => {
    resetTestHarness();
    chatStore.resetForHostSwitch();
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
  });

  it('1) filterConversationsForBot never leaks same-named bots from other projects via title fallback', () => {
    const convs: ConversationItem[] = [
      makeConv({ id: 1001, projId: 1, title: '一级项目管理', memberBotIds: [101] }),
      makeConv({ id: 2001, projId: 2, title: '一级项目管理', memberBotIds: [201] }),
      makeConv({ id: 3001, projId: 3, title: '一级项目管理', memberBotIds: [301] }),
      makeConv({ id: 4001, projId: 4, title: '一级项目管理', memberBotIds: [401] }),
      makeConv({ id: 5001, projId: 5, title: '一级项目管理', memberBotIds: [501] }),
      makeConv({ id: 6001, projId: 6, title: '一级项目管理', memberBotIds: [601] }),
      makeConv({ id: 7001, projId: 1, title: '一级项目管理', kind: 'dm_bot', memberBotIds: [201, 301] }),
      makeConv({ id: 1099, projId: 1, title: '一级项目管理', memberBotIds: [] }),
      makeConv({ id: 2099, projId: 2, title: '一级项目管理', memberBotIds: [] }),
    ];

    const filtered = filterConversationsForBot(convs, 101, true, { dmConvId: 1001, botName: '一级项目管理' });
    expect(filtered.map((c) => c.id)).toEqual([1001, 1099, 2099]);

    // listBotConvs additionally blocks cross-project legacy memberless title fallback rows
    const proj = normalizeProject({ id: 1, name: 'P1', work_dir: '/tmp/bf1027', manager_bot_id: 101 });
    const anchor = makeBot(101, 1, '一级项目管理', 1001);
    workspaceStore.projects = [proj];
    workspaceStore.bots = [anchor];
    chatStore.conversations = convs;

    expect(listBotConvs(1, 101).map((c) => c.id)).toEqual([1099, 1001]);
    expect(listSwitcherConvs(1, 101).map((c) => c.id)).toEqual([1001]);
  });

  it('2) collapses 6 duplicate empty "我与一级项目管理 / 暂无消息" DM rows into 1 canonical row (preferring anchorBot.dmConvId or selectedConvId)', () => {
    const anchor = makeBot(101, 1, '一级项目管理', 1003);
    const sixEmptyDms: ConversationItem[] = [
      makeConv({ id: 1001, title: '一级项目管理', lastMsgMs: 1_700_000_001_000 }),
      makeConv({ id: 1002, title: '一级项目管理', lastMsgMs: 1_700_000_002_000 }),
      makeConv({ id: 1003, title: '一级项目管理', lastMsgMs: 1_700_000_000_500 }),
      makeConv({ id: 1004, title: '一级项目管理', lastMsgMs: 1_700_000_004_000 }),
      makeConv({ id: 1005, title: '一级项目管理', lastMsgMs: 1_700_000_005_000 }),
      makeConv({ id: 1006, title: '一级项目管理', lastMsgMs: 1_700_000_006_000 }),
    ];

    // Prefer anchorBot.dmConvId (1003) when no selectedConvId is among them
    const rowsByAnchor = buildSwitcherConvRows(sixEmptyDms, anchor);
    expect(rowsByAnchor).toHaveLength(1);
    expect(rowsByAnchor[0]?.conv.id).toBe(1003);
    expect(rowsByAnchor[0]?.displayName).toBe('我与一级项目管理');
    expect(rowsByAnchor[0]?.previewText).toBe('暂无消息');

    // Prefer selectedConvId (1005) over anchorBot.dmConvId (1003)
    const rowsBySelected = buildSwitcherConvRows(sixEmptyDms, anchor, 1005);
    expect(rowsBySelected).toHaveLength(1);
    expect(rowsBySelected[0]?.conv.id).toBe(1005);

    // Fallback to newest sortTs / highest id when neither selectedConvId nor dmConvId matches
    const anchorNoDm = makeBot(101, 1, '一级项目管理', 9999);
    const rowsByNewest = buildSwitcherConvRows(sixEmptyDms, anchorNoDm);
    expect(rowsByNewest).toHaveLength(1);
    expect(rowsByNewest[0]?.conv.id).toBe(1006);

    // Render ChatConvSwitcher directly with 6 duplicate empty DM rows -> strictly 1 menu item
    const view = render(ChatConvSwitcher, {
      open: true,
      active: true,
      selectedConvId: 1003,
      anchorBot: anchor,
      recentConvs: sixEmptyDms,
      onToggle: () => {},
      onSelectConv: () => {},
      onCreateDirect: () => {},
      onCreateGroup: () => {},
    });
    const menu = screen.getByTestId('chat-conv-switcher-menu');
    const dmRows = menu.querySelectorAll('.bf-drop-row');
    expect(dmRows).toHaveLength(1);
    expect(screen.getByTestId('chat-conv-item-1003')).toBeTruthy();
    view.unmount();
  });

  it('3) 1 non-empty canonical DM + 5 stray empty duplicates collapses to 1 non-empty row unless an empty row is selectedConvId', () => {
    const anchor = makeBot(101, 1, '一级项目管理', 1001);
    const convs: ConversationItem[] = [
      makeConv({ id: 1001, title: '一级项目管理', lastSeq: 3, lastMsgMs: 1_700_000_200_000 }),
      makeConv({ id: 1002, title: '一级项目管理', lastSeq: 0, lastMsgMs: 1_700_000_300_000 }),
      makeConv({ id: 1003, title: '一级项目管理', lastSeq: 0, lastMsgMs: 1_700_000_301_000 }),
      makeConv({ id: 1004, title: '一级项目管理', lastSeq: 0, lastMsgMs: 1_700_000_302_000 }),
      makeConv({ id: 1005, title: '一级项目管理', lastSeq: 0, lastMsgMs: 1_700_000_303_000 }),
      makeConv({ id: 1006, title: '一级项目管理', lastSeq: 0, lastMsgMs: 1_700_000_304_000 }),
    ];
    chatStore.messagesByConv = { 1001: [makeMsg(1001, 1, '开工推进')] };

    // Stray empty duplicates suppressed when canonical non-empty exists
    const collapsed = buildSwitcherConvRows(convs, anchor, 1001);
    expect(collapsed.map((r) => r.conv.id)).toEqual([1001]);

    // Explicitly selected empty conv (1004) is NEVER hidden alongside the non-empty row
    const withSelectedEmpty = buildSwitcherConvRows(convs, anchor, 1004);
    expect(withSelectedEmpty.map((r) => r.conv.id)).toEqual([1004, 1001]);

    // Two non-empty dm_human convs are BOTH preserved (never drop real message history)
    const convsTwoReal = [
      ...convs,
      makeConv({ id: 1007, title: '一级项目管理', lastSeq: 1, lastMsgMs: 1_700_000_250_000 }),
    ];
    const keptBothReal = buildSwitcherConvRows(convsTwoReal, anchor, 1001);
    expect(keptBothReal.map((r) => r.conv.id)).toEqual([1007, 1001]);
  });

  it('4) collapses duplicate empty same-peer dm_bot rows while 100% preserving distinct dm_bot peers and group chats', () => {
    const anchor = makeBot(101, 1, '一级项目管理', 1001);
    const peerA = makeBot(202, 1, '前端架构师', 2001);
    const peerB = makeBot(303, 1, '独立质检', 3001);
    workspaceStore.bots = [anchor, peerA, peerB];
    routerStore.convId = 1001;

    const convs: ConversationItem[] = [
      makeConv({ id: 1001, title: '一级项目管理', lastSeq: 2, lastMsgMs: 1_700_000_500_000 }),
      makeConv({ id: 1002, title: '一级项目管理', lastSeq: 0, lastMsgMs: 1_700_000_510_000 }),
      // Duplicate empty dm_bot for same pair [101, 202]
      makeConv({ id: 2101, kind: 'dm_bot', title: '一级项目管理 ↔ 前端架构师', memberBotIds: [101, 202], lastSeq: 0, lastMsgMs: 1_700_000_400_000 }),
      makeConv({ id: 2102, kind: 'dm_bot', title: '前端架构师 ↔ 一级项目管理', memberBotIds: [202, 101], lastSeq: 0, lastMsgMs: 1_700_000_450_000 }),
      // Distinct peer dm_bot [101, 303] (empty)
      makeConv({ id: 3101, kind: 'dm_bot', title: '一级项目管理 ↔ 独立质检', memberBotIds: [101, 303], lastSeq: 0, lastMsgMs: 1_700_000_350_000 }),
      // Two group chats (both empty -> must BOTH be preserved)
      makeConv({ id: 4101, kind: 'group', isGroup: true, title: '第4车联调群', memberBotIds: [101, 202, 303], lastSeq: 0, lastMsgMs: 1_700_000_300_000 }),
      makeConv({ id: 4102, kind: 'group', isGroup: true, title: '版本封箱群', memberBotIds: [101, 202, 303], lastSeq: 0, lastMsgMs: 1_700_000_250_000 }),
    ];

    const rows = buildSwitcherConvRows(convs, anchor, 1001);
    expect(rows.map((r) => r.conv.id)).toEqual([1001, 2102, 3101, 4101, 4102]);

    // When 2101 is explicitly selectedConvId, prefer 2101 over newer empty 2102
    const rowsSelectOlderPeer = buildSwitcherConvRows(convs, anchor, 2101);
    expect(rowsSelectOlderPeer.map((r) => r.conv.id)).toEqual([1001, 2101, 3101, 4101, 4102]);
  });
});

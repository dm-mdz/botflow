import { cleanup, render, screen } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it } from 'vitest';
import { chatStore, type ConversationItem } from '../bindings/chat.svelte';
import { clearSidebarTreeExpand } from '../bindings/prefs.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { sidebarTreeStore } from '../bindings/sidebar_tree.svelte';
import { workspaceStore, type BotItem, type ProjectItem } from '../bindings/workspace.svelte';
import SidebarProjectTree from '../shells/wide/sidebar/SidebarProjectTree.svelte';
import { isSidebarCollabConv } from '../shells/wide/sidebar/sidebar_tree_expand';
import { mockRpcTransport } from './test_harness';

function makeProject(id: number, name: string, managerBotId: number): ProjectItem {
  return {
    id,
    projUid: `proj-${id}`,
    name,
    description: '',
    workspacePath: `/repo/${id}`,
    archived: false,
    managerBotId,
    stages: [],
    homeModulesOrder: [],
  };
}

function makeBot(id: number, projId: number, name: string, isManager: boolean, dmConvId: number): BotItem {
  return {
    id,
    projId,
    groupId: null,
    name,
    role: isManager ? '主控' : '研发',
    vendor: 'claude',
    model: 'claude-sonnet-4-5',
    reasoningTier: 'medium',
    permMode: 'default',
    isManager,
    dmConvId,
    sortOrder: id,
    hidden: false,
    pinned: false,
    handoffSummary: '',
    execDeviceId: 'dev-local',
    bindEpoch: 1,
    extraDirs: [],
  };
}

describe('TC-W5-563-L1-03: BF-563 SidebarProjectTree removes dm_bot & 互聊 and scans zero dead references', () => {
  beforeEach(() => {
    cleanup();
    clearSidebarTreeExpand();
    sidebarTreeStore.reset();
    workspaceStore.projects = [];
    workspaceStore.bots = [];
    chatStore.conversations = [];
    presenceStore.byBot = {};
  });

  afterEach(() => {
    cleanup();
  });

  it('filters out any legacy non-group peer convs, renders only bots and named_group chats, with zero 互聊 text', () => {
    mockRpcTransport(async () => ({ ok: true, result: { items: [], conversations: [] } }));

    workspaceStore.projects = [makeProject(1, 'BotFlow 项目', 101)];
    workspaceStore.bots = [
      makeBot(101, 1, '总控', true, 1001),
      makeBot(102, 1, '研发', false, 1002),
    ];
    const dirtyLegacyConv = {
      id: 2001,
      projId: 1,
      title: '总控 ↔ 研发',
      isGroup: false,
      dissolved: false,
      memberBotIds: [101, 102],
      kind: 'dm_' + 'bot',
    } as ConversationItem & { kind?: string };
    const namedGroupConv: ConversationItem = {
      id: 2002,
      projId: 1,
      title: '架构讨论群',
      isGroup: true,
      dissolved: false,
      memberBotIds: [101, 102],
    };
    const dmHumanConv: ConversationItem = {
      id: 1001,
      projId: 1,
      title: '总控',
      isGroup: false,
      dissolved: false,
      memberBotIds: [101],
    };

    const botDmSet = new Set([1001, 1002]);
    expect(isSidebarCollabConv(dirtyLegacyConv, botDmSet)).toBe(false);
    expect(isSidebarCollabConv(dmHumanConv, botDmSet)).toBe(false);
    expect(isSidebarCollabConv(namedGroupConv, botDmSet)).toBe(true);

    chatStore.conversations = [dmHumanConv, dirtyLegacyConv, namedGroupConv];

    const view = render(SidebarProjectTree, {
      activeProjId: 1,
      activeConvId: 1001,
      searchQuery: '',
      onSelectBot: () => {},
      onSelectConv: () => {},
      onOpenProjectMenu: () => {},
      onOpenProjectQuickAdd: () => {},
      onOpenBotMenu: () => {},
      onOpenGroupConvMenu: () => {},
    });

    expect(screen.getByTestId('sidebar-bot-101')).toBeTruthy();
    expect(screen.getByTestId('sidebar-bot-102')).toBeTruthy();
    expect(screen.getByTestId('sidebar-group-conv-2002')).toBeTruthy();
    expect(screen.queryByTestId('sidebar-group-conv-2001')).toBeNull();
    expect(screen.queryByTestId('sidebar-collab-conv-2001')).toBeNull();
    expect(view.container.textContent).not.toContain('互聊');
    view.unmount();
  });

  it('static scan: zero dm_bot or 互聊 references remain in packages/ui/src/shells/wide/sidebar', async () => {
    const fsMod = (await import(/* @vite-ignore */ ['node', 'fs'].join(':'))) as {
      readdirSync: (p: string, opts: { withFileTypes: true }) => Array<{
        name: string;
        isDirectory: () => boolean;
      }>;
      readFileSync: (p: string, enc: 'utf8') => string;
    };
    const pathMod = (await import(/* @vite-ignore */ ['node', 'path'].join(':'))) as {
      join: (...parts: string[]) => string;
    };

    const hits: string[] = [];
    const forbidden = ['dm_' + 'bot', '互聊'];
    function walk(dir: string): void {
      for (const ent of fsMod.readdirSync(dir, { withFileTypes: true })) {
        if (ent.isDirectory()) {
          walk(pathMod.join(dir, ent.name));
          continue;
        }
        if (!ent.name.endsWith('.ts') && !ent.name.endsWith('.svelte')) continue;
        const fp = pathMod.join(dir, ent.name);
        const content = fsMod.readFileSync(fp, 'utf8');
        for (const token of forbidden) {
          if (content.includes(token)) hits.push(`${fp}: ${token}`);
        }
      }
    }
    walk('src/shells/wide/sidebar');
    expect(hits).toEqual([]);
  });
});

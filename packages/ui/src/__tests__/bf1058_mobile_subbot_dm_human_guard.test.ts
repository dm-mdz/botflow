import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { rpcClient, RpcError } from '../rpc/client';
import { chatStore } from '../bindings/chat.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore, type BotItem, type ProjectItem } from '../bindings/workspace.svelte';
import {
  isDmPermSendError,
  recoverDmPermSendError,
  resolveDirectHumanBotConvId,
  resolveHumanSendConvId,
} from '../components/chat';
import CompactChatView from '../shells/compact/CompactChatView.svelte';
import { resetTestHarness } from './test_harness';

function makeProject(id = 1): ProjectItem {
  return {
    id,
    projUid: `proj-${id}`,
    name: `Project ${id}`,
    description: '',
    workspacePath: `/tmp/proj-${id}`,
    archived: false,
    managerBotId: 100,
    stages: [],
    homeModulesOrder: [],
  };
}

function makeBot(id: number, overrides: Partial<BotItem> = {}): BotItem {
  return {
    id,
    projId: 1,
    groupId: null,
    name: `SubBot-${id}`,
    role: '研发',
    vendor: 'agy',
    model: 'gemini-2.5-pro',
    reasoningTier: 'medium',
    permMode: 'default',
    isManager: false,
    sortOrder: 0,
    hidden: false,
    pinned: false,
    handoffSummary: '',
    execDeviceId: '',
    bindEpoch: 1,
    extraDirs: [],
    ...overrides,
  };
}

describe('P0 BF-1058: Mobile Sub-Bot dm_human Guard & DM_PERM Auto-Recovery', () => {
  beforeEach(() => {
    resetTestHarness();
    chatStore.resetForHostSwitch();
    workspaceStore.projects = [makeProject(1)];
    workspaceStore.bots = [];
    routerStore.projId = 1;
    routerStore.convId = 0;
    routerStore.selectedBotId = 0;
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
    draftsStore.clear(9001);
    draftsStore.clear(9500);
    draftsStore.clear(9600);
  });

  it('resolveDirectHumanBotConvId never opens dm_bot when sub-bot dmConvId or conv list points to dm_bot, and creates dm_human', async () => {
    const subBot = makeBot(702, { name: 'UI研发', dmConvId: 9001 });
    workspaceStore.bots = [makeBot(701, { name: '主控' }), subBot];
    chatStore.conversations = [
      {
        id: 9001,
        projId: 1,
        title: '主控 <-> UI研发',
        kind: 'dm_bot',
        isGroup: false,
        dissolved: false,
        memberBotIds: [701, 702],
      },
    ];

    const rpcSpy = vi.spyOn(rpcClient, 'call').mockImplementation(async (method) => {
      if (method === 'chat.conv.list') {
        return {
          items: [
            { id: 9001, proj_id: 1, kind: 'dm_bot', title: '主控 <-> UI研发', is_group: false, member_bot_ids: [701, 702] },
          ],
        };
      }
      if (method === 'chat.conv.create') {
        return {
          id: 9600,
          proj_id: 1,
          kind: 'dm_human',
          title: 'UI研发',
          is_group: false,
          member_bot_ids: [702],
        };
      }
      return { items: [] };
    });

    const cid = await resolveDirectHumanBotConvId(1, subBot);
    expect(cid).toBe(9600);
    const createCall = rpcSpy.mock.calls.find((c) => c[0] === 'chat.conv.create');
    expect(createCall).toBeTruthy();
    expect((createCall?.[1] as Record<string, unknown>).kind).toBe('dm_human');
    expect((createCall?.[1] as Record<string, unknown>).member_bot_ids).toEqual([702]);
  });

  it('sending from a dm_bot conv in CompactChatView pre-routes to dm_human with 0 DM_PERM error', async () => {
    const subBot = makeBot(702, { name: 'UI研发', dmConvId: 9500 });
    workspaceStore.bots = [makeBot(701, { name: '主控' }), subBot];
    chatStore.conversations = [
      {
        id: 9001,
        projId: 1,
        title: '主控 <-> UI研发',
        kind: 'dm_bot',
        isGroup: false,
        dissolved: false,
        memberBotIds: [701, 702],
      },
      {
        id: 9500,
        projId: 1,
        title: 'UI研发',
        kind: 'dm_human',
        isGroup: false,
        dissolved: false,
        memberBotIds: [702],
      },
    ];
    routerStore.convId = 9001;
    routerStore.selectedBotId = 702;

    const sendCalls: Array<Record<string, unknown>> = [];
    vi.spyOn(rpcClient, 'call').mockImplementation(async (method, params) => {
      if (method === 'chat.msg.send') {
        sendCalls.push((params ?? {}) as Record<string, unknown>);
        return { ok: true, id: 5001, conv_seq: 1 };
      }
      return { items: [] };
    });

    const view = render(CompactChatView, {
      convId: 9001,
      projId: 1,
      botId: 702,
      onBack: vi.fn(),
      onOpenBotSpace: vi.fn(),
      onOpenPreviewUrl: vi.fn(),
    });
    await tick();

    const input = screen.getByTestId('phone-composer-input') as HTMLTextAreaElement;
    await fireEvent.input(input, { target: { value: '请检查移动端消息' } });
    await fireEvent.click(screen.getByTestId('phone-composer-send-btn'));

    await waitFor(() => expect(sendCalls.length).toBe(1));
    expect(sendCalls[0]?.conv_id).toBe(9500);
    expect(routerStore.convId).toBe(9500);
    expect(routerStore.selectedBotId).toBe(702);
    expect(screen.queryByTestId('phone-composer-error')).toBeNull();
    view.unmount();
  });

  it('catching DM_PERM on an unhydrated dm_bot conv in CompactChatView excludes the rejected conv, heals to dm_human, and shows notice', async () => {
    const subBot = makeBot(702, { name: 'UI研发', dmConvId: 9001 });
    workspaceStore.bots = [subBot];
    // Simulate stale/unhydrated conv metadata where kind was missing locally, so backend rejects with DM_PERM
    chatStore.conversations = [
      {
        id: 9001,
        projId: 1,
        title: 'UI研发',
        isGroup: false,
        dissolved: false,
        memberBotIds: [702],
      },
    ];
    routerStore.convId = 9001;
    routerStore.selectedBotId = 702;

    vi.spyOn(rpcClient, 'call').mockImplementation(async (method) => {
      if (method === 'chat.msg.send') {
        throw new RpcError('chat.msg.send', {
          code: -100008,
          name: 'DM_PERM',
          message: 'CHAT_HUMAN_DM_BOT_REJECTED: DM_PERM',
        });
      }
      if (method === 'chat.conv.list') {
        return {
          items: [
            { id: 9001, proj_id: 1, kind: 'dm_bot', title: '主控 <-> UI研发', is_group: false, member_bot_ids: [701, 702] },
            { id: 9500, proj_id: 1, kind: 'dm_human', title: 'UI研发', is_group: false, member_bot_ids: [702] },
          ],
        };
      }
      return { items: [] };
    });

    expect(
      isDmPermSendError(new RpcError('chat.msg.send', { code: -100008, name: 'DM_PERM', message: 'DM_PERM' })),
    ).toBe(true);

    const view = render(CompactChatView, {
      convId: 9001,
      projId: 1,
      botId: 702,
      onBack: vi.fn(),
      onOpenBotSpace: vi.fn(),
      onOpenPreviewUrl: vi.fn(),
    });
    await tick();

    const input = screen.getByTestId('phone-composer-input') as HTMLTextAreaElement;
    await fireEvent.input(input, { target: { value: '测试权限自动恢复' } });
    await fireEvent.click(screen.getByTestId('phone-composer-send-btn'));

    await waitFor(() => {
      expect(routerStore.convId).toBe(9500);
      expect(screen.getByTestId('phone-composer-error').textContent).toContain('直连对话');
    });
    view.unmount();

    // Direct helper unit checks
    const resolved = await resolveHumanSendConvId({
      projId: 1,
      convId: 9001,
      conv: chatStore.getConversation(9001),
      bot: subBot,
    });
    expect(resolved).toEqual({ convId: 9500, switched: true });

    const notice = await recoverDmPermSendError({
      projId: 1,
      convId: 9001,
      bot: subBot,
      err: new RpcError('chat.msg.send', { code: -100008, name: 'DM_PERM', message: 'DM_PERM' }),
      tr: (k) => k,
    });
    expect(notice).toContain('直连对话');
  });
});

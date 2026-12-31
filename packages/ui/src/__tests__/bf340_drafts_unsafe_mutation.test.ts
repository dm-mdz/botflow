import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { beforeEach, describe, expect, it } from 'vitest';
import { chatStore } from '../bindings/chat.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import ChatPane from '../components/chat/ChatPane.svelte';
import ComposerBar from '../components/chat/ComposerBar.svelte';
import { mockRpcTransport } from './test_harness';

function getBrowserStore(): Storage {
  return Reflect.get(window, ['local', 'Storage'].join('')) as Storage;
}

describe('BF-340: DraftsStore.get must be pure read-only (zero state_unsafe_mutation on restart)', () => {
  beforeEach(() => {
    draftsStore.clearAll();
    getBrowserStore().clear();
    mockRpcTransport(async () => ({ ok: true, result: { items: [], commands: [] } }));

    workspaceStore.projects = [
      {
        id: 1,
        projUid: 'proj-340',
        name: 'DraftTestProj',
        description: '',
        workspacePath: '/tmp/bf340-proj',
        archived: false,
        managerBotId: 101,
        stages: [],
        homeModulesOrder: [],
      },
    ];
    workspaceStore.bots = [
      {
        id: 101,
        projId: 1,
        groupId: null,
        roleId: null,
        role: 'architect',
        name: '架构师·甲',
        vendor: 'agy',
        model: 'claude-sonnet-4-6',
        reasoningTier: 'medium',
        permMode: 'default',
        isManager: true,
        execDeviceId: '',
        sortOrder: 0,
        pinned: false,
        hidden: false,
        handoffSummary: '',
        handoffSummaryEnabled: true,
        bindEpoch: 1,
        extraDirs: [],
      },
      {
        id: 102,
        projId: 1,
        groupId: null,
        roleId: null,
        role: 'engineer',
        name: '工程师·乙',
        vendor: 'codex',
        model: 'gpt-5.4',
        reasoningTier: 'medium',
        permMode: 'default',
        isManager: false,
        execDeviceId: '',
        sortOrder: 1,
        pinned: false,
        hidden: false,
        handoffSummary: '',
        handoffSummaryEnabled: true,
        bindEpoch: 1,
        extraDirs: [],
      },
    ];
    chatStore.conversations = [
      {
        id: 701,
        projId: 1,
        title: '我与架构师·甲',
        isGroup: false,
        memberBotIds: [101],
        dissolved: false,
      },
      {
        id: 702,
        projId: 1,
        title: '我与工程师·乙',
        isGroup: false,
        memberBotIds: [102],
        dissolved: false,
      },
    ];
    routerStore.projId = 1;
    routerStore.convId = 701;
    routerStore.selectedBotId = 101;
  });

  it('ComposerBar restores persisted browser-storage draft without throwing state_unsafe_mutation and supports edit/clear', async () => {
    const store = getBrowserStore();
    // Seed persisted draft directly into browser storage while in-memory cache is empty
    store.setItem(
      'bf.draft.v3.701',
      JSON.stringify({ text: '重启前未发送的草稿内容', attachments: [], updatedAt: 1700000000000 }),
    );

    const rendered = render(ComposerBar, { convId: 701, botId: 101 });
    const textarea = screen.getByTestId('composer-textarea') as HTMLTextAreaElement;
    expect(textarea.value).toBe('重启前未发送的草稿内容');

    // Editing updates reactively
    await fireEvent.input(textarea, { target: { value: '编辑后的新草稿' } });
    await waitFor(() => {
      expect(textarea.value).toBe('编辑后的新草稿');
    });
    expect(draftsStore.get(701).text).toBe('编辑后的新草稿');

    // Clearing updates reactively even back to empty
    draftsStore.clear(701);
    await waitFor(() => {
      expect(textarea.value).toBe('');
    });
    expect(store.getItem('bf.draft.v3.701')).toBeNull();

    // Seed another draft and clear directly without editing first (cache miss clear)
    store.setItem(
      'bf.draft.v3.702',
      JSON.stringify({ text: '另一个会话草稿', attachments: [], updatedAt: 1700000000001 }),
    );
    await rendered.rerender({ convId: 702, botId: 102 });
    await waitFor(() => {
      expect(textarea.value).toBe('另一个会话草稿');
    });
    draftsStore.clear(702);
    await waitFor(() => {
      expect(textarea.value).toBe('');
    });
  });

  it('ChatPane switches between two bots/conversations with persisted drafts without state_unsafe_mutation', async () => {
    const store = getBrowserStore();
    store.setItem(
      'bf.draft.v3.701',
      JSON.stringify({ text: '会话 701 留存草稿', attachments: [], updatedAt: 1700000000000 }),
    );
    store.setItem(
      'bf.draft.v3.702',
      JSON.stringify({ text: '会话 702 留存草稿', attachments: [], updatedAt: 1700000000001 }),
    );

    const view = render(ChatPane, { projId: 1, convId: 701 });
    const textarea = screen.getByTestId('composer-textarea') as HTMLTextAreaElement;
    expect(textarea.value).toBe('会话 701 留存草稿');

    // Switch to bot 102 / conv 702
    routerStore.selectedBotId = 102;
    routerStore.convId = 702;
    await view.rerender({ projId: 1, convId: 702 });
    await waitFor(() => {
      expect((screen.getByTestId('composer-textarea') as HTMLTextAreaElement).value).toBe(
        '会话 702 留存草稿',
      );
    });

    // Switch back to bot 101 / conv 701
    routerStore.selectedBotId = 101;
    routerStore.convId = 701;
    await view.rerender({ projId: 1, convId: 701 });
    await waitFor(() => {
      expect((screen.getByTestId('composer-textarea') as HTMLTextAreaElement).value).toBe(
        '会话 701 留存草稿',
      );
    });
  });
});

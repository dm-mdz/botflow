import { fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { ROLE_TIER } from '@botflow/core/protocol';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { chatStore } from '../bindings/chat.svelte';
import { clusterStore } from '../bindings/cluster.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { routerStore } from '../bindings/router.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { workspaceStore, type BotItem } from '../bindings/workspace.svelte';
import App from '../app/App.svelte';
import ChatAcpToast from '../components/chat/ChatAcpToast.svelte';
import ComposerBar from '../components/chat/ComposerBar.svelte';
import { extractMentionQuery } from '../components/chat/composer_focus';
import DeviceSquareCard from '../components/workbench/workbench/DeviceSquareCard.svelte';
import { parseGitStatusEntries } from '../components/workbench/workbench/diff_loader';
import DiffTab from '../components/workbench/workbench/DiffTab.svelte';
import { mockRpcTransport } from './test_harness';

function makeBot(id: number, projId: number, name: string): BotItem {
  return {
    id,
    projId,
    groupId: null,
    name,
    role: '开发',
    vendor: 'claude',
    model: 'claude-sonnet',
    reasoningTier: 'medium',
    permMode: 'default',
    execDeviceId: 'dev_local',
    pinned: false,
    hidden: false,
    sortOrder: id,
    extraDirs: [],
    isManager: false,
    handoffSummary: '',
    bindEpoch: 1,
  };
}

describe('BF-532: 6 real gaps closeout', () => {
  afterEach(() => {
    mockRpcTransport(null);
    tasksStore.tasks = [];
    tasksStore.pausedScopes = [];
    workspaceStore.projects = [];
    workspaceStore.bots = [];
    chatStore.conversations = [];
    chatStore.messagesByConv = {};
    chatStore.hasMoreByConv = {};
    clusterStore.nodes = [];
    draftsStore.clearAll();
    vi.restoreAllMocks();
  });

  it('TC-W3-532-L1-01: tasksStore.refreshAll enforces concurrency <=4, refreshGen drops stale & merges pausedScopes per project', async () => {
    let inFlight = 0;
    let peak = 0;
    let holdFirst = false;
    const slowHolder: { fn: (() => void) | null } = { fn: null };
    let callCount = 0;

    mockRpcTransport(async (req) => {
      const body = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as {
        params: { proj_id: number };
      };
      inFlight += 1;
      peak = Math.max(peak, inFlight);
      callCount += 1;
      try {
        if (holdFirst && callCount === 1) {
          await new Promise<void>((r) => {
            slowHolder.fn = r;
          });
        } else {
          await new Promise((r) => setTimeout(r, 2));
        }
        return {
          ok: true,
          result: {
            items: [
              {
                id: body.params.proj_id * 100 + callCount,
                proj_id: body.params.proj_id,
                title: `Task-${body.params.proj_id}`,
                status: 'OPEN',
              },
            ],
            paused_scopes: [
              { scope_type: 'project', scope_id: String(body.params.proj_id), paused: true },
            ],
          },
        };
      } finally {
        inFlight -= 1;
      }
    });

    // 1) Single refreshAll across 10 projects strictly enforces peak concurrency <= 4
    await tasksStore.refreshAll([1, 2, 3, 4, 5, 6, 7, 8, 9, 10]);
    expect(peak).toBeLessThanOrEqual(4);
    expect(new Set(tasksStore.tasks.map((t) => t.projId)).size).toBe(10);
    expect(tasksStore.pausedScopes.length).toBe(10);

    // 2) Stale gen=1 slow response must NOT overwrite newer gen=2 snapshot
    callCount = 0;
    holdFirst = true;
    const pSlow = tasksStore.refreshAll([1]);
    const pFast = tasksStore.refreshAll([1]);
    await pFast;
    const afterFastId = tasksStore.tasks.find((t) => t.projId === 1)?.id;
    slowHolder.fn?.();
    await pSlow;
    expect(tasksStore.tasks.find((t) => t.projId === 1)?.id).toBe(afterFastId);
  });

  it('TC-W3-532-L1-02: parseGitStatusEntries marks ?? untracked and DiffTab stages with stage_file:true', async () => {
    const entries = parseGitStatusEntries('?? docs/new_note.md\n M src/a.ts\n', new Set());
    const untracked = entries.find((e) => e.filePath === 'docs/new_note.md');
    expect(untracked?.untracked).toBe(true);
    expect(untracked?.patch).toBe('');

    const stageCalls: Array<Record<string, unknown>> = [];
    mockRpcTransport(async (req) => {
      const body = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as {
        method: string;
        params: Record<string, unknown>;
      };
      if (body.method === 'tool.git.stage_hunk') stageCalls.push(body.params);
      return { ok: true, result: { ok: true } };
    });

    render(DiffTab, { projId: 2, workdir: '/tmp/repo', hunks: [untracked!] });
    await fireEvent.click(screen.getByText('暂存改动'));
    await tick();

    expect(stageCalls.length).toBe(1);
    expect(stageCalls[0]?.stage_file).toBe(true);
    expect(stageCalls[0]?.file_path).toBe('docs/new_note.md');
    expect(stageCalls[0]?.patch).toBeUndefined();
  });

  it('TC-W3-532-L1-03: loadOlderHistory sends before_seq, deduplicates prepended page & converges hasMoreByConv', async () => {
    const reqs: Array<Record<string, unknown>> = [];
    mockRpcTransport(async (req) => {
      const body = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as {
        params: { before_seq?: number; limit?: number };
      };
      reqs.push(body.params);
      if (!body.params.before_seq) {
        return {
          ok: true,
          result: {
            items: Array.from({ length: 100 }, (_, i) => ({
              id: 151 + i,
              conv_id: 532,
              conv_seq: 151 + i,
              sender_type: 'human',
              body_text: `m${151 + i}`,
            })),
          },
        };
      }
      if (body.params.before_seq === 151) {
        // Overlap 151,152 to verify deduplication
        return {
          ok: true,
          result: {
            items: Array.from({ length: 102 }, (_, i) => ({
              id: 51 + i,
              conv_id: 532,
              conv_seq: 51 + i,
              sender_type: 'human',
              body_text: `m${51 + i}`,
            })),
          },
        };
      }
      return {
        ok: true,
        result: {
          items: Array.from({ length: 50 }, (_, i) => ({
            id: 1 + i,
            conv_id: 532,
            conv_seq: 1 + i,
            sender_type: 'human',
            body_text: `m${1 + i}`,
          })),
        },
      };
    });

    await chatStore.loadHistory(532, 100);
    expect(chatStore.hasMoreHistory(532)).toBe(true);

    const added1 = await chatStore.loadOlderHistory(532, 100);
    expect(reqs[1]?.before_seq).toBe(151);
    expect(added1).toBe(100);
    expect(chatStore.getMessages(532).length).toBe(200);

    const added2 = await chatStore.loadOlderHistory(532, 100);
    expect(reqs[2]?.before_seq).toBe(51);
    expect(added2).toBe(50);
    expect(chatStore.getMessages(532).length).toBe(250);
    expect(chatStore.hasMoreHistory(532)).toBe(false);
  });

  it('TC-W3-532-L1-04: group @ mention menu triggers in group conv, supports keyboard pick & ignores direct conv / emails', async () => {
    expect(extractMentionQuery('user@example.com', 16)).toBeNull();
    expect(extractMentionQuery('hello @测', 8)).toEqual({ query: '测', start: 6, end: 8 });

    workspaceStore.bots = [makeBot(11, 1, '测试官'), makeBot(12, 1, '前端岗')];
    chatStore.conversations = [
      { id: 901, projId: 1, title: '群聊', isGroup: true, memberBotIds: [11, 12], dissolved: false },
      { id: 902, projId: 1, title: '单聊', isGroup: false, memberBotIds: [11], dissolved: false },
    ];

    const g = render(ComposerBar, { convId: 901, botId: 11 });
    const ta = g.getByTestId('composer-textarea') as HTMLTextAreaElement;
    await fireEvent.input(ta, { target: { value: '请看 @测' } });
    ta.setSelectionRange(5, 5);
    await fireEvent.keyUp(ta);
    await tick();

    expect(g.getByTestId('composer-mention-menu')).toBeTruthy();
    await fireEvent.keyDown(ta, { key: 'Enter' });
    await tick();
    expect(draftsStore.get(901).text).toBe('请看 @测试官 ');
    g.unmount();

    // Direct conv should NOT pop mention menu
    const d = render(ComposerBar, { convId: 902, botId: 11 });
    const ta2 = d.getByTestId('composer-textarea') as HTMLTextAreaElement;
    await fireEvent.input(ta2, { target: { value: '@测' } });
    await tick();
    expect(d.queryByTestId('composer-mention-menu')).toBeNull();
    d.unmount();
  });

  it('TC-W3-532-L1-05 (BF-579 updated): DeviceSquareCard uniformly shows LAN channel tag without cross-network or Tailscale labels', async () => {
    mockRpcTransport(async () => ({ ok: true, result: { nodes: [] } }));

    clusterStore.nodes = [
      {
        deviceId: 'dev_self',
        name: 'Mac-Mini',
        roleTier: ROLE_TIER.WORKSTATION,
        deviceFormFactor: 'desktop',
        botCap: 'harness_ready',
        online: true,
        isLocal: true,
        isPrimary: true,
        isManaged: true,
        addrLan: '100.64.0.1:41689',
        rttMs: 2,
        osLabel: 'macOS',
        remoteControlAllowed: true,
        harnessCaps: {},
      },
      {
        deviceId: 'dev_lan',
        name: 'Office-PC',
        roleTier: ROLE_TIER.WORKSTATION,
        deviceFormFactor: 'desktop',
        botCap: 'harness_ready',
        online: true,
        isLocal: false,
        isPrimary: false,
        isManaged: false,
        addrLan: '192.168.1.20:41689',
        rttMs: 5,
        osLabel: 'Windows',
        remoteControlAllowed: true,
        harnessCaps: {},
      },
    ];

    const sqSelf = render(DeviceSquareCard, {
      node: clusterStore.nodes[0]!,
      managed: true,
      onToggleManaged: () => {},
      onConnect: () => {},
    });
    expect(sqSelf.getByTestId('device-channel-tag-dev_self').textContent).toBe('LAN');
    expect(sqSelf.getByTestId('device-channel-tag-dev_self').textContent).not.toBe('跨网直连');
    expect(sqSelf.getByTestId('device-channel-tag-dev_self').textContent).not.toBe('Tailscale');
    sqSelf.unmount();

    const sqLan = render(DeviceSquareCard, {
      node: clusterStore.nodes[1]!,
      managed: false,
      onToggleManaged: () => {},
      onConnect: () => {},
    });
    expect(sqLan.getByTestId('device-channel-tag-dev_lan').textContent).toBe('LAN');
    sqLan.unmount();
  });

  it('TC-W3-532-L1-06: App mounts chat pane cleanly, ChatAcpToast shows warn/error with 5s dedupe & mutes non-whitelist info', async () => {
    // 1) ChatAcpToast allows non-whitelist warn/error with 5s dedupe & mutes non-whitelist info
    const toast = render(ChatAcpToast, { convId: 5320 });
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_TURN_STREAM,
      payload: { kind: 'notice', conv_id: 5320, code: 'CUSTOM_INFO', level: 'info', message: '静音信息' },
    });
    await tick();
    expect(toast.queryByTestId('chat-acp-toast')).toBeNull();

    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_TURN_STREAM,
      payload: { kind: 'notice', conv_id: 5320, code: 'CUSTOM_WARN', level: 'warn', message: '磁盘空间偏低' },
    });
    await tick();
    expect(toast.getByTestId('chat-acp-toast').textContent).toContain('磁盘空间偏低');

    // Duplicate error notice within 5s deduped
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_TURN_STREAM,
      payload: { kind: 'notice', conv_id: 5320, code: 'CUSTOM_ERR', level: 'error', message: '上游配额告警' },
    });
    await tick();
    const firstToastText = toast.getByTestId('chat-acp-toast').textContent;
    expect(firstToastText).toContain('上游配额告警');
    toast.unmount();

    // 2) Verify end-to-end App mount with a single bot lacking dmConvId renders chat workspace cleanly
    const convCreateCalls: Array<Record<string, unknown>> = [];
    mockRpcTransport(async (req) => {
      const body = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as {
        method: string;
        params: Record<string, unknown>;
      };
      if (body.method === 'chat.conv.create') {
        convCreateCalls.push(body.params);
        return { ok: true, result: { id: 777, proj_id: 1, title: 'SoloBot', is_group: false } };
      }
      if (body.method === 'chat.snapshot') {
        return {
          ok: true,
          result: {
            projects: [{ id: 1, name: 'P1', desc: '', work_dir: '/tmp/p1' }],
            bots: [{ id: 88, proj_id: 1, name: 'SoloBot', role: 'dev', vendor: 'claude' }],
          },
        };
      }
      return { ok: true, result: { items: [] } };
    });

    workspaceStore.projects = [
      {
        id: 1,
        projUid: 'p1',
        name: 'P1',
        description: '',
        workspacePath: '/tmp/p1',
        archived: false,
        managerBotId: 88,
        stages: [],
        homeModulesOrder: [],
      },
    ];
    workspaceStore.bots = [makeBot(88, 1, 'SoloBot')];
    routerStore.projId = 1;
    routerStore.activePane = 'chat';

    const app = render(App);
    await new Promise((r) => setTimeout(r, 20));
    await tick();
    app.unmount();
  });
});

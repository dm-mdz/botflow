import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { ROLE_TIER } from '@botflow/core/protocol';
import type { RpcTransportRequest } from '../rpc/client';
import { formatRpcError } from '../rpc/error_format';
import { catalogStore } from '../bindings/catalog.svelte';
import { chatStore } from '../bindings/chat.svelte';
import { clusterStore } from '../bindings/cluster.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot, normalizeProject } from '../bindings/workspace_normalizers';
import ChatPane from '../components/chat/ChatPane.svelte';
import ComposerBar from '../components/chat/ComposerBar.svelte';
import { mockRpcTransport } from './test_harness';

function parseParams(req: RpcTransportRequest): Record<string, unknown> {
  if (!req.bodyBytes || req.bodyBytes.byteLength === 0) return {};
  try {
    const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as {
      params?: Record<string, unknown>;
    };
    return parsed.params ?? {};
  } catch {
    return {};
  }
}

describe('BF-622 Single-session direct send & fake-queue elimination', () => {
  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    workspaceStore.projects = [];
    workspaceStore.bots = [];
    chatStore.conversations = [];
    chatStore.messagesByConv = {};
    chatStore.queuedByConv = {};
    chatStore.withdrawError = null;
    clusterStore.nodes = [];
    presenceStore.byBot = {};
    catalogStore.supportsSteerByVendor = {};
    streamStore.clearConv(6221);
    streamStore.clearConv(6222);
    draftsStore.clear(6221);
    draftsStore.clear(6222);
    prefsStore.setLang('zh-CN');
  });

  it('busy same-conv direct send works for both steer (agy) and non-steer (gemini) vendors with real Alt+Enter queue shortcut & pure-icon controls', async () => {
    const convId = 6221;
    streamStore.beginOptimisticSend(convId, { botId: 11 });
    catalogStore.supportsSteerByVendor = { agy: true, gemini: false };

    const calls: Array<{ text: string; deliveryMode?: string }> = [];
    const onSend = vi.fn(async (payload: { text: string; deliveryMode?: string }) => {
      calls.push({ text: payload.text, deliveryMode: payload.deliveryMode });
    });

    // 1. Native steer vendor (agy): pure-icon real queue button (corner-down-left) beside arrow-up steer
    draftsStore.setText(convId, '继续补充需求');
    const vSteer = render(ComposerBar, {
      convId,
      botId: 11,
      initialVendor: 'agy',
      initialModel: 'gemini-4-neon-high',
      onSend,
    });
    const steerQueueBtn = screen.getByTestId('composer-queue-btn');
    expect(steerQueueBtn.querySelector('svg[data-icon="corner-down-left"]')).toBeTruthy();
    expect(steerQueueBtn.querySelector('svg[data-icon="arrow-up"]')).toBeNull();
    expect(steerQueueBtn.textContent?.trim()).toBe('');
    expect(steerQueueBtn.getAttribute('title')).toBeNull();
    expect(screen.queryByTestId('composer-direct-send-hint')).toBeNull();
    const steerBtn = screen.getByTestId('composer-send-btn');
    expect(steerBtn.querySelector('svg[data-icon="arrow-up"]')).toBeTruthy();
    expect(steerBtn.querySelector('svg[data-icon="corner-down-left"]')).toBeNull();
    expect(steerBtn.getAttribute('aria-label')).toContain('插队');

    await fireEvent.click(steerQueueBtn);
    await tick();
    expect(calls).toHaveLength(1);
    expect(calls[0]).toEqual({ text: '继续补充需求', deliveryMode: 'queue' });

    draftsStore.setText(convId, '继续补充需求');
    await tick();
    await fireEvent.click(screen.getByTestId('composer-send-btn'));
    await tick();
    expect(calls).toHaveLength(2);
    expect(calls[1]).toEqual({ text: '继续补充需求', deliveryMode: 'steer' });
    vSteer.unmount();

    // 2. Non-steer vendor (gemini) renders real queue button beside direct arrow-up; Alt+Enter queues & plain Enter sends 'auto' (S1223-194356)
    draftsStore.setText(convId, '直接续发下一句');
    const vDirect = render(ComposerBar, {
      convId,
      botId: 11,
      initialVendor: 'gemini',
      initialModel: 'gemini-2.5-pro',
      onSend,
    });
    const directQueueBtn = screen.getByTestId('composer-queue-btn');
    expect(directQueueBtn.querySelector('svg[data-icon="corner-down-left"]')).toBeTruthy();
    expect(directQueueBtn.textContent?.trim()).toBe('');
    expect(directQueueBtn.getAttribute('title')).toBeNull();
    expect(screen.queryByTestId('composer-direct-send-hint')).toBeNull();
    const directBtn = screen.getByTestId('composer-send-btn');
    expect(directBtn.querySelector('svg[data-icon="arrow-up"]')).toBeTruthy();
    expect(directBtn.querySelector('svg[data-icon="corner-down-left"]')).toBeNull();
    expect(directBtn.getAttribute('aria-label')).toContain('直接发送');

    const ta = screen.getByTestId('composer-textarea');
    await fireEvent.keyDown(ta, { key: 'Enter', altKey: true });
    await tick();
    expect(calls).toHaveLength(3);
    expect(calls[2]).toEqual({ text: '直接续发下一句', deliveryMode: 'queue' });

    draftsStore.setText(convId, '直接续发下一句');
    await tick();
    await fireEvent.keyDown(ta, { key: 'Enter' });
    await tick();
    expect(calls).toHaveLength(4);
    expect(calls[3]).toEqual({ text: '直接续发下一句', deliveryMode: 'auto' });

    // Busy with empty draft & idle both render 0 queue buttons
    draftsStore.clear(convId);
    await tick();
    expect(screen.queryByTestId('composer-queue-btn')).toBeNull();
    streamStore.clearConv(convId);
    draftsStore.setText(convId, '空闲输入');
    await tick();
    expect(screen.queryByTestId('composer-queue-btn')).toBeNull();
    vDirect.unmount();
  });

  it('cross-conv busy bot renders zero fake queue dock in ChatPane and keeps history free of 5922/5927/5928 RPCs', async () => {
    const convA = 6221;
    const convB = 6222;
    const botId = 21;
    workspaceStore.projects = [normalizeProject({ id: 1, name: 'BotFlow', work_dir: '/repo', manager_bot_id: botId })];
    workspaceStore.bots = [
      normalizeBot({ id: botId, proj_id: 1, name: 'DevBot', vendor: 'agy', model: 'gemini-4-neon-high', is_manager: true }),
    ];
    chatStore.conversations = [
      { id: convA, projId: 1, title: '会话A', isGroup: false, dissolved: false, memberBotIds: [botId], unreadCount: 0, pinned: false },
      { id: convB, projId: 1, title: '会话B', isGroup: false, dissolved: false, memberBotIds: [botId], unreadCount: 0, pinned: false },
    ];
    presenceStore.ingestTopicBot({ bot_id: botId, state_name: 'STREAMING', active_conv_id: convB, presence_seq: 5 });

    const methods: string[] = [];
    mockRpcTransport(async (req) => {
      methods.push(req.method);
      if (req.method === 'chat.msg.history') {
        return { ok: true, result: { messages: [] } };
      }
      return { ok: true, result: { ok: true } };
    });

    await chatStore.loadHistory(convA);
    expect(methods).toContain('chat.msg.history');
    expect(methods.some((m) => m.includes('queue_'))).toBe(false);

    const view = render(ChatPane, { convId: convA, projId: 1 });
    await tick();
    expect(view.container.querySelector('[data-testid="chat-offline-pending-bar"]')).toBeNull();
    expect(view.container.querySelectorAll('[data-testid*="queue"]')).toHaveLength(0);
    view.unmount();
  });

  it('offline device preserves 5921 withdraw flow into draft and maps -207012 to offline pending cap message', async () => {
    const convId = 6221;
    const botId = 31;
    workspaceStore.projects = [normalizeProject({ id: 1, name: 'RemoteProj', work_dir: '/repo', manager_bot_id: botId })];
    workspaceStore.bots = [
      normalizeBot({
        id: botId,
        proj_id: 1,
        name: 'MacBot',
        vendor: 'agy',
        model: 'gemini-4-neon-high',
        exec_device_id: 'dev-mac-offline',
        is_manager: true,
      }),
    ];
    clusterStore.nodes = [
      {
        deviceId: 'dev-mac-offline',
        name: 'MacBook',
        roleTier: ROLE_TIER.WORKSTATION,
        deviceFormFactor: 'desktop',
        botCap: 'harness_ready',
        online: false,
        isLocal: false,
        isPrimary: false,
        isManaged: true,
        addrLan: '192.168.1.9:41689',
        rttMs: 0,
        osLabel: 'macOS',
        remoteControlAllowed: true,
        harnessCaps: {},
      },
    ];
    chatStore.conversations = [
      { id: convId, projId: 1, title: '远程会话', isGroup: false, dissolved: false, memberBotIds: [botId], unreadCount: 0, pinned: false },
    ];

    const rpcLog: Array<{ method: string; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      rpcLog.push({ method: req.method, params: parseParams(req) });
      if (req.method === 'chat.msg.history') {
        return {
          ok: true,
          result: {
            messages: [
              {
                id: 9501,
                conv_id: convId,
                conv_seq: 1,
                sender_role: 'user',
                sender_name: '我',
                content: '离线暂存的任务指令',
                status: 'done',
                queue_state: 'QUEUED',
                created_at: 1_700_000_000_000,
              },
            ],
          },
        };
      }
      if (req.method === 'chat.msg.withdraw') {
        return { ok: true, result: { ok: true } };
      }
      return { ok: true, result: {} };
    });

    await chatStore.loadHistory(convId);
    expect(chatStore.getQueuedMessages(convId).map((m) => m.id)).toEqual([9501]);

    const view = render(ChatPane, { convId, projId: 1 });
    await tick();
    const bar = screen.getByTestId('chat-offline-pending-bar');
    expect(bar.textContent).toContain('执行设备离线');
    expect(bar.textContent).toContain('离线暂存的任务指令');

    await fireEvent.click(screen.getByTestId('offline-withdraw-btn-9501'));
    await tick();

    const withdrawCall = rpcLog.find((c) => c.method === 'chat.msg.withdraw');
    expect(withdrawCall).toBeTruthy();
    expect(withdrawCall?.params).toEqual({ conv_id: convId, msg_id: 9501 });
    expect(chatStore.getQueuedMessages(convId)).toHaveLength(0);
    expect(draftsStore.get(convId).text).toContain('离线暂存的任务指令');

    // -207012 (BF_CHAT_E_QUEUE_FULL) mapped cleanly to offline pending cap copy
    const errByCode = formatRpcError({ code: -207012, message: 'BF_CHAT_E_QUEUE_FULL' });
    const errByName = formatRpcError({ errorName: 'BF_CHAT_E_QUEUE_FULL', message: 'BF_CHAT_E_QUEUE_FULL' });
    expect(errByCode).toContain('离线待发');
    expect(errByCode).not.toContain('排队');
    expect(errByName).toBe(errByCode);

    view.unmount();
  });
});

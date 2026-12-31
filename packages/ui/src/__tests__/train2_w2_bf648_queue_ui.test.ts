import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import type { RpcTransportRequest } from '../rpc/client';
import { chatStore } from '../bindings/chat.svelte';
import { normalizeChatMessage, type ChatMessage } from '../bindings/chat_normalizers';
import { normalizeSendMessageAck } from '../bindings/chat_send_actions';
import { dispatchChatMessagePush } from '../bindings/chat_store_reset';
import { draftsStore } from '../bindings/drafts.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot } from '../bindings/workspace_normalizers';
import ChatOfflinePendingBar from '../components/chat/ChatOfflinePendingBar.svelte';
import ComposerBar from '../components/chat/ComposerBar.svelte';
import { dispatchChatComposerSend } from '../components/chat/bot_perspective';
import { mockRpcTransport } from './test_harness';

function parseParams(req: RpcTransportRequest): Record<string, unknown> {
  if (!req.bodyBytes || req.bodyBytes.byteLength === 0) return {};
  try {
    return (JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: Record<string, unknown> }).params ?? {};
  } catch {
    return {};
  }
}

describe('Train-2 W2 Slice A: BF-648 real DB-backed queue UI & wire parity', () => {
  const CONV_ID = 64801;

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
    mockRpcTransport(null);
    chatStore.conversations = [];
    chatStore.messagesByConv = {};
    chatStore.queuedByConv = {};
    chatStore.withdrawError = null;
    workspaceStore.bots = [];
    presenceStore.byBot = {};
    streamStore.clearConv(CONV_ID);
    draftsStore.clear(CONV_ID);
    prefsStore.setLang('zh-CN');
  });

  it('TC-BF648-FE-01: ChatOfflinePendingBar distinguishes online queued copy (ZH+EN) from offline copy & preserves 5921 withdraw into draft', async () => {
    const queuedOnline: ChatMessage = {
      id: 7101, convId: CONV_ID, convSeq: 2, senderRole: 'user', senderName: '我',
      content: '等本轮结束再跑回归', queueState: 'QUEUED', status: 'QUEUED',
      execDeviceOffline: false, actualDeliveryMode: 'queued', createdAtMs: 1_700_000_000_000,
    };
    chatStore.upsertMessage(queuedOnline, { explicitStatus: true });

    const rpcLog: Array<{ method: string; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      rpcLog.push({ method: req.method, params: parseParams(req) });
      return { ok: true, result: { ok: true } };
    });

    const view = render(ChatOfflinePendingBar, {
      execDeviceOffline: false,
      offlineQueuedMsgs: [queuedOnline],
      withdrawError: null,
      onWithdraw: (m: ChatMessage) => void chatStore.withdrawQueuedMessage(CONV_ID, m),
    });

    const bar = screen.getByTestId('chat-offline-pending-bar');
    expect(bar.getAttribute('data-queue-reason')).toBe('online_queued');
    expect(bar.textContent).toContain('排队待发消息（等待本轮完成）');
    expect(bar.textContent).not.toContain('执行设备离线');

    prefsStore.setLang('en-US');
    await tick();
    expect(bar.textContent).toContain('Queued messages (waiting for current turn)');
    prefsStore.setLang('zh-CN');
    await tick();

    await view.rerender({
      execDeviceOffline: false,
      offlineQueuedMsgs: [{ ...queuedOnline, execDeviceOffline: true }],
      withdrawError: null,
      onWithdraw: (m: ChatMessage) => void chatStore.withdrawQueuedMessage(CONV_ID, m),
    });
    expect(bar.getAttribute('data-queue-reason')).toBe('offline');
    expect(bar.textContent).toContain('执行设备离线，消息将暂存待发');

    await fireEvent.click(screen.getByTestId('offline-withdraw-btn-7101'));
    await waitFor(() => {
      expect(rpcLog.find((c) => c.method === 'chat.msg.withdraw')?.params).toEqual({ conv_id: CONV_ID, msg_id: 7101 });
    });
    expect(draftsStore.get(CONV_ID).text).toContain('等本轮结束再跑回归');
    view.unmount();
  });

  it('TC-BF648-FE-02: ComposerBar renders pure-icon corner-down-left queue button ONLY when busy+draft and dispatches delivery_mode=queue via 5910', async () => {
    const rpcCalls: Array<{ method: string; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      rpcCalls.push({ method: req.method, params: parseParams(req) });
      if (req.method === 'chat.msg.send') {
        return {
          ok: true,
          result: { msg_id: 7201, conv_seq: 9, queue_state: 'QUEUED', actual_delivery_mode: 'queued', exec_device_offline: false },
        };
      }
      return { ok: true, result: { ok: true } };
    });

    streamStore.beginOptimisticSend(CONV_ID, { botId: 15 });
    draftsStore.setText(CONV_ID, '本轮后再执行');

    const sentPayloads: Array<{ text: string; deliveryMode?: string }> = [];
    const view = render(ComposerBar, {
      convId: CONV_ID, botId: 15, initialVendor: 'agy', initialModel: 'gemini-4-neon-high',
      onSend: async (p: { text: string; deliveryMode?: string }) => {
        sentPayloads.push({ text: p.text, deliveryMode: p.deliveryMode });
        await chatStore.sendMessage(CONV_ID, p.text, { botId: 15, deliveryMode: p.deliveryMode as 'queue' });
      },
    });

    const qBtn = screen.getByTestId('composer-queue-btn');
    expect(qBtn.querySelector('svg[data-icon="corner-down-left"]')).toBeTruthy();
    expect(qBtn.querySelector('svg[data-icon="arrow-up"]')).toBeNull();
    expect(qBtn.textContent?.trim()).toBe('');
    expect(qBtn.getAttribute('title')).toBeNull();
    expect(qBtn.getAttribute('aria-label')).toBe('本轮后排队');

    await fireEvent.click(qBtn);
    await waitFor(() => {
      expect(chatStore.getQueuedMessages(CONV_ID).map((m) => m.id)).toEqual([7201]);
    });
    expect(sentPayloads).toEqual([{ text: '本轮后再执行', deliveryMode: 'queue' }]);
    expect(rpcCalls.find((c) => c.method === 'chat.msg.send')?.params.delivery_mode).toBe('queue');
    expect(screen.getByTestId('composer-stop-btn')).toBeTruthy();
    expect(screen.queryByTestId('composer-queue-btn')).toBeNull();

    streamStore.clearConv(CONV_ID);
    draftsStore.setText(CONV_ID, '空闲消息');
    await tick();
    expect(screen.queryByTestId('composer-queue-btn')).toBeNull();
    view.unmount();
  });

  it('TC-BF648-FE-03: wire round-trip handles 5910 QUEUED/WITHDRAWN/steered acks and snake_case + camelCase msg_created pushes', () => {
    const { sent: ackQueued, explicitStatus: expQ } = normalizeSendMessageAck({
      convId: CONV_ID, clientMsgId: 'cm-q1', trimmed: 'queued msg', existingList: [], activeStream: null,
      res: { msg_id: 8001, conv_seq: 10, actual_delivery_mode: 'queued', exec_device_offline: false },
    });
    expect(expQ).toBe(true);
    expect(ackQueued).toMatchObject({ queueState: 'QUEUED', actualDeliveryMode: 'queued', execDeviceOffline: false });

    const { sent: ackWithdrawn, explicitStatus: expW } = normalizeSendMessageAck({
      convId: CONV_ID, clientMsgId: 'cm-w1', trimmed: 'withdrawn msg', existingList: [ackQueued], activeStream: null,
      res: { msg_id: 8002, conv_seq: 11, actual_delivery_mode: 'withdrawn' },
    });
    expect(expW).toBe(true);
    expect(ackWithdrawn).toMatchObject({ queueState: 'WITHDRAWN', actualDeliveryMode: 'withdrawn' });

    const captured: Array<{ msg: ChatMessage; explicitStatus?: boolean }> = [];
    const host = {
      scheduleSyncReload: () => {}, ingestSlashCommandsPush: () => false, getMessages: () => [ackQueued],
      removeMessage: () => {}, removeOptimisticPlaceholder: () => {},
      upsertMessage: (msg: ChatMessage, opts?: { explicitStatus?: boolean }) => captured.push({ msg, explicitStatus: opts?.explicitStatus }),
      applyDispatchedBatch: () => {}, hasPendingSend: () => false, reloadHistory: () => {},
    };
    dispatchChatMessagePush({
      event: 'msg_created',
      message: { id: 8003, convId: CONV_ID, convSeq: 12, senderRole: 'user', content: 'camel queued', actualDeliveryMode: 'queued', execDeviceOffline: true },
    }, host);
    dispatchChatMessagePush({
      event: 'msg_created',
      message: { id: 8004, conv_id: CONV_ID, conv_seq: 13, sender_role: 'user', content: 'snake steered', actual_delivery_mode: 'steered' },
    }, host);
    expect(captured[0]?.explicitStatus).toBe(true);
    expect(captured[0]?.msg).toMatchObject({ queueState: 'QUEUED', execDeviceOffline: true, actualDeliveryMode: 'queued' });
    expect(captured[1]?.explicitStatus).toBe(true);
    expect(captured[1]?.msg).toMatchObject({ queueState: 'DISPATCHED', steered: true, actualDeliveryMode: 'steered' });
  });

  it('TC-BF648-FE-04 [P1-2 Regression]: stale existing.actualDeliveryMode=queued NEVER regresses DISPATCHED or WITHDRAWN back to QUEUED', () => {
    const existingDispatched: ChatMessage = {
      id: 8101, convId: CONV_ID, convSeq: 20, senderRole: 'user', senderName: '我',
      content: '已派发消息', queueState: 'DISPATCHED', status: 'DISPATCHED',
      actualDeliveryMode: 'queued', createdAtMs: 1_700_000_000_000,
    };
    const mergedDispatched = normalizeChatMessage(
      { id: 8101, conv_id: CONV_ID, conv_seq: 20, sender_role: 'user', body_text: '已派发消息' },
      CONV_ID, existingDispatched,
    );
    expect(mergedDispatched).toMatchObject({ queueState: 'DISPATCHED', status: 'DISPATCHED', actualDeliveryMode: 'queued' });

    const existingWithdrawn: ChatMessage = { ...existingDispatched, id: 8102, queueState: 'WITHDRAWN', status: 'WITHDRAWN' };
    const mergedWithdrawn = normalizeChatMessage(
      { id: 8102, conv_id: CONV_ID, conv_seq: 21, sender_role: 'user', body_text: '已撤回消息' },
      CONV_ID, existingWithdrawn,
    );
    expect(mergedWithdrawn).toMatchObject({ queueState: 'WITHDRAWN', status: 'WITHDRAWN' });
  });

  it('TC-BF648-FE-05: dispatchChatComposerSend with model change + deliveryMode=queue never pre-starts beginOptimisticSend', async () => {
    const bot = normalizeBot({ id: 88, proj_id: 1, name: 'Dev', vendor: 'agy', model: 'gemini-4-neon-low', reasoning_tier: 'low' });
    workspaceStore.bots = [bot];
    const optSpy = vi.spyOn(streamStore, 'beginOptimisticSend');
    let optCallsAtModelSync = -1;
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.bot.update') optCallsAtModelSync = optSpy.mock.calls.length;
      return { ok: true, result: { msg_id: 8201, conv_seq: 1, queue_state: 'QUEUED', actual_delivery_mode: 'queued' } };
    });

    const res = await dispatchChatComposerSend({
      projId: 1,
      conv: { id: CONV_ID, projId: 1, title: 'Dev', isGroup: false, dissolved: false, memberBotIds: [88] },
      primaryBot: bot,
      payload: {
        convId: CONV_ID, text: '换模型排队消息', vendor: 'agy', model: 'gemini-4-neon-high',
        tier: 'high', approvalMode: 'default', deliveryMode: 'queue',
      },
    });
    expect(res.ok).toBe(true);
    expect(optCallsAtModelSync).toBe(0);
  });
});

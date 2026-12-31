// @vitest-environment jsdom
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { rpcClient, RpcError } from '../rpc/client';
import { catalogStore } from '../bindings/catalog.svelte';
import { chatStore, type ChatMessage } from '../bindings/chat.svelte';
import { applyDispatchedBatchToPipe, applyRequeuedBatchToPipe } from '../bindings/chat_stream_merge';
import { normalizeSendMessageAck } from '../bindings/chat_send_actions';
import { execPromoteQueuedRpc } from '../bindings/chat.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import ChatOfflinePendingBar from '../components/chat/ChatOfflinePendingBar.svelte';
import ComposerBar from '../components/chat/ComposerBar.svelte';
import { buildConvTimeline } from '../components/chat/chat_timeline_merge';
import {
  isComposerBotBusyOtherConv,
  resolveComposerDeliveryMode,
} from '../components/chat/composer_selection';

describe('Train-3 W1 FE-S4-C: BF-661 / BF-674 (Opt A) / BF-675 / execDeviceId wiring', () => {
  const CONV_A = 66101;
  const CONV_B = 66102;

  beforeEach(() => {
    chatStore.resetForHostSwitch();
    streamStore.resetForHostSwitch();
    presenceStore.byBot = {};
    draftsStore.clear(CONV_A);
    draftsStore.clear(CONV_B);
    workspaceStore.bots = [];
    catalogStore.byDeviceId = {};
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
  });

  it('BF-661-FE: excludes QUEUED messages from buildConvTimeline, transitions atomically on msg_dispatched (with turn_uid) and rolls back cleanly on msg_requeued', () => {
    const queued: ChatMessage = {
      id: 901,
      convId: CONV_A,
      convSeq: 5,
      senderRole: 'user',
      senderName: '我',
      content: '排队消息不应重复出现在时间线',
      queueState: 'QUEUED',
      status: 'QUEUED',
      actualDeliveryMode: 'queued',
      createdAtMs: 1_700_000_000_000,
    };
    chatStore.upsertMessage(queued, { explicitStatus: true });

    // Queued message lives ONLY in ChatOfflinePendingBar, NOT in main timeline
    expect(chatStore.getQueuedMessages(CONV_A).map((m) => m.id)).toEqual([901]);
    expect(buildConvTimeline(chatStore.getMessages(CONV_A), null).some((m) => m.id === 901)).toBe(false);

    // msg_dispatched moves it once into timeline and stores fedTurnUid
    chatStore.ingestMessagePush({
      event: 'msg_dispatched',
      conv_id: CONV_A,
      fed_msg_ids: [901],
      fed_turn_id: 42,
      turn_uid: 'turn_uid_42',
    });
    expect(chatStore.getQueuedMessages(CONV_A)).toHaveLength(0);
    const afterDispatch = buildConvTimeline(chatStore.getMessages(CONV_A), null);
    expect(afterDispatch.filter((m) => m.id === 901)).toHaveLength(1);
    expect(chatStore.getMessages(CONV_A).find((m) => m.id === 901)?.fedTurnUid).toBe('turn_uid_42');

    // msg_requeued transitions rolled-back message back to QUEUED with zero duplicates
    chatStore.ingestMessagePush({
      event: 'msg_requeued',
      conv_id: CONV_A,
      msg_ids: [901],
      queue_state: 'QUEUED',
    });
    expect(chatStore.getQueuedMessages(CONV_A).map((m) => m.id)).toEqual([901]);
    expect(buildConvTimeline(chatStore.getMessages(CONV_A), null).some((m) => m.id === 901)).toBe(false);

    // Direct helper check & QA R2 P2 actual_delivery_mode='immediate'|'interrupted'
    const disp = applyDispatchedBatchToPipe([queued], [901], 43, 'turn_uid_43');
    expect(disp[0]?.fedTurnUid).toBe('turn_uid_43');
    const req = applyRequeuedBatchToPipe(disp, [901]);
    expect(req[0]?.queueState).toBe('QUEUED');

    const immAck = normalizeSendMessageAck({
      convId: CONV_A,
      clientMsgId: 'cm-imm',
      trimmed: 'immediate msg',
      existingList: [],
      activeStream: null,
      res: { msg_id: 902, conv_seq: 6, actual_delivery_mode: 'immediate', turn_id: 44 },
    });
    expect(immAck.sent.actualDeliveryMode).toBe('immediate');
    expect(immAck.sent.queueState).toBe('DISPATCHED');

    const intAck = normalizeSendMessageAck({
      convId: CONV_A,
      clientMsgId: 'cm-int',
      trimmed: 'interrupted msg',
      existingList: [],
      activeStream: null,
      res: { msg_id: 903, conv_seq: 7, actual_delivery_mode: 'interrupted', turn_id: 45 },
    });
    expect(intAck.sent.actualDeliveryMode).toBe('interrupted');
    expect(intAck.sent.queueState).toBe('DISPATCHED');
  });

  it('BF-674-FE (Option A + Iron Rule #0): cross-conv busy renders hint OUTSIDE .bf-cp-bar, dual pure-icon buttons (title=null, textContent===""), sending queue vs interrupt', async () => {
    presenceStore.ingestTopicBot({
      bot_id: 21,
      state_name: 'THINKING',
      presence_seq: 5,
      boot_epoch: 1,
      active_conv_id: CONV_A,
      active_turn_id: 100,
    });
    expect(isComposerBotBusyOtherConv(presenceStore.get(21), CONV_B)).toBe(true);
    expect(resolveComposerDeliveryMode(false, true, undefined, true)).toBe('interrupt');
    expect(resolveComposerDeliveryMode(false, true, 'queue', true)).toBe('queue');

    draftsStore.setText(CONV_B, '跨会话打断测试');
    const sentModes: Array<string | undefined> = [];
    const view = render(ComposerBar, {
      convId: CONV_B,
      botId: 21,
      initialVendor: 'agy',
      initialModel: 'gemini-4',
      onSend: async (payload: { deliveryMode?: string }) => {
        sentModes.push(payload.deliveryMode);
      },
    });

    // Hint MUST exist in .bf-cp-hint ABOVE textarea, strictly OUTSIDE .bf-cp-bar
    const hint = screen.getByTestId('composer-busy-other-conv-hint');
    const cpBar = view.container.querySelector('.bf-cp-bar')!;
    expect(cpBar.contains(hint)).toBe(false);
    expect(hint.classList.contains('bf-cp-hint')).toBe(true);

    // Dual pure-icon buttons with title===null and textContent===''
    const queueBtn = screen.getByTestId('composer-queue-btn');
    const sendBtn = screen.getByTestId('composer-send-btn');
    expect(cpBar.contains(queueBtn)).toBe(true);
    expect(cpBar.contains(sendBtn)).toBe(true);
    expect(queueBtn.getAttribute('title')).toBeNull();
    expect(sendBtn.getAttribute('title')).toBeNull();
    expect(queueBtn.textContent?.trim()).toBe('');
    expect(sendBtn.textContent?.trim()).toBe('');
    expect(queueBtn.querySelector('svg[data-icon="corner-down-left"]')).toBeTruthy();
    expect(sendBtn.querySelector('svg[data-icon="arrow-up"]')).toBeTruthy();

    await fireEvent.click(sendBtn);
    await waitFor(() => expect(sentModes).toEqual(['interrupt']));

    draftsStore.setText(CONV_B, '跨会话排队测试');
    await tick();
    await fireEvent.click(screen.getByTestId('composer-queue-btn'));
    await waitFor(() => expect(sentModes).toEqual(['interrupt', 'queue']));
    view.unmount();
  });

  it('BF-675-FE: ChatOfflinePendingBar shows 插队 beside 撤回 when online, hides when offline, calls 5937 chat.msg.promote, and maps -207011 to exact "AI 已开始处理" + silent sync', async () => {
    const qm: ChatMessage = {
      id: 955,
      msgUid: 'msg_uid_955',
      convId: CONV_A,
      convSeq: 12,
      senderRole: 'user',
      senderName: '我',
      content: '待插队消息',
      queueState: 'QUEUED',
      status: 'QUEUED',
      execDeviceOffline: false,
      createdAtMs: 1_700_000_000_000,
    };
    chatStore.conversations = [
      { id: CONV_A, convUid: 'conv_uid_66101', projId: 1, title: 'Bot', kind: 'dm_human', isGroup: false, dissolved: false, memberBotIds: [21] },
    ];
    chatStore.upsertMessage(qm, { explicitStatus: true });

    const rpcSpy = vi.spyOn(rpcClient, 'call').mockResolvedValue({
      ok: true,
      action: 'steered',
      msg_id: 955,
      conv_id: CONV_A,
    });

    const view = render(ChatOfflinePendingBar, {
      execDeviceOffline: false,
      offlineQueuedMsgs: [qm],
      withdrawError: null,
      promoteError: null,
      promotingMsgIds: {},
      onWithdraw: () => {},
      onPromote: (m: ChatMessage) => void chatStore.promoteQueuedMessage(CONV_A, m),
    });

    const promoteBtn = screen.getByTestId('pending-promote-btn-955');
    expect(promoteBtn.textContent?.trim()).toBe('插队');
    expect(screen.getByTestId('offline-withdraw-btn-955').textContent?.trim()).toBe('撤回');

    await fireEvent.click(promoteBtn);
    await waitFor(() => {
      expect(rpcSpy).toHaveBeenCalledWith('chat.msg.promote', {
        conv_id: CONV_A,
        msg_id: 955,
        conv_uid: 'conv_uid_66101',
        msg_uid: 'msg_uid_955',
      });
    });

    // Offline hides 插队 button
    await view.rerender({
      execDeviceOffline: true,
      offlineQueuedMsgs: [qm],
      withdrawError: null,
      promoteError: null,
      promotingMsgIds: {},
      onWithdraw: () => {},
      onPromote: () => {},
    });
    expect(screen.queryByTestId('pending-promote-btn-955')).toBeNull();
    view.unmount();

    // Exact QA R2 P2 -207011 copy ('AI 已开始处理') + silent sync callback
    let synced = false;
    rpcSpy.mockRejectedValueOnce(
      new RpcError('chat.msg.promote', { code: -207011, name: 'BF_CHAT_E_ALREADY_DISPATCHED', message: 'already' }),
    );
    const errRes = await execPromoteQueuedRpc(CONV_A, qm, {
      onAlreadyDispatched: () => {
        synced = true;
      },
    });
    expect(errRes.ok).toBe(false);
    expect(errRes.error).toBe('AI 已开始处理');
    expect(synced).toBe(true);

    // -207003 exec offline mapping
    rpcSpy.mockRejectedValueOnce(
      new RpcError('chat.msg.promote', { code: -207003, name: 'BF_CHAT_E_EXEC_OFFLINE', message: 'offline' }),
    );
    const offRes = await execPromoteQueuedRpc(CONV_A, qm);
    expect(offRes.ok).toBe(false);
    expect(offRes.error).toBe('执行设备离线，消息保留在待发队列');
  });
});

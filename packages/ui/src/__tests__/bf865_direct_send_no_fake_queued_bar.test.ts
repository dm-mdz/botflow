import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { catalogStore } from '../bindings/catalog.svelte';
import { chatStore, type ChatMessage } from '../bindings/chat.svelte';
import { normalizeSendMessageAck } from '../bindings/chat_send_actions';
import { projectQueuedMessages, reconcileMessageStatus, upsertOrderedMessage } from '../bindings/chat_stream_merge';
import { draftsStore } from '../bindings/drafts.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import ChatOfflinePendingBar from '../components/chat/ChatOfflinePendingBar.svelte';
import { buildConvTimeline } from '../components/chat/chat_timeline_merge';
import CompactChatView from '../shells/compact/CompactChatView.svelte';
import { mockRpcTransport, resetTestHarness } from './test_harness';

const decoder = new TextDecoder();

function decodeParams(bytes: Uint8Array): Record<string, unknown> {
  if (!bytes || bytes.length === 0) return {};
  try {
    const parsed = JSON.parse(decoder.decode(bytes)) as Record<string, unknown>;
    if (parsed && typeof parsed.params === 'object' && parsed.params !== null) {
      return parsed.params as Record<string, unknown>;
    }
    return parsed && typeof parsed === 'object' ? parsed : {};
  } catch {
    return {};
  }
}

describe('BF-865: Prevent Direct-Send/Interrupt Fake Queued Bar & Align Portrait Cross-Conv Interrupt', () => {
  beforeEach(() => {
    resetTestHarness();
    chatStore.conversations = [];
    chatStore.messagesByConv = {};
    chatStore.queuedByConv = {};
    draftsStore.clear(101);
    draftsStore.clear(202);
  });

  afterEach(() => {
    mockRpcTransport(null);
    vi.restoreAllMocks();
  });

  it('1. direct-send interrupt/steer acks with transient queue_state=QUEUED resolve to DISPATCHED, 0 queuedByConv/ChatOfflinePendingBar items, and render on main timeline', () => {
    for (const mode of ['interrupted', 'steered'] as const) {
      const { sent, explicitStatus } = normalizeSendMessageAck({
        convId: 101,
        clientMsgId: `cm-${mode}`,
        trimmed: `direct ${mode}`,
        existingList: [],
        activeStream: null,
        res: {
          msg_id: mode === 'interrupted' ? 9001 : 9002,
          conv_seq: mode === 'interrupted' ? 11 : 12,
          queue_state: 'QUEUED',
          actual_delivery_mode: mode,
          exec_device_offline: false,
        },
      });

      expect(explicitStatus).toBe(true);
      expect(sent.queueState).toBe('DISPATCHED');
      expect(sent.status).toBe('DISPATCHED');
      expect(sent.actualDeliveryMode).toBe(mode);
      expect(projectQueuedMessages([sent])).toEqual([]);

      const timeline = buildConvTimeline([sent], null);
      expect(timeline.map((r) => r.id)).toContain(sent.id);
      expect(timeline.find((r) => r.id === sent.id)?.queueState).toBe('DISPATCHED');

      const bar = render(ChatOfflinePendingBar, {
        execDeviceOffline: false,
        offlineQueuedMsgs: [{ ...sent, queueState: 'QUEUED', status: 'QUEUED' }],
        withdrawError: null,
        onWithdraw: vi.fn(),
        onPromote: vi.fn(),
      });
      expect(screen.queryByTestId('chat-offline-pending-bar')).toBeNull();
      bar.unmount();
    }
  });

  it('2. TOPIC_MSG race arriving before send ack with transient queue_state=QUEUED + actual_delivery_mode=interrupted stays DISPATCHED in pipe & timeline', () => {
    const earlyTopicMsg: ChatMessage = {
      id: 9101,
      convId: 101,
      convSeq: 21,
      clientMsgId: 'cm-race-1',
      senderRole: 'user',
      senderName: '我',
      content: 'interrupt race',
      status: 'QUEUED',
      queueState: 'QUEUED',
      actualDeliveryMode: 'interrupted',
      execDeviceOffline: false,
      msgStatus: 'done',
      createdAtMs: Date.now(),
    };

    const first = upsertOrderedMessage([], earlyTopicMsg, { explicitStatus: true });
    expect(first.merged.queueState).toBe('DISPATCHED');
    expect(first.merged.status).toBe('DISPATCHED');
    expect(projectQueuedMessages(first.list)).toEqual([]);

    // Reconciling a subsequent transient QUEUED update never regresses back to QUEUED
    expect(
      reconcileMessageStatus(
        first.merged,
        { ...earlyTopicMsg, queueState: 'QUEUED', status: 'QUEUED' },
        true,
      ),
    ).toBe('DISPATCHED');

    // Even if TOPIC_MSG arrived first without actualDeliveryMode (bare QUEUED) and steered ack arrives next
    const bareQueued: ChatMessage = {
      id: 9102,
      convId: 101,
      convSeq: 22,
      clientMsgId: 'cm-race-2',
      senderRole: 'user',
      senderName: '我',
      content: 'steered race',
      status: 'QUEUED',
      queueState: 'QUEUED',
      msgStatus: 'done',
      createdAtMs: Date.now(),
    };
    const afterBare = upsertOrderedMessage([], bareQueued, { explicitStatus: true });
    const ackAfterBare = upsertOrderedMessage(
      afterBare.list,
      { ...bareQueued, steered: true, actualDeliveryMode: 'steered', queueState: 'QUEUED', status: 'QUEUED' },
      { explicitStatus: false },
    );
    expect(ackAfterBare.merged.queueState).toBe('DISPATCHED');
    expect(projectQueuedMessages(ackAfterBare.list)).toEqual([]);
    expect(buildConvTimeline(ackAfterBare.list, null).map((r) => r.id)).toContain(9102);
  });

  it('3. genuine queued (actual_delivery_mode=queued) and exec_device_offline=true messages STILL appear in queuedByConv & ChatOfflinePendingBar', () => {
    const queuedAck = normalizeSendMessageAck({
      convId: 101,
      clientMsgId: 'cm-q-1',
      trimmed: 'genuine queued',
      existingList: [],
      activeStream: null,
      res: {
        msg_id: 9201,
        conv_seq: 31,
        queue_state: 'QUEUED',
        actual_delivery_mode: 'queued',
        exec_device_offline: false,
      },
    }).sent;

    const offlineAck = normalizeSendMessageAck({
      convId: 101,
      clientMsgId: 'cm-off-1',
      trimmed: 'offline interrupted',
      existingList: [],
      activeStream: null,
      res: {
        msg_id: 9202,
        conv_seq: 32,
        queue_state: 'QUEUED',
        actual_delivery_mode: 'interrupted',
        exec_device_offline: true,
      },
    }).sent;

    expect(queuedAck.queueState).toBe('QUEUED');
    expect(offlineAck.queueState).toBe('QUEUED');
    const projected = projectQueuedMessages([queuedAck, offlineAck]);
    expect(projected.map((m) => m.id)).toEqual([9201, 9202]);
    expect(buildConvTimeline([queuedAck, offlineAck], null)).toEqual([]);

    const bar = render(ChatOfflinePendingBar, {
      execDeviceOffline: false,
      offlineQueuedMsgs: projected,
      withdrawError: null,
      onWithdraw: vi.fn(),
      onPromote: vi.fn(),
    });
    expect(screen.getByTestId('chat-offline-pending-bar')).toBeTruthy();
    expect(screen.getByTestId('offline-pending-item-9201')).toBeTruthy();
    expect(screen.getByTestId('offline-pending-item-9202')).toBeTruthy();
    bar.unmount();
  });

  it('4. Portrait CompactChatView detects isBotBusyOtherConv and sends deliveryMode=interrupt (not auto/steer) on direct send, while keeping queue button & hiding fake queued bar', async () => {
    const sentPayloads: Array<Record<string, unknown>> = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.send') {
        const params = decodeParams(req.bodyBytes);
        sentPayloads.push(params);
        return {
          ok: true,
          result: {
            msg_id: 9301,
            conv_seq: 5,
            queue_state: 'QUEUED',
            actual_delivery_mode: 'interrupted',
            exec_device_offline: false,
          },
        };
      }
      if (req.method === 'chat.msg.history') return { ok: true, result: { items: [], has_more: false } };
      return { ok: true, result: {} };
    });

    workspaceStore.projects = [
      {
        id: 1,
        projUid: 'proj-1',
        name: 'BotFlow',
        description: '',
        workspacePath: '/repo',
        managerBotId: 208,
        archived: false,
        sortOrder: 0,
        stages: [],
        homeModulesOrder: [],
      },
    ];
    workspaceStore.bots = [
      {
        id: 208,
        projId: 1,
        groupId: null,
        name: '前端内核研发',
        role: '研发',
        vendor: 'agy',
        model: 'gemini-4-neon-high',
        reasoningTier: 'high',
        permMode: 'default',
        isManager: false,
        sortOrder: 0,
        hidden: false,
        pinned: false,
        handoffSummary: '',
        execDeviceId: 'local',
        bindEpoch: 1,
        extraDirs: [],
      },
    ];
    chatStore.conversations = [
      {
        id: 202,
        projId: 1,
        title: '对话 B',
        isGroup: false,
        kind: 'dm_human',
        dissolved: false,
        unreadCount: 0,
        memberBotIds: [208],
      },
    ];
    // Bot 208 is actively busy in ANOTHER conv (101 != 202)
    presenceStore.ingestTopicBot({
      bot_id: 208,
      state_name: 'THINKING',
      active_conv_id: 101,
      active_turn_id: 100,
      presence_seq: 12,
      boot_epoch: 1,
    });
    vi.spyOn(catalogStore, 'supportsSteer').mockReturnValue(true);

    draftsStore.setText(202, '紧急切到会话B');

    const view = render(CompactChatView, {
      convId: 202,
      projId: 1,
      botId: 208,
      onBack: vi.fn(),
      onOpenBotSpace: vi.fn(),
      onOpenPreviewUrl: vi.fn(),
    });

    // Queue button is shown while busy in another conv, and direct Send sends delivery_mode='interrupt'
    expect(screen.getByTestId('phone-composer-queue-btn')).toBeTruthy();
    const sendBtn = screen.getByTestId('phone-composer-send-btn');
    await fireEvent.click(sendBtn);

    await waitFor(() => {
      expect(sentPayloads.length).toBeGreaterThanOrEqual(1);
    });
    expect(sentPayloads[0]?.delivery_mode).toBe('interrupt');

    // Transient QUEUED in interrupt ACK must NOT populate queuedByConv or phone-queued-strip
    await waitFor(() => {
      expect(chatStore.getMessages(202).some((m) => m.id === 9301 && m.queueState === 'DISPATCHED')).toBe(true);
    });
    expect(chatStore.queuedByConv[202] ?? []).toHaveLength(0);
    expect(screen.queryByTestId('phone-queued-strip')).toBeNull();
    view.unmount();
  });
});

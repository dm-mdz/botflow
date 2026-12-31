import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { chatStore, type ChatMessage } from '../bindings/chat.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { routerStore } from '../bindings/router.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { isComposerConvStreaming } from '../components/chat/composer_selection';
import { hasActiveTimelineStreaming, hasAnyStreamingMessage } from '../shells/compact/compact_chat_perspective';
import { mockRpcTransport, resetTestHarness } from './test_harness';

function countStreamingRows(convId: number): number {
  return chatStore.getMessages(convId).filter((m) => m.senderRole === 'assistant' && m.msgStatus === 'streaming').length;
}

describe('P0 BF-1186 (#1521): Hard <=1 Streaming Row Invariant & Full-Conv Stop/IDLE Convergence', () => {
  const CONV_ID = 118601;
  const BOT_ID = 8842;

  beforeEach(() => {
    resetTestHarness();
    vi.restoreAllMocks();
    chatStore.resetForHostSwitch();
    streamStore.resetForHostSwitch();
    streamStore.clearVisibleConvOverride();
    routerStore.convId = CONV_ID;
    streamStore.setVisibleConv(CONV_ID, true);
    chatStore.conversations = [{
      id: CONV_ID, projId: 1, title: 'BF-1186 DM', isGroup: false, dissolved: false, memberBotIds: [BOT_ID],
    }];
  });

  afterEach(() => {
    vi.useRealTimers();
    mockRpcTransport(null);
    chatStore.resetForHostSwitch();
    streamStore.resetForHostSwitch();
  });

  it('prevents duplicate streaming placeholders on rapid 2x steer/send when Turn #1 is streaming (both id=0 and persisted id>0)', () => {
    chatStore.beginOptimisticPlaceholder(CONV_ID, BOT_ID, 1000);
    chatStore.beginOptimisticPlaceholder(CONV_ID, BOT_ID, 1050);
    expect(countStreamingRows(CONV_ID)).toBe(1);

    chatStore.ensureStreamingMessage({
      convId: CONV_ID, msgId: 501, convSeq: 10, turnId: 1001, turnUid: 'tu_1001', botId: BOT_ID, now: 1100,
    });
    expect(countStreamingRows(CONV_ID)).toBe(1);

    chatStore.upsertMessage({
      id: 502, convId: CONV_ID, convSeq: 11, senderRole: 'user', senderName: '我',
      content: '插队消息一', queueState: 'DISPATCHED', status: 'DISPATCHED', steered: true,
      actualDeliveryMode: 'steered', msgStatus: 'done', createdAtMs: 1150,
    });
    chatStore.beginOptimisticPlaceholder(CONV_ID, BOT_ID, 1160);
    chatStore.upsertMessage({
      id: 503, convId: CONV_ID, convSeq: 12, senderRole: 'user', senderName: '我',
      content: '插队消息二', queueState: 'DISPATCHED', status: 'DISPATCHED', steered: true,
      actualDeliveryMode: 'steered', msgStatus: 'done', createdAtMs: 1180,
    });
    chatStore.beginOptimisticPlaceholder(CONV_ID, BOT_ID, 1190);

    expect(countStreamingRows(CONV_ID)).toBe(1);
    const streaming = chatStore.getMessages(CONV_ID).filter((m) => m.senderRole === 'assistant' && m.msgStatus === 'streaming');
    expect(streaming[0]?.id).toBe(501);
  });

  it('auto-finalizes/removes older streaming row & closes its running tools when a newer turnId/msgId streaming row arrives', () => {
    chatStore.ensureStreamingMessage({
      convId: CONV_ID, msgId: 601, convSeq: 20, turnId: 2001, turnUid: 'tu_2001', botId: BOT_ID, now: 2000,
    });
    chatStore.applyStreamingDelta({
      convId: CONV_ID, msgId: 601, convSeq: 20, turnId: 2001, turnUid: 'tu_2001', botId: BOT_ID,
      events: [{ kind: 'text', chunk: '第一轮部分输出', tsMs: 2010 }], now: 2010,
    });
    chatStore.applyStreamingTool({
      convId: CONV_ID, msgId: 601, convSeq: 20, turnId: 2001, turnUid: 'tu_2001', botId: BOT_ID,
      tool: { id: 'tool_old', name: 'read_file', status: 'running', summary: 'a.ts' }, blockSeq: 1, now: 2020,
    });
    expect(countStreamingRows(CONV_ID)).toBe(1);

    chatStore.ensureStreamingMessage({
      convId: CONV_ID, msgId: 602, convSeq: 21, turnId: 2002, turnUid: 'tu_2002', botId: BOT_ID, now: 2100,
    });
    chatStore.applyStreamingDelta({
      convId: CONV_ID, msgId: 602, convSeq: 21, turnId: 2002, turnUid: 'tu_2002', botId: BOT_ID,
      events: [{ kind: 'text', chunk: '第二轮部分输出', tsMs: 2110 }], now: 2110,
    });
    expect(countStreamingRows(CONV_ID)).toBe(1);
    const msgsAfterEnsure = chatStore.getMessages(CONV_ID);
    const oldRow = msgsAfterEnsure.find((m) => m.id === 601);
    const newRow = msgsAfterEnsure.find((m) => m.id === 602);
    expect(oldRow?.msgStatus).toBe('done');
    expect(oldRow?.toolSteps?.every((s) => s.status !== 'running')).toBe(true);
    expect(oldRow?.blocks?.every((b) => b.status !== 'running')).toBe(true);
    expect(newRow?.msgStatus).toBe('streaming');

    chatStore.upsertMessage({
      id: 603, convId: CONV_ID, convSeq: 22, senderRole: 'assistant', senderBotId: BOT_ID, senderName: 'Bot',
      content: '第三轮流式', turnId: 2003, turnUid: 'tu_2003', queueState: 'SENT', status: 'SENT',
      msgStatus: 'streaming', createdAtMs: 2200,
    });
    expect(countStreamingRows(CONV_ID)).toBe(1);
    const msgsAfterUpsert = chatStore.getMessages(CONV_ID);
    expect(msgsAfterUpsert.find((m) => m.id === 602)?.msgStatus).toBe('done');
    expect(msgsAfterUpsert.find((m) => m.id === 603)?.msgStatus).toBe('streaming');
  });

  it('sweeps ALL streaming rows & running tools on Stop click and bot IDLE presence so Stop button reverts to Send immediately', async () => {
    mockRpcTransport(async (req) => {
      if (req.method === 'agent.turn.cancel') return { ok: true, result: { ok: true, cancelled: 1 } };
      return { ok: true, result: {} };
    });

    streamStore.ingestStreamDelta({
      event: 'turn_snapshot', reason: 'phase', conv_id: CONV_ID, bot_id: BOT_ID,
      turn_id: 3001, turn_uid: 'tu_3001', msg_id: 701, conv_seq: 30, phase: 'tool_calling', active: true,
    });
    chatStore.applyStreamingTool({
      convId: CONV_ID, msgId: 701, convSeq: 30, turnId: 3001, turnUid: 'tu_3001', botId: BOT_ID,
      tool: { id: 'tool_stop_1', name: 'run_command', status: 'running', summary: 'vitest' }, blockSeq: 1, now: 3010,
    });
    expect(hasAnyStreamingMessage(chatStore.getMessages(CONV_ID))).toBe(true);
    expect(hasActiveTimelineStreaming(chatStore.getMessages(CONV_ID))).toBe(true);
    expect(isComposerConvStreaming({
      convId: CONV_ID, streamState: streamStore.get(CONV_ID), presenceEntry: presenceStore.get(BOT_ID),
      activeBotStreamConvId: streamStore.getActiveConvIdForBot(BOT_ID),
    })).toBe(true);

    streamStore.markCancelling(CONV_ID);
    await chatStore.stopActiveTurn(CONV_ID, BOT_ID);

    expect(streamStore.byConv[CONV_ID]?.active).toBe(false);
    expect(countStreamingRows(CONV_ID)).toBe(0);
    const afterStopMsgs = chatStore.getMessages(CONV_ID);
    expect(hasAnyStreamingMessage(afterStopMsgs)).toBe(false);
    expect(hasActiveTimelineStreaming(afterStopMsgs)).toBe(false);
    expect(isComposerConvStreaming({
      convId: CONV_ID, streamState: streamStore.get(CONV_ID), presenceEntry: presenceStore.get(BOT_ID),
      activeBotStreamConvId: streamStore.getActiveConvIdForBot(BOT_ID),
    })).toBe(false);

    streamStore.ingestStreamDelta({
      event: 'turn_snapshot', reason: 'phase', conv_id: CONV_ID, bot_id: BOT_ID,
      turn_id: 3002, turn_uid: 'tu_3002', msg_id: 702, conv_seq: 31, phase: 'streaming', active: true,
    });
    chatStore.applyStreamingTool({
      convId: CONV_ID, msgId: 702, convSeq: 31, turnId: 3002, turnUid: 'tu_3002', botId: BOT_ID,
      tool: { id: 'tool_idle_2', name: 'edit_file', status: 'running', summary: 'x.ts' }, blockSeq: 1, now: 3100,
    });
    expect(countStreamingRows(CONV_ID)).toBe(1);

    streamStore.reconcileBotNotBusy(BOT_ID, CONV_ID, 'IDLE', true);
    expect(streamStore.byConv[CONV_ID]?.active).toBe(false);
    expect(countStreamingRows(CONV_ID)).toBe(0);
    const afterIdleMsgs = chatStore.getMessages(CONV_ID);
    expect(hasAnyStreamingMessage(afterIdleMsgs)).toBe(false);
    expect(hasActiveTimelineStreaming(afterIdleMsgs)).toBe(false);
    expect(isComposerConvStreaming({
      convId: CONV_ID, streamState: streamStore.get(CONV_ID), presenceEntry: presenceStore.get(BOT_ID),
      activeBotStreamConvId: streamStore.getActiveConvIdForBot(BOT_ID),
    })).toBe(false);

    streamStore.clearConv(CONV_ID);
    const orphan: ChatMessage = {
      id: 703, convId: CONV_ID, convSeq: 32, senderRole: 'assistant', senderBotId: BOT_ID, senderName: 'Bot',
      content: '孤儿流式消息', queueState: 'SENT', status: 'SENT', msgStatus: 'streaming', createdAtMs: 3200,
      toolSteps: [{ id: 'orphan_t', name: 'grep', status: 'running', summary: 'foo' }],
    };
    chatStore.upsertMessage(orphan);
    expect(countStreamingRows(CONV_ID)).toBe(1);
    streamStore.finishConv(CONV_ID, { cancelled: true });
    expect(countStreamingRows(CONV_ID)).toBe(0);
    expect(hasActiveTimelineStreaming(chatStore.getMessages(CONV_ID))).toBe(false);
  });

  it('negative/boundary: preserves a fresh optimistic send placeholder on transient IDLE presence until real turn starts', () => {
    streamStore.beginOptimisticSend(CONV_ID, { botId: BOT_ID });
    expect(streamStore.byConv[CONV_ID]?.active).toBe(true);
    expect(streamStore.byConv[CONV_ID]?.optimistic).toBe(true);
    expect(countStreamingRows(CONV_ID)).toBe(1);

    streamStore.reconcileBotNotBusy(BOT_ID, CONV_ID, 'IDLE', false);
    expect(streamStore.byConv[CONV_ID]?.active).toBe(true);
    expect(countStreamingRows(CONV_ID)).toBe(1);

    streamStore.reconcileBotNotBusy(BOT_ID, CONV_ID, 'ERROR', false);
    expect(streamStore.byConv[CONV_ID]?.active).toBe(false);
    expect(countStreamingRows(CONV_ID)).toBe(0);
  });

  it('addendum (conv_id=452 DB proof): removes empty id>0 steer-replaced streaming row & honors replaced_msg_id on TOPIC_MSG and TOPIC_TURN_STREAM pushes', () => {
    chatStore.upsertMessage({
      id: 2434, convId: CONV_ID, convSeq: 2434, senderRole: 'user', senderName: '我',
      content: '第一条需求', queueState: 'DISPATCHED', status: 'DISPATCHED', msgStatus: 'done', createdAtMs: 5000,
    });
    chatStore.ensureStreamingMessage({
      convId: CONV_ID, msgId: 2435, convSeq: 2435, turnId: 5000, turnUid: 'tu_5000', botId: BOT_ID, now: 5010,
    });
    expect(countStreamingRows(CONV_ID)).toBe(1);
    expect(chatStore.getMessages(CONV_ID).some((m) => m.id === 2435)).toBe(true);

    chatStore.upsertMessage({
      id: 2436, convId: CONV_ID, convSeq: 2436, senderRole: 'user', senderName: '我',
      content: '插队补充要求', queueState: 'DISPATCHED', status: 'DISPATCHED', steered: true,
      actualDeliveryMode: 'steered', msgStatus: 'done', createdAtMs: 5020,
    });

    chatStore.ensureStreamingMessage({
      convId: CONV_ID, msgId: 2437, convSeq: 2437, turnId: 5000, turnUid: 'tu_5000', botId: BOT_ID, now: 5030,
    });
    expect(countStreamingRows(CONV_ID)).toBe(1);
    const msgsAfterReplace = chatStore.getMessages(CONV_ID);
    expect(msgsAfterReplace.find((m) => m.id === 2435)).toBeUndefined();
    expect(msgsAfterReplace.find((m) => m.id === 2437)?.msgStatus).toBe('streaming');

    chatStore.ingestMessagePush({ event: 'msg_deleted', conv_id: CONV_ID, msg_id: 2435 });
    expect(countStreamingRows(CONV_ID)).toBe(1);
    expect(chatStore.getMessages(CONV_ID).find((m) => m.id === 2437)?.msgStatus).toBe('streaming');

    // BE BF-1186 replaced_msg_id on TOPIC_MSG (msg.streaming_created / turn.finish) removes old row even without msg_deleted
    chatStore.ingestMessagePush({
      event: 'msg.streaming_created', conv_id: CONV_ID, msg_id: 2438, conv_seq: 2438,
      sender_type: 'assistant', sender_bot_id: BOT_ID, turn_id: 5000, turn_uid: 'tu_5000',
      msg_status: 'streaming', replaced_msg_id: 2437,
    });
    expect(chatStore.getMessages(CONV_ID).find((m) => m.id === 2437)).toBeUndefined();
    expect(chatStore.getMessages(CONV_ID).find((m) => m.id === 2438)?.msgStatus).toBe('streaming');
    expect(countStreamingRows(CONV_ID)).toBe(1);

    // BE BF-1186 replaced_msg_id on TOPIC_TURN_STREAM (turn.finish) removes replaced row & converges active state
    streamStore.ingestStreamDelta({
      event: 'turn_snapshot', reason: 'terminal', phase: 'done', conv_id: CONV_ID, bot_id: BOT_ID,
      turn_id: 5000, turn_uid: 'tu_5000', terminal_msg_id: 2439, conv_seq: 2439, replaced_msg_id: 2438,
    });
    expect(chatStore.getMessages(CONV_ID).find((m) => m.id === 2438)).toBeUndefined();
    expect(countStreamingRows(CONV_ID)).toBe(0);
    expect(streamStore.byConv[CONV_ID]?.active).toBe(false);
  });
});

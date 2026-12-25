import { beforeEach, describe, expect, it, vi } from 'vitest';
import {
  formatDynamicToolStepTitle,
  looksLikeRawToolOutput,
  mergeToolStepUpdate,
} from '../lib/tool-step-title';
import { chatStore, type ChatMessage } from '../stores/chat.svelte';
import { findExistingMessageForPush } from '../stores/chat_conv_ops';
import {
  hasConflictingPositiveIds,
  isSameOrderedMessage,
  normalizeSendMessageAck,
  projectQueuedMessages,
} from '../stores/chat_ordered_pipe';
import { dispatchChatMessagePush, type ChatMessagePushHost } from '../stores/chat_push_ops';
import { mergeHistoryWithLiveStreamingInList } from '../stores/chat_stream_merge';
import { applyStreamingToolToList } from '../stores/chat_stream_sink';
import { streamStore, type TurnStreamState } from '../stores/stream.svelte';
import { appendBlockEvent } from '../stores/stream_blocks';
import { applyImmediatePayloadToState } from '../stores/stream_event_apply';
import { buildBotPerspectiveMessages } from '../view/chat/bot-perspective';
import { buildConvTimeline } from '../view/chat/chat-timeline-merge';
import { classifyToolStep, normalizeRawToolSteps } from '../view/chat/turn-process-model';
import { buildDynamicTaskState } from '../view/workbench/bot-dynamic-model';

function makeMsg(overrides: Partial<ChatMessage> & { id: number; convSeq: number }): ChatMessage {
  return {
    id: overrides.id,
    convId: overrides.convId ?? 98343,
    convSeq: overrides.convSeq,
    senderRole: overrides.senderRole ?? 'user',
    senderBotId: overrides.senderBotId,
    senderName: overrides.senderName ?? (overrides.senderRole === 'assistant' ? 'Bot' : 'Owner'),
    content: overrides.content ?? '',
    status: overrides.status ?? 'DISPATCHED',
    queueState: overrides.queueState ?? overrides.status ?? 'DISPATCHED',
    msgStatus: overrides.msgStatus ?? 'done',
    steered: overrides.steered,
    fedTurnId: overrides.fedTurnId,
    turnId: overrides.turnId,
    turnUid: overrides.turnUid,
    msgUid: overrides.msgUid,
    clientMsgId: overrides.clientMsgId,
    isSegment: overrides.isSegment,
    thinking: overrides.thinking,
    toolSteps: overrides.toolSteps,
    blocks: overrides.blocks,
    errorMessage: overrides.errorMessage,
    createdAtMs: overrides.createdAtMs ?? 1_700_000_000_000 + overrides.convSeq * 1000,
  };
}

function makeActiveStream(overrides?: Partial<TurnStreamState>): TurnStreamState {
  return {
    turnId: 1379,
    turnUid: 'turn_1379',
    convId: 98343,
    botId: 42,
    activeMsgId: 1282128,
    activeConvSeq: 1229,
    active: true,
    phase: 'thinking',
    phaseLabel: '',
    startedAtMs: 1_700_000_000_000,
    plan: [],
    contextUsed: 0,
    contextSize: 0,
    contextRatio: 0,
    ttftMs: 0,
    tps: 0,
    cacheHitRate: 0,
    ...overrides,
  };
}

describe('BF-653 (P0 Steer Order & Segment Isolation) + BF-654 (P1 Tool Step Title Sanitization)', () => {
  beforeEach(() => {
    chatStore.messagesByConv = {};
    streamStore.clearConv(98343);
    streamStore.clearConv(98344);
  });

  it('BF-653-T1: single-conv & multi-conv buildConvTimeline + buildBotPerspectiveMessages anchor active streaming row BELOW steered user bubble', () => {
    const msgs: ChatMessage[] = [
      makeMsg({ id: 1282127, convSeq: 1228, senderRole: 'user', content: '先查一下状态' }),
      makeMsg({
        id: 1282128,
        convSeq: 1229,
        senderRole: 'assistant',
        senderBotId: 42,
        msgStatus: 'streaming',
        turnId: 1379,
        turnUid: 'turn_1379',
        thinking: '正在检查…',
      }),
      makeMsg({
        id: 1282132,
        convSeq: 1230,
        senderRole: 'user',
        content: '出现异常了。',
        steered: true,
        queueState: 'DISPATCHED',
        status: 'DISPATCHED',
      }),
    ];
    const active = makeActiveStream();

    const timeline = buildConvTimeline(msgs, active);
    expect(timeline.map((m) => m.id)).toEqual([1282127, 1282132, 1282128]);

    // Single-conv bot perspective preserves steered anchoring directly
    chatStore.messagesByConv = { 98343: msgs };
    streamStore.byConv = { 98343: active };
    const conv98343 = {
      id: 98343,
      projId: 1,
      title: 'DM',
      memberBotIds: [42],
      isGroup: false,
      dissolved: false,
      unreadCount: 0,
    };
    const singlePersp = buildBotPerspectiveMessages([conv98343], 42);
    expect(singlePersp.map((m) => m.id)).toEqual([1282127, 1282132, 1282128]);

    // Multi-conv bot perspective preserves intra-conv steered order without reverting to convSeq sort
    const otherMsg = makeMsg({
      id: 9001,
      convId: 98344,
      convSeq: 1,
      senderRole: 'user',
      content: '另一会话',
      createdAtMs: 1_700_000_000_100,
    });
    chatStore.messagesByConv = { 98343: msgs, 98344: [otherMsg] };
    const conv98344 = { ...conv98343, id: 98344, title: 'Other' };
    const multiPersp = buildBotPerspectiveMessages([conv98343, conv98344], 42);
    const in98343 = multiPersp.filter((m) => m.convId === 98343).map((m) => m.id);
    expect(in98343).toEqual([1282127, 1282132, 1282128]);
  });

  it('BF-653-T2: QUEUED user message stays BELOW active streaming bubble, turnId=0/empty turnUid never false-anchor, and empty completed segment is filtered', () => {
    const msgs: ChatMessage[] = [
      makeMsg({ id: 100, convSeq: 1, senderRole: 'user', content: '历史消息', queueState: 'DISPATCHED', fedTurnId: 0 }),
      makeMsg({ id: 101, convSeq: 2, senderRole: 'assistant', isSegment: true, msgStatus: 'done', content: '' }),
      makeMsg({ id: 102, convSeq: 3, senderRole: 'assistant', senderBotId: 42, msgStatus: 'streaming', turnId: 0, thinking: '思考中' }),
      makeMsg({ id: 103, convSeq: 4, senderRole: 'user', content: '老的 DISPATCHED 但无 turnId', queueState: 'DISPATCHED', fedTurnId: 0 }),
      makeMsg({ id: 104, convSeq: 5, senderRole: 'user', content: '排队消息', queueState: 'QUEUED', status: 'QUEUED', steered: false }),
    ];
    const activeNoTurn = makeActiveStream({ turnId: 0, turnUid: '', activeMsgId: 102, activeConvSeq: 3 });

    const timeline = buildConvTimeline(msgs, activeNoTurn);
    // Empty completed segment 101 filtered out; 102 NOT re-anchored past 103 (0===0 guarded);
    // BF-661-FE: QUEUED 104 excluded from main timeline and retained solely in ChatOfflinePendingBar.
    expect(timeline.map((m) => m.id)).toEqual([100, 102, 103]);
    expect(projectQueuedMessages(msgs).map((m) => m.id)).toEqual([104]);

    // When steered user exists AND queued user follows, streaming row anchors below steered user while queued stays in pending bar
    const msgs2: ChatMessage[] = [
      makeMsg({ id: 201, convSeq: 1, senderRole: 'assistant', senderBotId: 42, msgStatus: 'streaming', turnId: 50, turnUid: 't50' }),
      makeMsg({ id: 202, convSeq: 2, senderRole: 'user', content: '插队', steered: true, queueState: 'DISPATCHED' }),
      makeMsg({ id: 203, convSeq: 3, senderRole: 'user', content: '后续排队', steered: false, queueState: 'QUEUED', status: 'QUEUED' }),
    ];
    const t2 = buildConvTimeline(msgs2, makeActiveStream({ turnId: 50, turnUid: 't50', activeMsgId: 201, activeConvSeq: 1 }));
    expect(t2.map((m) => m.id)).toEqual([202, 201]);
    expect(projectQueuedMessages(msgs2).map((m) => m.id)).toEqual([203]);
  });

  it('BF-653-T3: all 4 convSeq matchers reject different positive id collisions while preserving id<=0 -> realId>0 optimistic reconciliation', () => {
    expect(hasConflictingPositiveIds(10, 11)).toBe(true);
    expect(hasConflictingPositiveIds(0, 11)).toBe(false);
    expect(hasConflictingPositiveIds(10, 10)).toBe(false);

    const a = makeMsg({ id: 10, convSeq: 5, content: 'old row' });
    const b = makeMsg({ id: 11, convSeq: 5, content: 'new row' });
    const opt = makeMsg({ id: 0, convSeq: 5, clientMsgId: 'c1', content: 'opt' });

    // 1. isSameOrderedMessage
    expect(isSameOrderedMessage(a, b)).toBe(false);
    expect(isSameOrderedMessage(opt, b)).toBe(true);

    // 2. findExistingMessageForPush
    expect(findExistingMessageForPush([a], { id: 11, conv_seq: 5 }, 11, 5)).toBeUndefined();
    expect(findExistingMessageForPush([opt], { id: 11, conv_seq: 5, client_msg_id: 'c1' }, 11, 5)).toBe(opt);

    // 3. normalizeSendMessageAck
    const ackDiff = normalizeSendMessageAck({
      convId: 98343,
      trimmed: 'hi',
      clientMsgId: 'c_new',
      existingList: [a],
      activeStream: null,
      res: { id: 11, conv_seq: 5 },
    });
    expect(ackDiff.sent.id).toBe(11);
    expect(ackDiff.sent.content).toBe('hi');

    const ackOpt = normalizeSendMessageAck({
      convId: 98343,
      trimmed: 'opt',
      clientMsgId: 'c1',
      existingList: [opt],
      activeStream: null,
      res: { id: 11, conv_seq: 5 },
    });
    expect(ackOpt.sent.id).toBe(11);

    // 4. mergeHistoryWithLiveStreamingInList
    const livePrev = makeMsg({ id: 10, convSeq: 5, senderRole: 'assistant', msgStatus: 'streaming', content: 'live10', turnId: 99 });
    const fetchedOther = makeMsg({ id: 11, convSeq: 5, senderRole: 'assistant', msgStatus: 'done', content: 'done11', turnId: 98 });
    const merged = mergeHistoryWithLiveStreamingInList(
      [livePrev],
      [fetchedOther],
      { active: true, turnId: 99, activeMsgId: 10 },
    );
    expect(merged.map((m) => m.id).sort((x, y) => x - y)).toEqual([10, 11]);
  });

  it('BF-653-T4: msg_deleted unbinds streamStore preventing resurrection, msg.streaming_created clears placeholder & binds, and 2+ steer segment resets never reuse old conv_seq or duplicate bubbles', () => {
    // 1) msg_deleted unbinds activeMsgId so subsequent msg_id=0 chunks do NOT resurrect deleted row
    streamStore.ensureStreamingStateForMsg(98343, 500, 77, 42, 10, 'mu_500', 'tu_77');
    chatStore.upsertMessage(
      makeMsg({ id: 500, convSeq: 10, senderRole: 'assistant', senderBotId: 42, msgStatus: 'streaming', turnId: 77, turnUid: 'tu_77' }),
    );
    const removeOptSpy = vi.fn((cid: number) => chatStore.removeOptimisticPlaceholder(cid));
    const host: ChatMessagePushHost = {
      scheduleSyncReload: vi.fn(),
      ingestSlashCommandsPush: () => false,
      getMessages: (cid) => chatStore.getMessages(cid),
      removeMessage: (cid, mid) => chatStore.removeMessage(cid, mid),
      removeOptimisticPlaceholder: removeOptSpy,
      upsertMessage: (msg, opts) => chatStore.upsertMessage(msg, opts),
      applyDispatchedBatch: vi.fn(),
      hasPendingSend: () => false,
      reloadHistory: vi.fn(),
    };

    dispatchChatMessagePush({ event: 'msg_deleted', conv_id: 98343, msg_id: 500 }, host);
    expect(chatStore.getMessages(98343).some((m) => m.id === 500)).toBe(false);
    expect(streamStore.getHot(98343)?.activeMsgId).toBe(0);
    expect(streamStore.getHot(98343)?.activeConvSeq).toBe(0);

    // Pushing a msg_id=0 delta after msg_deleted must NOT recreate id=500
    streamStore.ingestStreamDelta({ conv_id: 98343, turn_id: 77, turn_uid: 'tu_77', bot_id: 42, msg_id: 0, kind: 'text', delta: '新内容' });
    expect(chatStore.getMessages(98343).some((m) => m.id === 500)).toBe(false);

    // 2) msg.streaming_created clears {id:0} placeholder and binds new msgId/convSeq
    dispatchChatMessagePush(
      {
        event: 'msg.streaming_created',
        conv_id: 98343,
        id: 505,
        conv_seq: 12,
        turn_id: 77,
        turn_uid: 'tu_77',
        sender_bot_id: 42,
        status: 'streaming',
      },
      host,
    );
    expect(removeOptSpy).toHaveBeenCalledWith(98343);
    expect(streamStore.getHot(98343)?.activeMsgId).toBe(505);
    expect(streamStore.getHot(98343)?.activeConvSeq).toBe(12);
    expect(chatStore.getMessages(98343).filter((m) => m.id <= 0 && m.msgStatus === 'streaming')).toHaveLength(0);

    // 3) turn_segment_reset NEVER reads payload.conv_seq as nextConvSeq; flushed_kind='empty_discarded' removes prevMsgId; 2+ steers yield 0 duplicate placeholders
    const curState = makeActiveStream({ turnId: 77, turnUid: 'tu_77', activeMsgId: 505, activeConvSeq: 12 });
    const resetRes = applyImmediatePayloadToState(
      curState,
      {
        kind: 'turn_segment_reset',
        msg_id: 505,
        conv_seq: 12, // pre-steer conv_seq: MUST NOT leak into activeConvSeq!
        next_msg_id: 0,
        flushed_kind: 'empty_discarded',
      },
      Date.now(),
      1,
    );
    expect(resetRes.next.activeConvSeq).toBe(0);
    expect(resetRes.chatAction?.type).toBe('segment_finalize');
    if (resetRes.chatAction?.type === 'segment_finalize') {
      expect(resetRes.chatAction.nextConvSeq).toBe(0);
      expect(resetRes.chatAction.flushedKind).toBe('empty_discarded');
    }

    // Run 2 consecutive steers through streamStore and confirm empty_discarded removes 505 & no duplicate placeholders appear
    streamStore.ingestStreamDelta({
      conv_id: 98343,
      turn_id: 77,
      turn_uid: 'tu_77',
      bot_id: 42,
      kind: 'turn_segment_reset',
      msg_id: 505,
      conv_seq: 12,
      next_msg_id: 0,
      flushed_kind: 'empty_discarded',
    });
    expect(chatStore.getMessages(98343).some((m) => m.id === 505)).toBe(false);
    expect(chatStore.getMessages(98343).filter((m) => m.msgStatus === 'streaming')).toHaveLength(1);

    // Second consecutive steer (with next_msg_id=509, next_conv_seq=15)
    streamStore.ingestStreamDelta({
      conv_id: 98343,
      turn_id: 77,
      turn_uid: 'tu_77',
      bot_id: 42,
      kind: 'turn_segment_reset',
      msg_id: 508,
      conv_seq: 14,
      next_msg_id: 509,
      next_conv_seq: 15,
    });
    expect(streamStore.getHot(98343)?.activeMsgId).toBe(509);
    expect(streamStore.getHot(98343)?.activeConvSeq).toBe(15);
    expect(chatStore.getMessages(98343).filter((m) => m.id <= 0 && m.msgStatus === 'streaming')).toHaveLength(0);
  });

  it('BF-654-T1: looksLikeRawToolOutput catches raw JSON & stdout without false-positives on [MCP]/[git] bracket tags', () => {
    expect(looksLikeRawToolOutput('{"items":[{"id":1}]}')).toBe(true);
    expect(looksLikeRawToolOutput('[{"id":1}]')).toBe(true);
    expect(looksLikeRawToolOutput('Showing lines 1-1 of 1\n{"ok":true}')).toBe(true);
    expect(looksLikeRawToolOutput('Command exited with code 0\noutput')).toBe(true);
    // Legitimate bracket tags MUST NOT be classified as raw JSON arrays
    expect(looksLikeRawToolOutput('[MCP] list_convs')).toBe(false);
    expect(looksLikeRawToolOutput('[git] status')).toBe(false);
    expect(looksLikeRawToolOutput('[shell] ls -la')).toBe(false);

    // Dirty fallback labels
    expect(formatDynamicToolStepTitle({ summary: 'Showing lines 1-50 of 200' })).toBe('读取文件');
    expect(formatDynamicToolStepTitle({ name: 'Command exited with code 0' })).toBe('执行命令');
    expect(formatDynamicToolStepTitle({ name: '{"items":[]}' })).toBe('工具调用');
    expect(formatDynamicToolStepTitle({ name: '[MCP] list_convs' })).toBe('[MCP] list_convs');
  });

  it('BF-654-T2: toolSteps, msg.blocks, TurnProcessPanel, and bot-dynamic-model preserve tool name and leak zero raw stdout/JSON', () => {
    // 1) mergeToolStepUpdate + applyStreamingToolToList (toolSteps + blocks dual channel)
    const startTool = { id: 't1', name: 'read_file', status: 'running' as const, summary: 'src/app.ts' };
    const dirtyDone = {
      id: 't1',
      name: 'Showing lines 1-1 of 1\n{"secret":false}',
      status: 'done' as const,
      summary: 'Showing lines 1-1 of 1\n{"secret":false}',
    };
    const merged = mergeToolStepUpdate(startTool, dirtyDone);
    expect(merged.name).toBe('read_file');
    expect(merged.summary).toBe('src/app.ts');

    let list = applyStreamingToolToList([], {
      convId: 98343,
      msgId: 700,
      convSeq: 20,
      turnId: 80,
      botId: 42,
      tool: startTool,
    });
    list = applyStreamingToolToList(list, {
      convId: 98343,
      msgId: 700,
      convSeq: 20,
      turnId: 80,
      botId: 42,
      tool: dirtyDone,
    });
    expect(list[0]!.toolSteps?.[0]?.name).toBe('read_file');
    expect(list[0]!.blocks?.find((b) => b.kind === 'tool')?.name).toBe('read_file');
    expect(JSON.stringify(list[0]!.blocks)).not.toContain('Showing lines');

    // 2) Direct appendBlockEvent also preserves tool name
    const b1 = appendBlockEvent([], { kind: 'tool', tool: startTool }).blocks;
    const b2 = appendBlockEvent(b1, { kind: 'tool', tool: dirtyDone }).blocks;
    expect(b2[0]?.name).toBe('read_file');
    expect(b2[0]?.summary).toBe('src/app.ts');

    // 3) normalizeRawToolSteps preserves clean name for classifyToolStep and strips raw stdout
    const normalizedClean = normalizeRawToolSteps([
      { id: 'c1', name: 'read_file', summary: 'src/view/App.svelte', status: 'done' },
      { id: 'c2', name: 'Showing lines 1-1 of 1', summary: '{"items":[1,2]}', status: 'done' },
    ]);
    expect(normalizedClean[0]!.title).toBe('read_file: src/view/App.svelte');
    expect(classifyToolStep(normalizedClean[0]!).category).toBe('read_file');
    expect(normalizedClean[1]!.title).toBe('读取文件');
    expect(normalizedClean[1]!.title).not.toContain('Showing lines');
    expect(normalizedClean[1]!.title).not.toContain('{');

    // 4) buildBotDynamicModel sanitizes turnSteps + currentTask.title + currentTask.detail
    const liveMsg = makeMsg({
      id: 701,
      convSeq: 21,
      senderRole: 'assistant',
      senderBotId: 42,
      msgStatus: 'streaming',
      turnId: 80,
      toolSteps: [
        {
          id: 'step1',
          name: 'Showing lines 1-1 of 1\n{"raw":true}',
          status: 'running',
          summary: '{"items":[{"k":"v"}]}',
        },
        {
          id: 'step2',
          name: 'botflow_chat_list_convs',
          status: 'done',
          summary: '{"items":[{"id":1}]}',
        },
      ],
    });
    const dyn = buildDynamicTaskState({
      bot: { id: 42, projId: 1, name: 'Coder', role: 'dev', harness: 'agy', model: 'm', status: 'online' } as never,
      projId: 1,
      isBusy: true,
      conversations: [{ id: 98343, projId: 1, title: 'DM', memberBotIds: [42], isGroup: false, dissolved: false, unreadCount: 0 }],
      formalTasks: [],
      pendingTodos: [],
      activeStreams: [makeActiveStream({ turnId: 80, activeMsgId: 701 })],
      listMsgsByConv: (cid: number) => (cid === 98343 ? [liveMsg] : []),
    });
    expect(dyn.turnSteps.map((s) => s.title)).toEqual(['读取文件', 'botflow_chat_list_convs']);
    expect(dyn.currentTask?.title).not.toContain('Showing lines');
    expect(dyn.currentTask?.title).not.toContain('{');
    if (dyn.currentTask?.detail) {
      expect(dyn.currentTask.detail).not.toContain('Showing lines');
      expect(dyn.currentTask.detail).not.toContain('{');
    }
  });
});

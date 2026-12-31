import { fireEvent, render, screen } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import {
  hasMessagePayloadBody,
  normalizeChatMessage,
  type ChatMessage,
} from '../bindings/chat_normalizers';
import { resolveHistorySettlingAssistant } from '../bindings/chat_history';
import { resolveBotLastCompleted } from '../bindings/minute_clock.svelte';
import { applyTurnSnapshotToState } from '../bindings/stream_event_apply';
import type { TurnStreamState } from '../bindings/stream.svelte';
import { chatStore } from '../bindings/chat.svelte';
import MessageBubble from '../components/chat/MessageBubble.svelte';
import MessageMultiQuoteCard from '../components/chat/MessageMultiQuoteCard.svelte';
import {
  resolveMessageQuoteGroup,
  resolvePrevSemanticMsgId,
} from '../components/chat/message_quote_helpers';
import TurnTraceRow from '../components/chat/TurnTraceRow.svelte';
import { buildConvTimeline } from '../components/chat/chat_timeline_merge';

describe('BF-554: turn_trace compact divider + key isolation + semantic neighbor + multi-quote 3-state card', () => {
  afterEach(() => {
    chatStore.messagesByConv = {};
  });

  it('TC-W4-554-L1-05: hasMessagePayloadBody accepts turn_trace, out-of-order WS keeps unique keys & live stream intact, minute_clock skips trace, TurnTraceRow expands details', async () => {
    // 1) hasMessagePayloadBody accepts bodyless turn_trace
    expect(hasMessagePayloadBody({ msg_kind: 'turn_trace', body_text: '' })).toBe(true);
    expect(hasMessagePayloadBody({ msgKind: 'turn_trace' })).toBe(true);

    const trace1 = normalizeChatMessage(
      {
        id: 201,
        conv_id: 50,
        conv_seq: 2,
        msg_kind: 'turn_trace',
        sender_type: 'bot',
        body_text: '',
        thinking_text: '先读取架构文件',
        thinking_ms: 1800,
        turn_id: 900,
        card_json: JSON.stringify({ segment: true, trace: true, step_count: 2, thinking_ms: 1800 }),
        blocks_json: JSON.stringify([
          { seq: 1, kind: 'thinking', text: '先读取架构文件' },
          { seq: 2, kind: 'tool', tool_id: 't1', name: 'read_file', status: 'done', summary: '04_w4_lld.md' },
        ]),
      },
      50,
    );
    expect(trace1.isTurnTrace).toBe(true);
    expect(trace1.traceStepCount).toBe(2);
    expect(trace1.traceThinkingMs).toBe(1800);

    // 2) Single-source precreated msg_id isolates turn_trace(201/203) from streaming reply(205)
    const activeStream: TurnStreamState = {
      convId: 50,
      turnId: 900,
      botId: 7,
      activeMsgId: 205,
      active: true,
      plan: [],
      contextUsed: 0,
      contextSize: 0,
      contextRatio: 0,
      ttftMs: 0,
      tps: 0,
      cacheHitRate: 0,
    };
    const u1: ChatMessage = {
      id: 200, convId: 50, convSeq: 1, senderRole: 'user', senderName: '我',
      content: '第一句 U1', status: 'DISPATCHED', fedTurnId: 900, createdAtMs: 1000,
    };
    const u2: ChatMessage = {
      id: 202, convId: 50, convSeq: 3, senderRole: 'user', senderName: '我',
      content: '第二句 U2', status: 'DISPATCHED', fedTurnId: 900, steered: true, createdAtMs: 2000,
    };
    const trace2 = normalizeChatMessage(
      {
        id: 203, conv_id: 50, conv_seq: 4, msg_kind: 'turn_trace', sender_type: 'bot',
        body_text: '', turn_id: 900, card_json: '{"segment":true,"trace":true,"step_count":1,"thinking_ms":900}',
      },
      50,
    );
    const u3: ChatMessage = {
      id: 204, convId: 50, convSeq: 5, senderRole: 'user', senderName: '我',
      content: '第三句 U3', status: 'DISPATCHED', fedTurnId: 900, steered: true, createdAtMs: 3000,
    };
    const liveReply = normalizeChatMessage(
      {
        id: 205, conv_id: 50, conv_seq: 6, sender_type: 'bot', bot_id: 7,
        body_text: '正在整合三项补充', thinking_text: '分析 U3 需求', status: 'streaming', turn_id: 900,
      },
      50,
    );

    const frameA = buildConvTimeline([u1, trace1, liveReply], activeStream);
    expect(frameA.map((m) => m.id)).toEqual([200, 201, 205]);
    expect(new Set(frameA.map((m) => m.key)).size).toBe(frameA.length);
    expect(frameA.find((m) => m.id === 201)?.key).toBe('msg:201');
    expect(frameA.find((m) => m.id === 205)?.key).toBe('msg:205');
    expect(frameA.find((m) => m.id === 205)?.streaming).toBe(true);

    const resetStream = applyTurnSnapshotToState(
      activeStream,
      { event: 'turn_snapshot', reason: 'segment_reset', turn_id: activeStream.turnId, flushed_msg_id: 201, next_msg_id: 205 },
      2500,
    ).next;
    const frameB = buildConvTimeline([u1, trace1, u2, trace2, u3, { ...liveReply, content: '最终汇总回复 M' }], resetStream);
    expect(frameB.map((m) => m.id)).toEqual([200, 201, 202, 203, 204, 205]);
    expect(new Set(frameB.map((m) => m.key)).size).toBe(frameB.length);
    expect(resolveHistorySettlingAssistant([u1, trace1], resetStream)).toBeUndefined();
    expect(resolveHistorySettlingAssistant([u1, trace1], { ...resetStream, finalMsgId: 201 })).toBeUndefined();

    // 3) minute_clock skips turn_trace (does not mark interrupted trace as pending review)
    const completed = resolveBotLastCompleted(
      { id: 7, dmConvId: 50, projId: 1 },
      [{ id: 50, projId: 1, title: 'DM', isGroup: false, dissolved: false, memberBotIds: [7] }],
      () => [u1, trace1],
      () => null,
    );
    expect(completed).toBeNull();

    // 4) TurnTraceRow renders compact single-line divider (no avatar, no copy/retry buttons), expands on click
    const view = render(TurnTraceRow, { msg: { ...trace1, key: '201' } });
    const toggle = screen.getByTestId('msg-turn-trace-toggle-201');
    expect(toggle.textContent).toContain('阶段过程');
    expect(toggle.textContent).toContain('2 个步骤');
    expect(toggle.textContent).toContain('1.8s');
    expect(screen.queryByTestId('msg-quick-copy-201')).toBeNull();
    expect(screen.queryByTestId('msg-turn-trace-detail-201')).toBeNull();

    await fireEvent.click(toggle);
    expect(screen.getByTestId('msg-turn-trace-detail-201')).toBeTruthy();
    view.unmount();
  });

  it('TC-W4-554-L1-06: resolvePrevSemanticMsgId skips turn_trace & multi-quote 3-state degradation (withdrawn/single/multi/unloaded)', async () => {
    const u1: ChatMessage = {
      id: 301, convId: 60, convSeq: 1, senderRole: 'user', senderName: '我',
      content: '第一条需求', status: 'DISPATCHED', createdAtMs: 1000,
    };
    const trace1: ChatMessage = {
      id: 302, convId: 60, convSeq: 2, msgKind: 'turn_trace', isTurnTrace: true,
      senderRole: 'assistant', senderName: 'Bot', content: '', status: 'SENT', createdAtMs: 1200,
    };
    const u2: ChatMessage = {
      id: 303, convId: 60, convSeq: 3, senderRole: 'user', senderName: '我',
      content: '第二条补充', status: 'DISPATCHED', createdAtMs: 1500,
    };
    const u3Withdrawn: ChatMessage = {
      id: 304, convId: 60, convSeq: 4, senderRole: 'user', senderName: '我',
      content: '已撤回的第三条', status: 'WITHDRAWN', createdAtMs: 1800,
    };
    const u4: ChatMessage = {
      id: 305, convId: 60, convSeq: 5, senderRole: 'user', senderName: '我',
      content: '第四条补充', status: 'DISPATCHED', createdAtMs: 2000,
    };

    // 1) Semantic neighbor skips turn_trace: U1 -> trace1 -> M(fed=[301]) hides redundant single quote
    const prevId = resolvePrevSemanticMsgId([u1, trace1, { id: 310, senderRole: 'assistant' }], 2);
    expect(prevId).toBe(301);
    expect(
      resolveMessageQuoteGroup({ senderRole: 'assistant', fedMsgIds: [301], replyToMsgId: 301 }, [u1, trace1], prevId),
    ).toEqual({ kind: 'none' });

    // 2) All withdrawn -> hidden
    expect(
      resolveMessageQuoteGroup({ senderRole: 'assistant', fedMsgIds: [304] }, [u3Withdrawn], undefined),
    ).toEqual({ kind: 'none' });

    // 3) 2 ids where 1 is WITHDRAWN -> degrades cleanly to single quote (non-adjacent)
    const singleDegraded = resolveMessageQuoteGroup(
      { senderRole: 'assistant', fedMsgIds: [301, 304] },
      [u1, u3Withdrawn, u4],
      305,
    );
    expect(singleDegraded.kind).toBe('single');
    if (singleDegraded.kind === 'single') {
      expect(singleDegraded.quote.msgId).toBe(301);
    }

    // 4) >=2 valid ids (including an unloaded history ID #999) -> compact MessageMultiQuoteCard
    const multi = resolveMessageQuoteGroup(
      { senderRole: 'assistant', fedMsgIds: [301, 303, 304, 999] },
      [u1, u2, u3Withdrawn],
      303,
    );
    expect(multi.kind).toBe('multi');
    if (multi.kind === 'multi') {
      expect(multi.quotes.map((q) => q.msgId)).toEqual([301, 303, 999]);
      expect(multi.quotes[2]?.unloaded).toBe(true);
      expect(multi.quotes[2]?.snippet).toContain('#999');

      const jumped: Array<{ id: number; unloaded?: boolean }> = [];
      const view = render(MessageMultiQuoteCard, {
        quotes: multi.quotes,
        testId: 'msg-multi-quote-400',
        onJumpToMessage: (id: number, unloaded?: boolean) => jumped.push({ id, unloaded }),
      });
      const toggle = screen.getByTestId('msg-multi-quote-400-toggle');
      expect(toggle.textContent).toContain('回复 3 条消息');
      expect(screen.queryByTestId('msg-multi-quote-400-list')).toBeNull();

      await fireEvent.click(toggle);
      expect(screen.getByTestId('msg-multi-quote-400-list')).toBeTruthy();

      await fireEvent.click(screen.getByTestId('msg-multi-quote-item-999'));
      expect(jumped).toEqual([{ id: 999, unloaded: true }]);
      view.unmount();
    }

    // 5) End-to-end inside MessageBubble with fedMsgIds
    chatStore.messagesByConv = { 60: [u1, u2] };
    const onJumpSpy = vi.fn();
    const bView = render(MessageBubble, {
      msg: {
        key: '401',
        id: 401,
        convId: 60,
        convSeq: 6,
        senderRole: 'assistant',
        senderName: 'Bot',
        content: '两条都已合并答复。',
        fedMsgIds: [301, 303],
        replyToMsgId: 301,
        status: 'SENT',
        createdAtMs: 2500,
      },
      prevMsgId: 303,
      onJumpToMessage: onJumpSpy,
    });
    expect(screen.getByTestId('msg-multi-quote-401')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('msg-multi-quote-401-toggle'));
    await fireEvent.click(screen.getByTestId('msg-multi-quote-item-301'));
    expect(onJumpSpy).toHaveBeenCalledWith(301, undefined);
    bView.unmount();
  });
});

import { cleanup, fireEvent, render } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { rpcClient } from '../rpc/client';
import { chatStore } from '../bindings/chat.svelte';
import { mergeMsgLifecycleStatus, normalizeChatMessage } from '../bindings/chat_normalizers';
import { ensureStreamingMessageInList, makeOptimisticStreamClientId } from '../bindings/chat_stream_merge';
import { streamStore } from '../bindings/stream.svelte';
import { buildConvTimeline, type ChatTimelineMsg } from '../components/chat/chat_timeline_merge';
import VirtualMessageList from '../components/chat/VirtualMessageList.svelte';
import { parseMarkdownBlocksIncremental } from '../components/common/markdown_blocks';
import SafeMarkdown from '../components/common/SafeMarkdown.svelte';
import { mockRpcTransport } from './test_harness';

function makeHistoryItems(count: number, startId = 1, streamingLast = false): ChatTimelineMsg[] {
  return Array.from({ length: count }, (_, i) => {
    const id = startId + i;
    const isLast = streamingLast && i === count - 1;
    return {
      key: `msg:${id}`,
      id,
      convId: 6230,
      convSeq: id,
      senderRole: i % 2 === 0 ? 'user' : 'assistant',
      senderBotId: i % 2 === 0 ? undefined : 1,
      senderName: i % 2 === 0 ? '我' : 'Bot',
      content: `history line #${id}`,
      status: 'SENT',
      queueState: 'SENT',
      msgStatus: isLast ? 'streaming' : 'done',
      streaming: isLast,
      createdAtMs: 1_700_000_000_000 + id * 1000,
    };
  });
}

describe('BF-623 Single-source streaming, anchor-item pinning & O(1) incremental Markdown', () => {
  afterEach(() => {
    cleanup();
    chatStore.messagesByConv = {};
    chatStore.queuedByConv = {};
    streamStore.clearConv(6230);
    streamStore.clearConv(6233);
    streamStore.clearConv(6234);
    vi.restoreAllMocks();
  });

  it('decouples queueState and msgStatus with terminal anti-regression guard', () => {
    const streamingMsg = normalizeChatMessage({
      id: 101,
      conv_id: 6230,
      conv_seq: 1,
      sender_role: 'assistant',
      content: 'partial',
      queue_state: 'SENT',
      status: 'streaming',
    });
    expect(streamingMsg.queueState).toBe('SENT');
    expect(streamingMsg.msgStatus).toBe('streaming');

    const queuedOffline = normalizeChatMessage({
      id: 102,
      conv_id: 6230,
      conv_seq: 2,
      sender_role: 'user',
      content: 'offline pending',
      queue_state: 'QUEUED',
      status: 'done',
    });
    expect(queuedOffline.queueState).toBe('QUEUED');
    expect(queuedOffline.status).toBe('QUEUED');
    expect(queuedOffline.msgStatus).toBe('done');

    // Terminal states NEVER regress back to streaming
    expect(mergeMsgLifecycleStatus('done', 'streaming')).toBe('done');
    expect(mergeMsgLifecycleStatus('aborted', 'streaming')).toBe('aborted');
    expect(mergeMsgLifecycleStatus('interrupted', 'streaming')).toBe('interrupted');
    expect(mergeMsgLifecycleStatus('error', 'streaming')).toBe('error');
    // Streaming progresses cleanly to any terminal state
    expect(mergeMsgLifecycleStatus('streaming', 'done')).toBe('done');
    expect(mergeMsgLifecycleStatus('streaming', 'aborted')).toBe('aborted');
    expect(mergeMsgLifecycleStatus('streaming', 'interrupted')).toBe('interrupted');
  });

  it('keeps permanent key msg:${id} across msg_created -> single-rAF delta -> done/aborted/msg_deleted with 0 duplicate bubbles', () => {
    const convId = 6230;
    const rafQueue: FrameRequestCallback[] = [];
    vi.stubGlobal('requestAnimationFrame', (cb: FrameRequestCallback) => {
      rafQueue.push(cb);
      return rafQueue.length;
    });
    vi.stubGlobal('cancelAnimationFrame', () => {});

    try {
      chatStore.ingestMessagePush({
        event: 'msg_created',
        conv_id: convId,
        msg: {
          id: 7001,
          conv_id: convId,
          conv_seq: 1,
          sender_role: 'assistant',
          sender_bot_id: 1,
          sender_name: 'Bot',
          content: '',
          status: 'streaming',
          queue_state: 'SENT',
          turn_id: 55,
          created_at: 1000,
        },
      });

      // #23308 I-2 + BF-623: First delta after idle flushes synchronously (0ms leading-edge),
      // while subsequent deltas within the 16ms frame window coalesce into a single rAF commit.
      streamStore.enqueueStreamDelta({ conv_id: convId, turn_id: 55, msg_id: 7001, bot_id: 1, kind: 'text', delta: 'Hello ' });
      expect(chatStore.getMessages(convId)[0]?.content).toBe('Hello ');
      streamStore.enqueueStreamDelta({ conv_id: convId, turn_id: 55, msg_id: 7001, bot_id: 1, kind: 'text', delta: 'World' });
      expect(rafQueue.length).toBe(1);
      expect(chatStore.getMessages(convId)[0]?.content).toBe('Hello ');

      rafQueue.shift()!(performance.now());
      const midTimeline = buildConvTimeline(chatStore.getMessages(convId), streamStore.get(convId));
      expect(midTimeline).toHaveLength(1);
      expect(midTimeline[0]?.key).toBe('msg:7001');
      expect(midTimeline[0]?.content).toBe('Hello World');
      expect(midTimeline[0]?.streaming).toBe(true);

      // Final done event preserves exact same key and prevents stale streaming regression
      streamStore.ingestStreamDelta({ conv_id: convId, turn_id: 55, msg_id: 7001, bot_id: 1, kind: 'done' });
      const doneTimeline = buildConvTimeline(chatStore.getMessages(convId), streamStore.get(convId));
      expect(doneTimeline).toHaveLength(1);
      expect(doneTimeline[0]?.key).toBe('msg:7001');
      expect(doneTimeline[0]?.streaming).toBe(false);
      expect(doneTimeline[0]?.msgStatus).toBe('done');

      // Late stale msg_created(streaming) cannot regress done message back to streaming
      chatStore.ingestMessagePush({
        event: 'msg_created',
        conv_id: convId,
        msg: {
          id: 7001,
          conv_id: convId,
          conv_seq: 1,
          sender_role: 'assistant',
          content: 'Hello World',
          status: 'streaming',
          queue_state: 'SENT',
          turn_id: 55,
        },
      });
      expect(chatStore.getMessages(convId)[0]?.msgStatus).toBe('done');

      // msg_deleted removes empty aborted placeholder cleanly
      chatStore.ingestMessagePush({
        event: 'msg_created',
        conv_id: convId,
        msg: {
          id: 7002,
          conv_id: convId,
          conv_seq: 2,
          sender_role: 'assistant',
          content: '',
          status: 'streaming',
          queue_state: 'SENT',
          turn_id: 56,
        },
      });
      expect(chatStore.getMessages(convId)).toHaveLength(2);
      chatStore.ingestMessagePush({ event: 'msg_deleted', conv_id: convId, msg_id: 7002 });
      expect(chatStore.getMessages(convId).map((m) => m.id)).toEqual([7001]);
    } finally {
      vi.unstubAllGlobals();
    }
  });

  it('80-item history: 0ms zero-threshold upward scroll unpins immediately, anchor drift <= 1px under streaming growth & history prepend, repins only at bottom <= 16px', async () => {
    const origRO = globalThis.ResizeObserver;
    vi.stubGlobal(
      'ResizeObserver',
      class NoopRO {
        observe() {}
        unobserve() {}
        disconnect() {}
      },
    );
    const origRect = HTMLElement.prototype.getBoundingClientRect;

    let items = makeHistoryItems(80, 100, true);
    const heightByKey = new Map<string, number>();
    for (const item of items) heightByKey.set(item.key, 120);
    let scrollTopVal = 0;

    const getDomRowTop = (rowEl: HTMLElement): number => {
      const parent = rowEl.parentElement;
      if (!parent) return 0;
      let y = 0;
      for (const child of Array.from(parent.children)) {
        if (child === rowEl) break;
        const k = child.getAttribute('data-msg-key') ?? '';
        y += heightByKey.get(k) ?? 120;
      }
      return y;
    };
    const getTotalH = (): number => {
      let y = 0;
      for (const item of items) y += heightByKey.get(item.key) ?? 120;
      return y;
    };

    HTMLElement.prototype.getBoundingClientRect = function mockRect(this: HTMLElement): DOMRect {
      if (this.classList.contains('bf-virtual-list')) {
        return { x: 0, y: 0, top: 0, left: 0, width: 640, height: 600, right: 640, bottom: 600, toJSON: () => ({}) } as DOMRect;
      }
      if (this.classList.contains('bf-flow-row')) {
        const key = this.getAttribute('data-msg-key') ?? '';
        const h = heightByKey.get(key) ?? 120;
        const top = getDomRowTop(this) - scrollTopVal;
        return { x: 0, y: top, top, left: 0, width: 640, height: h, right: 640, bottom: top + h, toJSON: () => ({}) } as DOMRect;
      }
      return origRect.call(this);
    };

    try {
      const view = render(VirtualMessageList, { items, listKey: 'conv:6230', viewportHeight: 600 });
      const listEl = view.container.querySelector('.bf-virtual-list') as HTMLDivElement;
      const comp = view.component as unknown as { isPinned: () => boolean; scrollToBottom: (force?: boolean) => void };
      Object.defineProperty(listEl, 'clientHeight', { value: 600, configurable: true });
      Object.defineProperty(listEl, 'scrollHeight', { get: getTotalH, configurable: true });
      Object.defineProperty(listEl, 'scrollTop', {
        get: () => scrollTopVal,
        set: (v: number) => {
          const maxTop = Math.max(0, getTotalH() - 600);
          scrollTopVal = Math.max(0, Math.min(Number(v) || 0, maxTop));
        },
        configurable: true,
      });

      await tick();
      expect(listEl.getAttribute('data-layout')).toBe('flow');
      expect(comp.isPinned()).toBe(true);

      // Settled rows carry .is-settled (content-visibility: auto); streaming tail does not
      // Old expectation: checked msg:100 when all 80 rows were mounted; Phase-2 windowed virtualization mounts tail <=25 rows (msg:155..179).
      const settledRow = view.container.querySelector('.bf-flow-row[data-msg-key="msg:160"]');
      const streamingRow = view.container.querySelector('.bf-flow-row[data-msg-key="msg:179"]');
      expect(settledRow?.classList.contains('is-settled')).toBe(true);
      expect(streamingRow?.classList.contains('is-settled')).toBe(false);

      // 0ms zero-threshold unpin: single 1px upward wheel immediately detaches
      scrollTopVal = Math.max(0, getTotalH() - 600 - 300);
      await fireEvent.wheel(listEl, { deltaY: -1 });
      expect(comp.isPinned()).toBe(false);
      expect(listEl.getAttribute('data-pinned')).toBe('false');

      // Record top-visible anchor before streaming growth + history prepend
      const anchorKey = 'msg:172';
      const anchorElBefore = view.container.querySelector(`.bf-flow-row[data-msg-key="${anchorKey}"]`) as HTMLElement;
      const anchorTopBefore = anchorElBefore.getBoundingClientRect().top;

      // 1) Streaming tail grows by 480px while user is reading history -> anchor drift <= 1px, never pulled to bottom
      heightByKey.set('msg:179', 600);
      items = items.map((m) => (m.key === 'msg:179' ? { ...m, content: `${m.content}\n${'stream '.repeat(40)}` } : m));
      await view.rerender({ items, listKey: 'conv:6230', viewportHeight: 600 });
      await tick();
      expect(comp.isPinned()).toBe(false);
      expect(Math.abs(anchorElBefore.getBoundingClientRect().top - anchorTopBefore)).toBeLessThanOrEqual(1);

      // 2) Prepend 20 older history items (+2400px above viewport) -> Anchor-Item Pinning compensates scrollTop so drift <= 1px
      const older20 = makeHistoryItems(20, 1, false);
      for (const item of older20) heightByKey.set(item.key, 120);
      items = [...older20, ...items];
      await view.rerender({ items, listKey: 'conv:6230', viewportHeight: 600 });
      await tick();
      expect(comp.isPinned()).toBe(false);
      const anchorElAfterPrepend = view.container.querySelector(`.bf-flow-row[data-msg-key="${anchorKey}"]`) as HTMLElement;
      expect(Math.abs(anchorElAfterPrepend.getBoundingClientRect().top - anchorTopBefore)).toBeLessThanOrEqual(1);

      // 3) Keyboard PageUp/ArrowUp & touchmove upward also unpin immediately after repinning
      comp.scrollToBottom(true);
      await tick();
      expect(comp.isPinned()).toBe(true);

      await fireEvent.keyDown(listEl, { key: 'PageUp' });
      scrollTopVal = getTotalH() - 600 - 300;
      await fireEvent.scroll(listEl);
      expect(comp.isPinned()).toBe(false);

      // Scrolling down back within REPIN_DIST_PX (<= 16px) repins cleanly
      scrollTopVal = getTotalH() - 600 - 10;
      await fireEvent.scroll(listEl);
      expect(comp.isPinned()).toBe(true);

      await fireEvent.touchStart(listEl, { touches: [{ clientY: 200 }] });
      await fireEvent.touchMove(listEl, { touches: [{ clientY: 205 }] });
      expect(comp.isPinned()).toBe(false);

      view.unmount();
    } finally {
      HTMLElement.prototype.getBoundingClientRect = origRect;
      vi.stubGlobal('ResizeObserver', origRO);
      vi.unstubAllGlobals();
    }
  });

  it('5000-char O(1) block-level incremental Markdown freezes closed blocks by reference and mounts via SafeMarkdown cacheKey', async () => {
    const prefix = Array.from({ length: 45 }, (_, i) => `## Section ${i}\n\n${'word '.repeat(20)}`).join('\n\n');
    const key = 'msg:62301';

    const frame1 = parseMarkdownBlocksIncremental(key, `${prefix}\n\nActive tail token A`, 'light', true);
    const frame2 = parseMarkdownBlocksIncremental(key, `${prefix}\n\nActive tail token A + token B`, 'light', true);
    const frame3 = parseMarkdownBlocksIncremental(key, `${prefix}\n\nActive tail token A + token B\n\n\`\`\`ts\nconst x = 1;`, 'light', true);

    expect(frame1.length).toBeGreaterThanOrEqual(90);
    // Every closed prefix block keeps exact === object identity across streaming frames
    for (let i = 0; i < frame1.length - 1; i += 1) {
      expect(frame2[i]).toBe(frame1[i]);
      expect(frame3[i]).toBe(frame1[i]);
    }
    // Unclosed code fence renders safely without breaking earlier frozen blocks
    const lastBlock = frame3[frame3.length - 1];
    expect(lastBlock?.isCode).toBe(true);

    const view = render(SafeMarkdown, {
      source: `${prefix}\n\nActive tail token A`,
      cacheKey: key,
      streaming: true,
    });
    expect(view.container.querySelectorAll('.bf-md-block').length).toBe(frame1.length);
    view.unmount();
  });

  it('Case A (screenshot race): phase(turnId=180, msgId=0) before msg_created(id=377975, status=streaming) absorbs placeholder -> strictly 1 assistant bubble & 0 shadow bubbles', () => {
    const convId = 6230;
    streamStore.ingestStreamDelta({
      conv_id: convId,
      turn_id: 180,
      msg_id: 0,
      bot_id: 7,
      kind: 'phase',
      phase: 'connecting',
    });

    const preCreated = buildConvTimeline(chatStore.getMessages(convId), streamStore.get(convId));
    expect(preCreated.filter((m) => m.senderRole === 'assistant')).toHaveLength(1);
    expect(preCreated[0]?.id).toBe(0);

    chatStore.ingestMessagePush({
      event: 'msg_created',
      conv_id: convId,
      msg: {
        id: 377975,
        conv_id: convId,
        conv_seq: 919,
        sender_role: 'assistant',
        sender_bot_id: 7,
        sender_name: '总监·mac',
        content: '',
        status: 'streaming',
        queue_state: 'SENT',
        turn_id: 180,
        created_at: 2000,
      },
    });

    const timeline = buildConvTimeline(chatStore.getMessages(convId), streamStore.get(convId));
    const assistants = timeline.filter((m) => m.senderRole === 'assistant');
    expect(assistants).toHaveLength(1);
    expect(assistants[0]?.id).toBe(377975);
    expect(assistants[0]?.key).toBe('msg:377975');
    expect(assistants[0]?.streaming).toBe(true);
    expect(timeline.filter((m) => m.id <= 0)).toHaveLength(0);
    expect(chatStore.getMessages(convId).filter((m) => m.id <= 0)).toHaveLength(0);
  });

  it('Case B (reverse/cross-device): msg_created(id=377975, status=streaming) before phase(msgId=0) & delta(msgId=0) merges onto id=377975 with strictly 1 bubble', () => {
    const convId = 6230;
    chatStore.ingestMessagePush({
      event: 'msg_created',
      conv_id: convId,
      msg: {
        id: 377975,
        conv_id: convId,
        conv_seq: 919,
        sender_role: 'assistant',
        sender_bot_id: 7,
        sender_name: '总监·mac',
        content: '',
        status: 'streaming',
        queue_state: 'SENT',
        turn_id: 180,
        created_at: 2000,
      },
    });

    streamStore.ingestStreamDelta({
      conv_id: convId,
      turn_id: 180,
      msg_id: 0,
      bot_id: 7,
      kind: 'phase',
      phase: 'connecting',
    });
    streamStore.ingestStreamDelta({
      conv_id: convId,
      turn_id: 180,
      msg_id: 0,
      bot_id: 7,
      kind: 'delta',
      text: '你好',
    });

    const timeline = buildConvTimeline(chatStore.getMessages(convId), streamStore.get(convId));
    const assistants = timeline.filter((m) => m.senderRole === 'assistant');
    expect(assistants).toHaveLength(1);
    expect(assistants[0]?.id).toBe(377975);
    expect(assistants[0]?.key).toBe('msg:377975');
    expect(assistants[0]?.content).toBe('你好');
    expect(assistants[0]?.streaming).toBe(true);
    expect(timeline.filter((m) => m.id <= 0)).toHaveLength(0);
  });

  it('Case C (turn completion): terminal msg_updated(id=377975, status=done, content="完整回复") leaves strictly 1 settled bubble and 0 streaming placeholders', () => {
    const convId = 6230;
    streamStore.ingestStreamDelta({
      conv_id: convId,
      turn_id: 180,
      msg_id: 0,
      bot_id: 7,
      kind: 'phase',
      phase: 'connecting',
    });
    chatStore.ingestMessagePush({
      event: 'msg_created',
      conv_id: convId,
      msg: {
        id: 377975,
        conv_id: convId,
        conv_seq: 919,
        sender_role: 'assistant',
        sender_bot_id: 7,
        sender_name: '总监·mac',
        content: '',
        status: 'streaming',
        queue_state: 'SENT',
        turn_id: 180,
        created_at: 2000,
      },
    });
    streamStore.ingestStreamDelta({
      conv_id: convId,
      turn_id: 180,
      msg_id: 0,
      bot_id: 7,
      kind: 'delta',
      text: '你好',
    });

    chatStore.ingestMessagePush({
      event: 'msg_updated',
      conv_id: convId,
      msg: {
        id: 377975,
        conv_id: convId,
        conv_seq: 919,
        sender_role: 'assistant',
        sender_bot_id: 7,
        sender_name: '总监·mac',
        content: '完整回复',
        status: 'done',
        queue_state: 'SENT',
        turn_id: 180,
      },
    });

    const timeline = buildConvTimeline(chatStore.getMessages(convId), streamStore.get(convId));
    const assistants = timeline.filter((m) => m.senderRole === 'assistant');
    expect(assistants).toHaveLength(1);
    expect(assistants[0]?.id).toBe(377975);
    expect(assistants[0]?.key).toBe('msg:377975');
    expect(assistants[0]?.content).toBe('完整回复');
    expect(assistants[0]?.streaming).toBe(false);
    expect(assistants[0]?.msgStatus).toBe('done');
    expect(timeline.filter((m) => m.id <= 0 || m.streaming)).toHaveLength(0);
    expect(chatStore.getMessages(convId).filter((m) => m.id <= 0 || m.msgStatus === 'streaming')).toHaveLength(0);
  });

  it('OBS-T1-STREAM-HEAD: preserves leading streamed chunks across opt-stream -> real msg_id handoff and mid-stream loadHistory before DB checkpoint', async () => {
    const convId = 6230;
    const headChunk = '### 1. 这句话用英文怎么说\n\n- **自然';
    const tailChunk = '口语**：Please write a clean test.';

    // Scenario 1: Leading chunk lands on opt-stream placeholder BEFORE msg_created(id=7010, status=streaming, body_text="")
    chatStore.beginOptimisticPlaceholder(convId, 7, 1000);
    streamStore.beginOptimisticSend(convId, { botId: 7 });
    streamStore.ingestStreamDelta({
      conv_id: convId,
      turn_id: 201,
      msg_id: 0,
      bot_id: 7,
      kind: 'delta',
      delta: headChunk,
    });
    expect(chatStore.getMessages(convId)[0]?.clientMsgId).toBe(makeOptimisticStreamClientId(convId));
    expect(chatStore.getMessages(convId)[0]?.content).toBe(headChunk);

    chatStore.ingestMessagePush({
      event: 'msg_created',
      conv_id: convId,
      msg: {
        id: 7010,
        conv_id: convId,
        conv_seq: 10,
        sender_type: 'bot',
        sender_bot_id: 7,
        sender_name: 'Bot',
        body_text: '',
        status: 'streaming',
        queue_state: 'SENT',
        turn_id: 201,
        created_ms: 1001,
      },
    });
    expect(chatStore.getMessages(convId)).toHaveLength(1);
    expect(chatStore.getMessages(convId)[0]?.id).toBe(7010);
    expect(chatStore.getMessages(convId)[0]?.content).toBe(headChunk);

    // Scenario 2: Mid-stream loadHistory (e.g. 200ms sync reload before 1s DB checkpoint) returns empty DB row for id=7010
    const callSpy = vi.spyOn(rpcClient, 'call').mockResolvedValueOnce({
      items: [
        {
          id: 7010,
          conv_id: convId,
          conv_seq: 10,
          sender_type: 'bot',
          sender_bot_id: 7,
          sender_name: 'Bot',
          body_text: '',
          status: 'streaming',
          queue_state: 'SENT',
          turn_id: 201,
          created_ms: 1001,
        },
      ],
    });
    await chatStore.loadHistory(convId);
    expect(callSpy).toHaveBeenCalled();
    expect(chatStore.getMessages(convId)[0]?.content).toBe(headChunk);

    // Subsequent chunk appends seamlessly without dropping the leading 22 chars
    streamStore.ingestStreamDelta({
      conv_id: convId,
      turn_id: 201,
      msg_id: 7010,
      conv_seq: 10,
      bot_id: 7,
      kind: 'delta',
      delta: tailChunk,
    });
    const midTimeline = buildConvTimeline(chatStore.getMessages(convId), streamStore.get(convId));
    expect(midTimeline).toHaveLength(1);
    expect(midTimeline[0]?.key).toBe('msg:7010');
    expect(midTimeline[0]?.content).toBe(`${headChunk}${tailChunk}`);

    // Scenario 3: ensureStreamingMessageInList with real msgId > 0 absorbs unpersisted placeholder content instead of discarding it
    const withPlaceholder = [
      {
        id: 0,
        convId,
        convSeq: 0,
        clientMsgId: makeOptimisticStreamClientId(convId),
        senderRole: 'assistant' as const,
        senderBotId: 7,
        senderName: 'Bot',
        content: headChunk,
        queueState: 'SENT' as const,
        msgStatus: 'streaming' as const,
        status: 'SENT' as const,
        createdAtMs: 2000,
      },
      {
        id: 7020,
        convId,
        convSeq: 20,
        senderRole: 'assistant' as const,
        senderBotId: 7,
        senderName: 'Bot',
        content: '',
        queueState: 'SENT' as const,
        msgStatus: 'streaming' as const,
        status: 'SENT' as const,
        turnId: 202,
        createdAtMs: 2001,
      },
    ];
    const promoted = ensureStreamingMessageInList(withPlaceholder, {
      convId,
      msgId: 7020,
      convSeq: 20,
      turnId: 202,
      botId: 7,
    });
    expect(promoted).toHaveLength(1);
    expect(promoted[0]?.id).toBe(7020);
    expect(promoted[0]?.content).toBe(headChunk);
  });

  it('iPad/macOS bottom rubber-band rebound (dist <= 4) & sub-4px touch jitter keep pinned=true for synced incoming messages, while genuine upward scroll (dist > 4) still unpins at 0ms', async () => {
    const origRO = globalThis.ResizeObserver;
    vi.stubGlobal(
      'ResizeObserver',
      class NoopRO {
        observe() {}
        unobserve() {}
        disconnect() {}
      },
    );

    let items = makeHistoryItems(30, 1, false);
    const rowH = 100;
    let scrollTopVal = 0;
    const getTotalH = (): number => items.length * rowH;

    try {
      const view = render(VirtualMessageList, { items, listKey: 'conv:6231', viewportHeight: 600 });
      const listEl = view.container.querySelector('.bf-virtual-list') as HTMLDivElement;
      const comp = view.component as unknown as { isPinned: () => boolean; scrollToBottom: (force?: boolean) => void };
      Object.defineProperty(listEl, 'clientHeight', { value: 600, configurable: true });
      Object.defineProperty(listEl, 'scrollHeight', { get: getTotalH, configurable: true });
      Object.defineProperty(listEl, 'scrollTop', {
        get: () => scrollTopVal,
        set: (v: number) => {
          // Allow overscroll values (> maxTop) to simulate iOS/macOS rubber-band bounce
          scrollTopVal = Math.max(0, Number(v) || 0);
        },
        configurable: true,
      });

      await tick();
      comp.scrollToBottom(false);
      await tick();
      const maxTop = getTotalH() - 600;
      expect(scrollTopVal).toBe(maxTop);
      expect(comp.isPinned()).toBe(true);

      // (a) Simulate iOS/macOS bottom rubber-band overscroll bounce: maxTop -> maxTop + 20 -> maxTop (dist = 0 <= 4)
      scrollTopVal = maxTop + 20;
      await fireEvent.scroll(listEl);
      scrollTopVal = maxTop;
      await fireEvent.scroll(listEl);
      expect(comp.isPinned()).toBe(true);
      expect(listEl.getAttribute('data-pinned')).toBe('true');

      // (b) Sub-4px touch tap jitter (2px downward) must NOT unpin
      await fireEvent.touchStart(listEl, { touches: [{ clientY: 200 }] });
      await fireEvent.touchMove(listEl, { touches: [{ clientY: 202 }] });
      await fireEvent.touchEnd(listEl);
      expect(comp.isPinned()).toBe(true);

      // (c) Incoming synced message from another device auto-scrolls cleanly to the new bottom
      items = [...items, ...makeHistoryItems(1, 31, false)];
      await view.rerender({ items, listKey: 'conv:6231', viewportHeight: 600 });
      await tick();
      const newMaxTop = getTotalH() - 600;
      expect(comp.isPinned()).toBe(true);
      expect(scrollTopVal).toBe(newMaxTop);

      // (d) Genuine upward scroll beyond 4px (dist > 4) still unpins immediately at 0ms
      scrollTopVal = newMaxTop - 20;
      await fireEvent.scroll(listEl);
      expect(comp.isPinned()).toBe(false);
      expect(listEl.getAttribute('data-pinned')).toBe('false');

      // Re-pin and verify real downward finger drag (>= 4px) unpins immediately
      comp.scrollToBottom(false);
      await tick();
      expect(comp.isPinned()).toBe(true);
      await fireEvent.touchStart(listEl, { touches: [{ clientY: 200 }] });
      await fireEvent.touchMove(listEl, { touches: [{ clientY: 205 }] });
      expect(comp.isPinned()).toBe(false);

      view.unmount();
    } finally {
      vi.stubGlobal('ResizeObserver', origRO);
      vi.unstubAllGlobals();
    }
  });

  it('clears optimistic stream placeholder cleanly when send RPC fails or target device is offline/queued', async () => {
    const convFail = 6233;
    mockRpcTransport(async () => ({
      ok: false,
      error: { code: 500, name: 'ERR_SEND', message: '网络中断' },
    }));
    await expect(chatStore.sendMessage(convFail, '会失败的消息', { botId: 11 })).rejects.toThrow();
    expect(streamStore.get(convFail)?.active).toBe(false);
    expect(streamStore.get(convFail)?.optimistic).toBe(false);
    expect(buildConvTimeline(chatStore.getMessages(convFail), streamStore.get(convFail))).toEqual([]);

    const convOffline = 6234;
    mockRpcTransport(async () => ({
      ok: true,
      result: { msg_id: 10, conv_seq: 1, exec_device_offline: true },
    }));
    const queued = await chatStore.sendMessage(convOffline, '离线排队消息', { botId: 11 });
    expect(queued.status).toBe('QUEUED');
    expect(streamStore.get(convOffline)?.active).toBe(false);
    expect(streamStore.get(convOffline)?.optimistic).toBe(false);
  });
});

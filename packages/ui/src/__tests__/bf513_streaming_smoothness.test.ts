import { cleanup, render, screen } from '@testing-library/svelte';
import { marked } from 'marked';
import { tick } from 'svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { chatStore } from '../bindings/chat.svelte';
import { resolveHistorySettlingAssistant } from '../bindings/chat_history';
import { presenceStore } from '../bindings/presence.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { StreamDeltaBatcher } from '../bindings/stream_batcher';
import { tasksStore } from '../bindings/tasks.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { buildConvTimeline } from '../components/chat/chat_timeline_merge';
import {
  clearMarkdownBlockCache,
  parseMarkdownBlocks,
  splitStreamingMarkdownPrefix,
} from '../components/common/markdown_blocks';
import BotDynamicTab from '../components/workbench/workbench/BotDynamicTab.svelte';
import { mockRpcTransport } from './test_harness';

async function readUiSource(relPath: string): Promise<string> {
  const fsModName = ['node', 'fs'].join(':');
  const fsMod = (await import(/* @vite-ignore */ fsModName)) as {
    readFileSync: (filePath: string, encoding: 'utf-8') => string;
  };
  return fsMod.readFileSync(relPath, 'utf-8');
}

describe('BF-513: Streaming smoothness, incremental Markdown prefix cache & no-intermediate-state races', () => {
  afterEach(() => {
    cleanup();
    vi.useRealTimers();
    vi.restoreAllMocks();
    mockRpcTransport(null);
    clearMarkdownBlockCache();
    streamStore.clearConv(5131);
    streamStore.clearConv(5132);
    streamStore.clearConv(5133);
    presenceStore.byBot = {};
    tasksStore.tasks = [];
    workspaceStore.bots = [];
    chatStore.messagesByConv = {};
    chatStore.queuedByConv = {};
  });

  it('CSS GPU perf: turn-process-panel uses pure opacity shimmer and bot-sidebar avoids full-height backdrop-filter blur', async () => {
    const procCss = await readUiSource('src/components/chat/turn_process_panel.css');
    expect(procCss).toContain('.bf-proc-shimmer');
    expect(procCss).toContain('bf-codex-shimmer');
    expect(procCss).toContain('will-change: opacity');
    expect(procCss).not.toContain('background-clip: text');
    expect(procCss).not.toContain('background-position');

    const sideCss = `${await readUiSource('src/shells/wide/sidebar/bot_sidebar.css')}\n${await readUiSource('src/shells/wide/sidebar/bot_sidebar_items.css')}`;
    expect(sideCss).not.toContain('backdrop-filter: blur(12px)');
  });

  it('incremental streaming Markdown caches stable prefix blocks O(1), never splits open fences, and matches finalized output', () => {
    clearMarkdownBlockCache();

    // Open fenced code block must NOT split on internal blank lines
    const openFence = 'Intro paragraph.\n\n```ts\nconst a = 1;\n\nconst b = 2;';
    const openSplit = splitStreamingMarkdownPrefix(openFence);
    expect(openSplit.stablePrefix).toBe('Intro paragraph.\n\n');
    expect(openSplit.tail).toBe('```ts\nconst a = 1;\n\nconst b = 2;');

    // Loose list must NOT split between items
    const looseList = '1. First item\n\n2. Second item\n\nTrailing paragraph';
    const listSplit = splitStreamingMarkdownPrefix(looseList);
    expect(listSplit.stablePrefix).toBe('1. First item\n\n2. Second item\n\n');
    expect(listSplit.tail).toBe('Trailing paragraph');

    // Reference links fall back to full lex so definitions resolve
    const refDoc = 'See [docs][ref].\n\n[ref]: https://example.com';
    expect(splitStreamingMarkdownPrefix(refDoc).stablePrefix).toBe('');

    const lexerSpy = vi.spyOn(marked, 'lexer');
    const prefix = '# Report\n\nFirst completed paragraph with **bold**.\n\n```js\nconsole.log(1);\n```\n\n';
    const frame1 = `${prefix}Streaming tail a`;
    const frame2 = `${prefix}Streaming tail ab`;
    const frame3 = `${prefix}Streaming tail abc`;

    const b1 = parseMarkdownBlocks(frame1, 'light', true);
    const b2 = parseMarkdownBlocks(frame2, 'light', true);
    const b3 = parseMarkdownBlocks(frame3, 'light', true);

    // Frame 1 lexes prefix once + tail once (2 calls); Frames 2 & 3 ONLY lex the short tail (1 call each)!
    expect(lexerSpy).toHaveBeenCalledTimes(4);
    expect(lexerSpy.mock.calls[2]?.[0]).toBe('Streaming tail ab');
    expect(lexerSpy.mock.calls[3]?.[0]).toBe('Streaming tail abc');

    // Stable prefix block keys & objects stay identical across streaming frames
    expect(b2.slice(0, 3).map((b) => b.key)).toEqual(b1.slice(0, 3).map((b) => b.key));
    expect(b3.slice(0, 3).map((b) => b.key)).toEqual(b1.slice(0, 3).map((b) => b.key));
    expect(b3.slice(0, 3).every((b) => b.isStable)).toBe(true);
    expect(b3[b3.length - 1]?.isStable).toBe(false);

    // Finalized (non-streaming) HTML matches streaming HTML identically
    const finalized = parseMarkdownBlocks(frame3, 'light', false);
    expect(b3.map((b) => b.html)).toEqual(finalized.map((b) => b.html));
  });

  it('StreamDeltaBatcher uses single foreground rAF cadence while keeping flushConvNow immediate', () => {
    vi.useFakeTimers();
    const origRaf = globalThis.requestAnimationFrame;
    const origCancelRaf = globalThis.cancelAnimationFrame;
    let rafHandle = 1;
    const rafTimers = new Map<number, ReturnType<typeof setTimeout>>();
    globalThis.requestAnimationFrame = (cb: FrameRequestCallback): number => {
      const id = rafHandle++;
      const t = setTimeout(() => {
        rafTimers.delete(id);
        cb(performance.now());
      }, 16);
      rafTimers.set(id, t);
      return id;
    };
    globalThis.cancelAnimationFrame = (id: number): void => {
      const t = rafTimers.get(id);
      if (t !== undefined) {
        clearTimeout(t);
        rafTimers.delete(id);
      }
    };

    try {
      const flushes: string[] = [];
      const batcher = new StreamDeltaBatcher((_convId, batch) => {
        flushes.push(batch.textAppend);
      });

      // Chunks within the same animation frame coalesce into 1 single rAF flush
      batcher.enqueue(5131, 'text', 'A', { turn_id: 1, bot_id: 1, msg_id: 501 });
      batcher.enqueue(5131, 'text', 'B', { turn_id: 1, bot_id: 1, msg_id: 501 });
      vi.advanceTimersByTime(16);
      expect(flushes).toEqual(['AB']);

      // Next frame flushes cleanly on next rAF (~16ms, no extra 40ms timer delay)
      batcher.enqueue(5131, 'text', 'C', { turn_id: 1, bot_id: 1, msg_id: 501 });
      vi.advanceTimersByTime(16);
      expect(flushes).toEqual(['AB', 'C']);

      // flushConvNow bypasses rAF immediately
      batcher.enqueue(5131, 'text', 'D', { turn_id: 1, bot_id: 1, msg_id: 501 });
      expect(batcher.flushConvNow(5131)).toBe(true);
      expect(flushes).toEqual(['AB', 'C', 'D']);
      batcher.dispose();
    } finally {
      globalThis.requestAnimationFrame = origRaf;
      globalThis.cancelAnimationFrame = origCancelRaf;
    }
  });

  it('delayed TOPIC_BOT IDLE from just-finished turn must NOT wipe out a fresh optimistic send shimmer', () => {
    const convId = 5132;
    const botId = 77;
    presenceStore.ingestTopicBot({
      bot_id: botId,
      presence_seq: 10,
      state: 'STREAMING',
      active_conv_id: convId,
      active_turn_id: 100,
      can_stop: true,
    });

    // User immediately sends follow-up while presenceStore still shows previous turn STREAMING
    expect(streamStore.beginOptimisticSend(convId, { botId, baselineMsgId: 50, baselineConvSeq: 10 })).toBe(true);
    expect(streamStore.get(convId)?.active).toBe(true);
    expect(streamStore.get(convId)?.optimistic).toBe(true);

    // Delayed IDLE for Turn 100 arrives with wasBusy=true
    presenceStore.ingestTopicBot({
      bot_id: botId,
      presence_seq: 11,
      state: 'IDLE',
      can_stop: false,
    });

    const afterIdle = streamStore.get(convId);
    expect(afterIdle?.active).toBe(true);
    expect(afterIdle?.optimistic).toBe(true);
    expect(afterIdle?.phase).toBe('sending');
  });

  it('WS reconnect & history reload during a steered turn keeps live stream visible and does not collapse into flushed segment', () => {
    const convId = 5133;
    const botId = 88;
    const turnId = 119;

    // Conversation has: user msg #1, flushed partial bot segment #2 (same turnId), user steer msg #3
    const persisted = [
      {
        id: 1001,
        convId,
        convSeq: 1,
        senderRole: 'user' as const,
        senderName: '我',
        content: '原提问',
        fedTurnId: turnId,
        status: 'DISPATCHED' as const,
        createdAtMs: 1000,
      },
      {
        id: 1002,
        convId,
        convSeq: 2,
        senderRole: 'assistant' as const,
        senderBotId: botId,
        senderName: 'Bot',
        content: '插队前已刷出的半截正文',
        turnId,
        status: 'SENT' as const,
        createdAtMs: 2000,
      },
      {
        id: 1003,
        convId,
        convSeq: 3,
        senderRole: 'user' as const,
        senderName: '我',
        content: '中途插队补充要求',
        status: 'DISPATCHED' as const,
        createdAtMs: 3000,
      },
    ];

    chatStore.messagesByConv = { [convId]: persisted };

    // Segment reset finalizes #1002 and starts new precreated msg #1004; WS reconnect hydrates resume snapshot
    streamStore.ingestStreamDelta({
      conv_id: convId,
      turn_id: turnId,
      bot_id: botId,
      kind: 'turn_segment_reset',
      msg_id: 1002,
      next_msg_id: 1004,
    });
    streamStore.hydrateResumeSnapshot([
      {
        conv_id: convId,
        msg_id: 1004,
        conv_seq: 4,
        turn_id: turnId,
        bot_id: botId,
        active: true,
        phase: 'thinking',
        thinking: '重新思考插队指令…',
      },
    ]);

    const resumed = streamStore.get(convId)!;
    expect(resumed.active).toBe(true);
    expect(resumed.activeMsgId).toBe(1004);

    // loadHistory settlement MUST NOT prematurely kill the live steered turn using #1002
    expect(resolveHistorySettlingAssistant(chatStore.getMessages(convId), resumed)).toBeUndefined();

    // Timeline MUST render both #1002 and live streaming #1004 after user steer msg #1003
    const timeline = buildConvTimeline(chatStore.getMessages(convId), resumed);
    expect(timeline).toHaveLength(4);
    expect(timeline[3]?.id).toBe(1004);
    expect(timeline[3]?.key).toBe('msg:1004');
    expect(timeline[3]?.streaming).toBe(true);
    expect(timeline[3]?.thinking).toBe('重新思考插队指令…');

    // Active non-optimistic stream with turnId=0 must NOT be killed by previous turn's assistant reply
    const activeNoTurnId = {
      ...resumed,
      turnId: 0,
      activeMsgId: 0,
      optimistic: false,
      baselineMsgId: 1003,
      baselineConvSeq: 3,
    };
    expect(resolveHistorySettlingAssistant(persisted, activeNoTurnId)).toBeUndefined();
  });

  it('BF-615: BotDynamicTab renders static 5-segment progress blocks with zero @keyframes/infinite animation', async () => {
    const dynSrc = await readUiSource('src/components/workbench/workbench/BotDynamicTab.svelte');
    expect(dynSrc).not.toContain('@keyframes');
    expect(dynSrc).not.toContain('infinite');
    expect(dynSrc).not.toContain('animation:');
    expect(dynSrc).toContain('.bf-dyn-seg-track');
    expect(dynSrc).toContain('.bf-dyn-seg.is-lit.is-running');
    expect(dynSrc).toContain('.bf-dyn-seg.is-lit.is-blocked');
    expect(dynSrc).toContain('.bf-dyn-seg.is-lit.is-idle');

    mockRpcTransport(async () => ({ ok: true, result: { content: '' } }));
    const bot = {
      id: 615,
      projId: 1,
      groupId: null,
      name: 'IdleBot',
      role: '研发',
      vendor: 'agy' as const,
      model: 'gemini-4-neon-high',
      reasoningTier: 'high' as const,
      permMode: 'default' as const,
      isManager: false,
      sortOrder: 0,
      hidden: false,
      pinned: false,
      handoffSummary: '',
      execDeviceId: 'dev-local',
      bindEpoch: 1,
      extraDirs: [],
    };
    workspaceStore.bots = [bot];
    tasksStore.tasks = [
      {
        id: 901,
        projId: 1,
        title: '历史遗留进行中任务',
        description: '',
        status: 'IN_PROGRESS',
        assigneeBotId: 615,
        batchId: null,
        updatedAtMs: 1000,
      },
    ];

    render(BotDynamicTab, { projId: 1, bot });
    const track = screen.getByTestId('dyn-task-progress-indeterminate');
    const getSegs = () => Array.from(track.querySelectorAll('.bf-dyn-seg'));
    expect(getSegs()).toHaveLength(5);

    // Idle historical IN_PROGRESS -> 2 lit idle segments (soft blue)
    expect(getSegs().filter((el) => el.classList.contains('is-lit'))).toHaveLength(2);
    expect(getSegs().every((el) => el.classList.contains('is-idle'))).toBe(true);

    // STARTING -> 3 lit running segments (blue)
    presenceStore.ingestTopicBot({ bot_id: 615, presence_seq: 1, state: 'STARTING', can_stop: true });
    await tick();
    expect(getSegs().filter((el) => el.classList.contains('is-lit'))).toHaveLength(3);
    expect(getSegs().every((el) => el.classList.contains('is-running'))).toBe(true);

    // STREAMING -> 3 lit running segments (blue)
    presenceStore.ingestTopicBot({ bot_id: 615, presence_seq: 2, state: 'STREAMING', can_stop: true });
    await tick();
    expect(getSegs().filter((el) => el.classList.contains('is-lit'))).toHaveLength(3);
    expect(getSegs().every((el) => el.classList.contains('is-running'))).toBe(true);

    // Back to IDLE -> 2 lit idle segments again
    presenceStore.ingestTopicBot({ bot_id: 615, presence_seq: 3, state: 'IDLE', can_stop: false });
    await tick();
    expect(getSegs().filter((el) => el.classList.contains('is-lit'))).toHaveLength(2);
    expect(getSegs().every((el) => el.classList.contains('is-idle'))).toBe(true);
  });
});

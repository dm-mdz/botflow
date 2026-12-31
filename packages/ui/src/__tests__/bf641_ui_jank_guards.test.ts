import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import type { ChatMessage } from '../bindings/chat_types';
import type { TurnStreamState } from '../bindings/stream_types';
import ChatMessageRail from '../components/chat/ChatMessageRail.svelte';
import MessageBubble from '../components/chat/MessageBubble.svelte';
import { buildConvTimeline, type ChatTimelineMsg } from '../components/chat/chat_timeline_merge';
import { resolveMessageQuoteGroup } from '../components/chat/message_quote_helpers';

function makeSettledMsg(id: number, convSeq: number, content: string, role: 'user' | 'assistant' = 'assistant'): ChatMessage {
  return {
    id,
    convId: 64101,
    convSeq,
    senderRole: role,
    senderName: role === 'user' ? '我' : 'DevBot',
    content,
    status: 'SENT',
    queueState: 'SENT',
    msgStatus: 'done',
    toolSteps: role === 'assistant' ? [{ id: `t-${id}`, name: 'read_file', status: 'done', summary: 'ok' }] : undefined,
    createdAtMs: 1_700_000_000_000 + convSeq * 1000,
  };
}

describe('BF-641: Desktop & iPad UI Jank & Stutter Guards (P0-J1, P0-J2, P1-J3, P2-J4)', () => {
  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
  });

  it('P0-J1: buildConvTimeline returns === identical settled objects across 50 streaming delta chunks', () => {
    const history: ChatMessage[] = [];
    for (let i = 1; i <= 40; i += 1) {
      history.push(makeSettledMsg(i, i, `Historical message #${i}`, i % 2 === 1 ? 'user' : 'assistant'));
    }
    const stream: TurnStreamState = {
      convId: 64101,
      turnId: 901,
      botId: 7,
      activeMsgId: 999,
      active: true,
      phase: 'streaming',
      plan: [],
      contextUsed: 0,
      contextSize: 0,
      contextRatio: 0,
      ttftMs: 0,
      tps: 0,
      cacheHitRate: 0,
    };

    const liveMsg0: ChatMessage = {
      ...makeSettledMsg(999, 41, 'chunk-0', 'assistant'),
      msgStatus: 'streaming',
      turnId: 901,
    };
    const baseline = buildConvTimeline([...history, liveMsg0], stream);
    const baselineSettledRefs = baseline.slice(0, 40);

    for (let k = 1; k <= 50; k += 1) {
      const liveMsgK: ChatMessage = { ...liveMsg0, content: `chunk-0 ${'x'.repeat(k)}` };
      const next = buildConvTimeline([...history, liveMsgK], stream);
      for (let idx = 0; idx < 40; idx += 1) {
        expect(next[idx]).toBe(baselineSettledRefs[idx]);
      }
      expect(next[40]?.content).toBe(liveMsgK.content);
    }
  });

  it('P0-J2: ChatMessageRail skips regex cleaning on streaming msg and reuses memoized summary across 50 chunks', async () => {
    const mkItem = (id: number, role: 'user' | 'assistant', content: string, streaming = false): ChatTimelineMsg => ({
      key: `msg:${id}`,
      id,
      convId: 64101,
      convSeq: id,
      senderRole: role,
      senderName: role === 'user' ? '我' : 'DevBot',
      content,
      status: 'SENT',
      queueState: 'SENT',
      msgStatus: streaming ? 'streaming' : 'done',
      streaming,
      createdAtMs: 1_700_000_000_000 + id * 1000,
    });

    const settledTurn1 = [
      mkItem(1001, 'user', '### **Question** ```const a = 1;```'),
      mkItem(1002, 'assistant', '**Answer** with _emphasis_'),
    ];
    const user2 = mkItem(1003, 'user', 'Second question');
    const streamingReply = mkItem(1004, 'assistant', '```code``` streaming 0', true);

    const view = render(ChatMessageRail, {
      items: [...settledTurn1, user2, streamingReply],
      activeIndex: 3,
      onJump: () => {},
    });

    // Hover the streaming turn tick -> preview body must show lightweight '生成中…' without regex pass
    const ticks = view.container.querySelectorAll('.bf-mr-tick');
    expect(ticks.length).toBe(2);
    await fireEvent.mouseEnter(ticks[1]!);
    await tick();
    expect(screen.getByTestId('chat-rail-preview').textContent).toContain('生成中…');

    // Spy on String.prototype.replace while streaming 50 chunks -> 0 regex passes on settled or streaming turns!
    const replaceSpy = vi.spyOn(String.prototype, 'replace');
    for (let k = 1; k <= 50; k += 1) {
      await view.rerender({
        items: [
          ...settledTurn1,
          user2,
          mkItem(1004, 'assistant', `\`\`\`code\`\`\` streaming ${k} ${'#'.repeat(k)}`, true),
        ],
        activeIndex: 3,
        onJump: () => {},
      });
    }
    expect(replaceSpy).toHaveBeenCalledTimes(0);
    view.unmount();
  });

  it('P1-J3: resolveMessageQuoteGroup caches WeakMap index per visibleMsgs array reference (O(1) per bubble)', () => {
    const msgs: ChatMessage[] = [];
    for (let i = 1; i <= 100; i += 1) {
      msgs.push(makeSettledMsg(i, i, `Message body #${i}`, i % 2 === 1 ? 'user' : 'assistant'));
    }

    // Track property reads on msgs[0].id across 50 repeated lookups on the SAME array ref:
    // WeakMap cache builds the Map once (1 scan) instead of 50 scans (O(N^2))!
    let idReads = 0;
    const orig0 = msgs[0]!;
    msgs[0] = Object.defineProperty({ ...orig0 }, 'id', {
      enumerable: true,
      get() {
        idReads += 1;
        return 1;
      },
    });

    for (let k = 0; k < 50; k += 1) {
      const res = resolveMessageQuoteGroup(
        { senderRole: 'assistant', replyToMsgId: 1, fedMsgIds: [1, 3] },
        msgs,
        99,
      );
      expect(res.kind).toBe('multi');
    }
    // Built once during first call (reads id 1 time during index build + 50 hits reading ref.id from map = 51, far below 100+ O(N^2) rebuilds)
    // Better check: verify msg #50 (never quoted) is read AT MOST ONCE across 50 lookups!
    let unquotedIdReads = 0;
    const orig50 = msgs[49]!;
    const msgs2 = [...msgs];
    msgs2[49] = Object.defineProperty({ ...orig50 }, 'id', {
      enumerable: true,
      get() {
        unquotedIdReads += 1;
        return 50;
      },
    });
    for (let k = 0; k < 50; k += 1) {
      const res = resolveMessageQuoteGroup(
        { senderRole: 'assistant', replyToMsgId: 2, fedMsgIds: [2, 4] },
        msgs2,
        99,
      );
      expect(res.kind).toBe('multi');
    }
    expect(unquotedIdReads).toBe(1);
    expect(idReads).toBeGreaterThan(0);
  });

  it('P2-J4: MessageBubble passes stable cacheKey={msg.key} into SafeMarkdown across streaming chunks', async () => {
    const fsId: string = 'node:fs';
    const fsMod = (await import(/* @vite-ignore */ fsId)) as {
      readFileSync: (p: URL, enc: 'utf-8') => string;
    };
    const rel = '../components/chat/MessageBubble.svelte';
    const src = fsMod.readFileSync(new URL(rel, import.meta.url), 'utf-8');
    expect(src).toMatch(/<SafeMarkdown[^>]*cacheKey=\{msg\.key\}/);

    const view = render(MessageBubble, {
      msg: {
        key: 'msg:6410',
        id: 6410,
        convId: 64101,
        convSeq: 1,
        senderRole: 'assistant',
        senderName: 'DevBot',
        content: 'Hello **markdown**',
        status: 'SENT',
        queueState: 'SENT',
        msgStatus: 'streaming',
        streaming: true,
        createdAtMs: 1_700_000_000_000,
      },
      fallbackBotId: 7,
    });
    expect(view.container.textContent).toContain('Hello');
    view.unmount();
  });
});

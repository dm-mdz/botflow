import { cleanup, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { chatStore, type ChatMessage } from '../bindings/chat.svelte';
import { secondClock } from '../bindings/second_clock.svelte';
import { streamStore, type TurnStreamState } from '../bindings/stream.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import CompactChatView from '../shells/compact/CompactChatView.svelte';
import { resetTestHarness } from './test_harness';

function makeActiveStream(
  convId: number,
  activeMsgId: number,
  startedAtMs: number,
  overrides: Partial<TurnStreamState> = {},
): TurnStreamState {
  return {
    convId,
    turnId: 916,
    botId: 28,
    active: true,
    phase: 'tool_calling',
    phaseLabel: '正在执行工具…',
    activeMsgId,
    startedAtMs,
    elapsedMs: 0,
    lastHeartbeatMs: startedAtMs + 12_000,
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

function seedConvAndBot(convId: number, msgs: ChatMessage[]): void {
  workspaceStore.projects = [
    {
      id: 1,
      name: 'BotFlow',
      workspacePath: '/tmp/bf',
      bots: [],
    } as never,
  ];
  workspaceStore.bots = [
    {
      id: 28,
      projId: 1,
      name: 'FE Worker',
      vendor: 'agy',
      model: 'gemini',
      permMode: 'default',
    } as never,
  ];
  chatStore.conversations = [
    {
      id: convId,
      projId: 1,
      title: 'Rotate Test',
      kind: 'dm_human',
      memberBotIds: [28],
      unreadCount: 0,
    } as never,
  ];
  chatStore.messagesByConv = { [convId]: msgs };
  vi.spyOn(chatStore, 'loadHistory').mockResolvedValue([]);
}

describe('BF-916: Preserve live processing phase & elapsed timer on WideShell -> CompactShell rotation', () => {
  beforeEach(() => {
    resetTestHarness();
    streamStore.byConv = {};
    chatStore.conversations = [];
    chatStore.messagesByConv = {};
    chatStore.queuedByConv = {};
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
  });

  it('preserves exact startedAtMs elapsed duration (12s -> 15s) and active tool phase for blocks-bearing streaming row', async () => {
    const now = Date.now();
    const startedAtMs = now - 12_000;
    secondClock.tickNow(now);

    const streamingMsg: ChatMessage = {
      id: 501,
      convId: 9161,
      convSeq: 2,
      turnId: 916,
      senderRole: 'assistant',
      senderBotId: 28,
      senderName: 'FE Worker',
      content: '',
      status: 'SENT',
      queueState: 'SENT',
      msgStatus: 'streaming',
      createdAtMs: startedAtMs,
      blocks: [
        { seq: 1, kind: 'thinking', text: 'Inspecting layout state' },
        { seq: 2, kind: 'tool', tool_id: 'tool-1', name: 'run_command', status: 'running', summary: 'pytest -q' },
      ],
    };
    seedConvAndBot(9161, [streamingMsg]);
    streamStore.byConv = { 9161: makeActiveStream(9161, 501, startedAtMs) };

    render(CompactChatView, {
      props: {
        convId: 9161,
        projId: 1,
        botId: 28,
        onBack: vi.fn(),
        onOpenBotSpace: vi.fn(),
        onOpenPreviewUrl: vi.fn(),
      },
    });
    await tick();

    const toggle = screen.getByTestId('turn-process-toggle');
    expect(toggle.textContent).toContain('正在处理 · 12s');
    expect(toggle.textContent).not.toContain('· 0s');

    secondClock.tickNow(now + 3_000);
    await tick();
    expect(toggle.textContent).toContain('正在处理 · 15s');
  });

  it('preserves exact startedAtMs elapsed duration (12s -> 15s) for non-blocks streaming rows (tool running & pre-output phase)', async () => {
    const now = Date.now();
    const startedAtMs = now - 12_000;
    secondClock.tickNow(now);

    // (a) Non-blocks streaming row with running toolSteps
    const toolMsg: ChatMessage = {
      id: 502,
      convId: 9162,
      convSeq: 2,
      turnId: 916,
      senderRole: 'assistant',
      senderBotId: 28,
      senderName: 'FE Worker',
      content: '',
      status: 'SENT',
      queueState: 'SENT',
      msgStatus: 'streaming',
      createdAtMs: startedAtMs,
      toolSteps: [{ id: 'tool-2', name: 'run_command', status: 'running', summary: 'vitest' }],
    };
    seedConvAndBot(9162, [toolMsg]);
    streamStore.byConv = { 9162: makeActiveStream(9162, 502, startedAtMs) };

    const view1 = render(CompactChatView, {
      props: {
        convId: 9162,
        projId: 1,
        botId: 28,
        onBack: vi.fn(),
        onOpenBotSpace: vi.fn(),
        onOpenPreviewUrl: vi.fn(),
      },
    });
    await tick();

    const toggle1 = screen.getByTestId('turn-process-toggle');
    expect(toggle1.textContent).toContain('正在处理 · 12s');
    secondClock.tickNow(now + 3_000);
    await tick();
    expect(toggle1.textContent).toContain('正在处理 · 15s');
    view1.unmount();

    // (b) Non-blocks streaming row BEFORE thinking/content/tools arrive (pre-output phase must still render TurnProcessPanel)
    secondClock.tickNow(now);
    const preOutputMsg: ChatMessage = {
      id: 503,
      convId: 9163,
      convSeq: 2,
      turnId: 916,
      senderRole: 'assistant',
      senderBotId: 28,
      senderName: 'FE Worker',
      content: '',
      status: 'SENT',
      queueState: 'SENT',
      msgStatus: 'streaming',
      createdAtMs: startedAtMs,
    };
    seedConvAndBot(9163, [preOutputMsg]);
    streamStore.byConv = {
      9163: makeActiveStream(9163, 503, startedAtMs, {
        phase: 'waking',
        phaseLabel: '正在唤醒引擎…',
      }),
    };

    render(CompactChatView, {
      props: {
        convId: 9163,
        projId: 1,
        botId: 28,
        onBack: vi.fn(),
        onOpenBotSpace: vi.fn(),
        onOpenPreviewUrl: vi.fn(),
      },
    });
    await tick();

    const toggle2 = screen.getByTestId('turn-process-toggle');
    expect(toggle2.textContent).toContain('正在唤醒引擎… · 12s');
    secondClock.tickNow(now + 3_000);
    await tick();
    expect(toggle2.textContent).toContain('正在唤醒引擎… · 15s');
  });

  it('falls back to active streamState when getHot(convId) is absent and keeps secondClock ticking', async () => {
    const now = Date.now();
    const startedAtMs = now - 12_000;
    secondClock.tickNow(now);

    const activeState = makeActiveStream(9164, 504, startedAtMs, {
      phase: 'tool_calling',
      phaseLabel: '正在执行工具…',
    });
    const streamingMsg: ChatMessage = {
      id: 504,
      convId: 9164,
      convSeq: 2,
      turnId: 916,
      senderRole: 'assistant',
      senderBotId: 28,
      senderName: 'FE Worker',
      content: '',
      status: 'SENT',
      queueState: 'SENT',
      msgStatus: 'streaming',
      createdAtMs: now,
      toolSteps: [{ id: 'tool-4', name: 'read_file', status: 'running', summary: 'CompactChatView.svelte' }],
    };
    seedConvAndBot(9164, [streamingMsg]);
    vi.spyOn(streamStore, 'getHot').mockReturnValue(null);
    vi.spyOn(streamStore, 'get').mockReturnValue(activeState);

    render(CompactChatView, {
      props: {
        convId: 9164,
        projId: 1,
        botId: 28,
        onBack: vi.fn(),
        onOpenBotSpace: vi.fn(),
        onOpenPreviewUrl: vi.fn(),
      },
    });
    await tick();

    const toggle = screen.getByTestId('turn-process-toggle');
    expect(toggle.textContent).toContain('正在处理 · 12s');
    secondClock.tickNow(now + 3_000);
    await tick();
    expect(toggle.textContent).toContain('正在处理 · 15s');
  });
});

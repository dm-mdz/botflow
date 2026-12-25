import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { chatStore, type ChatMessage } from '../stores/chat.svelte';
import { prefsStore } from '../stores/prefs.svelte';
import { streamStore } from '../stores/stream.svelte';
import { workspaceStore, type BotItem } from '../stores/workspace.svelte';
import ChatAcpToast from '../view/chat/ChatAcpToast.svelte';
import ChatPane from '../view/chat/ChatPane.svelte';
import HandoffDivider from '../view/chat/HandoffDivider.svelte';
import MessageBubble from '../view/chat/MessageBubble.svelte';
import TurnProcessPanel from '../view/chat/TurnProcessPanel.svelte';
import VirtualMessageList from '../view/chat/VirtualMessageList.svelte';
import { buildConvTimeline, type ChatTimelineMsg } from '../view/chat/chat-timeline-merge';
import { formatProcessHeaderLabel } from '../view/chat/turn-process-model';
import SafeMarkdown from '../view/common/SafeMarkdown.svelte';
import { clearMarkdownBlockCache } from '../view/common/markdown-blocks';
import { mockRpcTransport } from './test_harness';

function installMockRaf(): { restore: () => void } {
  const origRaf = globalThis.requestAnimationFrame;
  const origCancel = globalThis.cancelAnimationFrame;
  let nextId = 1;
  const timers = new Map<number, ReturnType<typeof setTimeout>>();
  globalThis.requestAnimationFrame = (cb: FrameRequestCallback): number => {
    const id = nextId++;
    const handle = setTimeout(() => {
      timers.delete(id);
      cb(performance.now());
    }, 16);
    timers.set(id, handle);
    return id;
  };
  globalThis.cancelAnimationFrame = (id: number): void => {
    const handle = timers.get(id);
    if (handle !== undefined) {
      clearTimeout(handle);
      timers.delete(id);
    }
  };
  return {
    restore: () => {
      for (const h of timers.values()) clearTimeout(h);
      timers.clear();
      globalThis.requestAnimationFrame = origRaf;
      globalThis.cancelAnimationFrame = origCancel;
    },
  };
}

function makeBot(partial: Partial<BotItem> & { id: number; name: string }): BotItem {
  return {
    projId: 1,
    groupId: null,
    role: 'Engineer',
    vendor: 'agy',
    model: 'gemini-4-neon-high',
    reasoningTier: 'high',
    permMode: 'default',
    isManager: false,
    sortOrder: 0,
    hidden: false,
    pinned: false,
    handoffSummary: '',
    execDeviceId: 'dev-local',
    bindEpoch: 1,
    extraDirs: [],
    ...partial,
  };
}

describe('Wave 1-C: BF-518 stream stability & 60fps reveal, BF-534 code copy, BF-529 UI, BF-533/532 handoff UI', () => {
  afterEach(() => {
    cleanup();
    vi.useRealTimers();
    vi.restoreAllMocks();
    mockRpcTransport(null);
    prefsStore.setLang('zh-CN');
    prefsStore.setProcessFoldMode('auto');
    clearMarkdownBlockCache();
    for (const key of Object.keys(streamStore.byConv)) {
      streamStore.clearConv(Number(key));
    }
    chatStore.conversations = [];
    chatStore.messagesByConv = {};
    chatStore.queuedByConv = {};
    chatStore.vendorNoticeByConv = {};
    workspaceStore.projects = [];
    workspaceStore.bots = [];
  });

  it('TC-L1-01: precreated msg_id keeps permanent key msg:<id> from streaming -> done with 0 DOM recreations', async () => {
    const convId = 51801;
    const botId = 10;
    const userMsg: ChatMessage = {
      id: 8001,
      convId,
      convSeq: 1,
      senderRole: 'user',
      senderName: '我',
      content: '你好',
      fedTurnId: 120,
      queueState: 'DISPATCHED',
      msgStatus: 'done',
      status: 'DISPATCHED',
      createdAtMs: 1000,
    };
    chatStore.upsertMessage(userMsg);

    // Stage 1: Backend precreates streaming assistant msg id=9001
    streamStore.ingestStreamDelta({
      conv_id: convId,
      msg_id: 9001,
      conv_seq: 2,
      turn_id: 120,
      bot_id: botId,
      kind: 'phase',
      phase: 'thinking',
    });
    const stage1 = buildConvTimeline(chatStore.getMessages(convId), streamStore.get(convId));
    expect(stage1).toHaveLength(2);
    expect(stage1[1]!.key).toBe('msg:9001');
    expect(stage1[1]!.streaming).toBe(true);

    const view = render(VirtualMessageList, { items: stage1 });
    const rowStage1 = view.container.querySelectorAll('.bf-flow-row')[1]!;
    expect(rowStage1).toBeTruthy();

    // Stage 2: Streaming delta arrives directly into chatStore under msg:9001
    streamStore.ingestStreamDelta({
      conv_id: convId,
      msg_id: 9001,
      conv_seq: 2,
      turn_id: 120,
      bot_id: botId,
      kind: 'text',
      delta: '流式回复进行中',
    });
    const stage2 = buildConvTimeline(chatStore.getMessages(convId), streamStore.get(convId));
    expect(stage2).toHaveLength(2);
    expect(stage2[1]!.key).toBe('msg:9001');

    await view.rerender({ items: stage2 });
    const rowStage2 = view.container.querySelectorAll('.bf-flow-row')[1]!;
    expect(rowStage2).toBe(rowStage1);

    // Stage 3: Terminal done updates msg:9001 in-place with zero key mutation or DOM recreation
    streamStore.ingestStreamDelta({
      conv_id: convId,
      msg_id: 9001,
      conv_seq: 2,
      turn_id: 120,
      bot_id: botId,
      kind: 'done',
    });
    const stage3 = buildConvTimeline(chatStore.getMessages(convId), streamStore.get(convId));
    expect(stage3).toHaveLength(2);
    expect(stage3[1]!.id).toBe(9001);
    expect(stage3[1]!.key).toBe('msg:9001');
    expect(stage3[1]!.streaming).toBe(false);

    await view.rerender({ items: stage3 });
    const rowStage3 = view.container.querySelectorAll('.bf-flow-row')[1]!;
    expect(rowStage3).toBe(rowStage1);

    const stage3NoStream = buildConvTimeline(chatStore.getMessages(convId), null);
    expect(stage3NoStream[1]!.key).toBe('msg:9001');
  });

  it('TC-L1-02: steered multi-segment turn keeps distinct permanent keys msg:1002 and msg:1004', () => {
    const convId = 51802;
    const botId = 20;
    const turnId = 119;

    chatStore.upsertMessage({
      id: 1001,
      convId,
      convSeq: 1,
      senderRole: 'user',
      senderName: '我',
      content: '原提问',
      fedTurnId: turnId,
      status: 'DISPATCHED',
      createdAtMs: 1000,
    });
    streamStore.ingestStreamDelta({
      conv_id: convId,
      msg_id: 1002,
      conv_seq: 2,
      turn_id: turnId,
      bot_id: botId,
      kind: 'text',
      delta: '第一段半截内容',
    });
    chatStore.upsertMessage({
      id: 1003,
      convId,
      convSeq: 3,
      senderRole: 'user',
      senderName: '我',
      content: '中途插队',
      status: 'DISPATCHED',
      createdAtMs: 3000,
    });
    streamStore.ingestStreamDelta({
      conv_id: convId,
      turn_id: turnId,
      bot_id: botId,
      kind: 'turn_segment_reset',
      msg_id: 1002,
      next_msg_id: 1004,
    });
    streamStore.ingestStreamDelta({
      conv_id: convId,
      msg_id: 1004,
      conv_seq: 4,
      turn_id: turnId,
      bot_id: botId,
      kind: 'text',
      delta: '第二段插队后新回复',
    });

    const timeline = buildConvTimeline(chatStore.getMessages(convId), streamStore.get(convId));
    expect(timeline).toHaveLength(4);
    expect(timeline[1]!.id).toBe(1002);
    expect(timeline[1]!.key).toBe('msg:1002');
    expect(timeline[1]!.streaming).toBe(false);
    expect(timeline[3]!.id).toBe(1004);
    expect(timeline[3]!.key).toBe('msg:1004');
    expect(timeline[3]!.streaming).toBe(true);
  });

  it('TC-L1-03: single-rAF stream batching writes directly into chatStore and MessageBubble copies full content immediately', async () => {
    vi.useFakeTimers();
    const raf = installMockRaf();
    try {
      const convId = 5181;
      streamStore.enqueueStreamDelta({ conv_id: convId, msg_id: 5181, conv_seq: 1, turn_id: 1, bot_id: 10, kind: 'delta', delta: 'Hello ' });
      streamStore.enqueueStreamDelta({ conv_id: convId, msg_id: 5181, conv_seq: 1, turn_id: 1, bot_id: 10, kind: 'delta', delta: 'World' });
      vi.advanceTimersByTime(16);
      expect(chatStore.getStreamingMessage(convId, 5181, 1)?.content).toBe('Hello World');

      const writeSpy = vi.fn().mockResolvedValue(undefined);
      Object.defineProperty(navigator, 'clipboard', {
        value: { writeText: writeSpy },
        configurable: true,
      });
      const fullPayload = 'C'.repeat(320);
      const msg: ChatTimelineMsg = {
        id: 5181,
        key: 'msg:5181',
        convId: 5181,
        convSeq: 2,
        senderRole: 'assistant',
        senderName: 'Bot',
        content: fullPayload,
        status: 'SENT',
        msgStatus: 'done',
        createdAtMs: 1000,
        streaming: false,
      };
      render(MessageBubble, { msg });
      await fireEvent.click(screen.getByTestId('msg-quick-copy-5181'));
      expect(writeSpy).toHaveBeenCalledWith(fullPayload);
    } finally {
      raf.restore();
    }
  });

  // BF-581:
  // Old expectation: TurnProcessPanel collapsed immediately when hasContent turned true mid-stream.
  // New expectation: When auto-opened during streaming before text arrives, TurnProcessPanel stays expanded throughout streaming (preventing mid-stream collapse jump) and auto-collapses cleanly when status transitions to 'done' unless the user manually toggled it open.
  it('TC-L1-04 (BF-581 updated): TurnProcessPanel stays expanded during streaming and auto-collapses on turn done unless user manually expanded it', async () => {
    // 1. User did NOT click toggle -> expanded before content, stays expanded when hasContent becomes true mid-stream, auto-collapses when status becomes done
    const panel1 = render(TurnProcessPanel, {
      status: 'streaming',
      reasoning: '正在分析依赖关系',
      hasContent: false,
    });
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('true');

    await panel1.rerender({
      status: 'streaming',
      reasoning: '正在分析依赖关系',
      hasContent: true,
    });
    await tick();
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('true');

    await panel1.rerender({
      status: 'done',
      reasoning: '正在分析依赖关系',
      hasContent: true,
      elapsedMs: 1800,
    });
    await tick();
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('false');
    panel1.unmount();

    // 2. User manually toggles open -> stays expanded when hasContent turns true AND when status turns done
    const panel2 = render(TurnProcessPanel, {
      status: 'streaming',
      reasoning: '深度排查中',
      hasContent: false,
    });
    // Click twice: collapse then explicitly expand so userToggled === true
    await fireEvent.click(screen.getByTestId('turn-process-toggle'));
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('false');
    await fireEvent.click(screen.getByTestId('turn-process-toggle'));
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('true');

    await panel2.rerender({
      status: 'streaming',
      reasoning: '深度排查中',
      hasContent: true,
    });
    await tick();
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('true');

    await panel2.rerender({
      status: 'done',
      reasoning: '深度排查中',
      hasContent: true,
      elapsedMs: 2500,
    });
    await tick();
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('true');
    panel2.unmount();
  });

  it('TC-L1-05: VirtualMessageList smoothly damps follow-to-bottom while streaming and yields immediately on upward wheel', async () => {
    vi.useFakeTimers();
    const raf = installMockRaf();
    try {
      const baseItems: ChatTimelineMsg[] = [
        {
          id: 1,
          key: '1',
          convId: 5185,
          convSeq: 1,
          senderRole: 'user',
          senderName: '我',
          content: '问题',
          status: 'SENT',
          createdAtMs: 1000,
        },
        {
          id: -10,
          key: 'turn-ui:5185:1',
          convId: 5185,
          convSeq: 2,
          senderRole: 'assistant',
          senderName: 'Bot',
          content: '第一行',
          status: 'SENT',
          createdAtMs: 1100,
          streaming: true,
        },
      ];

      const view = render(VirtualMessageList, { items: baseItems });
      const listEl = view.container.querySelector('.bf-virtual-list') as HTMLDivElement;
      Object.defineProperty(listEl, 'clientHeight', { value: 600, configurable: true });
      Object.defineProperty(listEl, 'scrollHeight', { value: 900, configurable: true });
      listEl.scrollTop = 0;

      // BF-569: Streaming content grows -> single-frame direct snap to target 300 (zero multi-frame damping lag)
      await view.rerender({
        items: [baseItems[0]!, { ...baseItems[1]!, content: '第一行\n第二行流式增长' }],
      });
      await tick();
      expect(listEl.scrollTop).toBe(300);

      // Subsequent frames remain solidly pinned at 300
      vi.advanceTimersByTime(240);
      expect(listEl.scrollTop).toBe(300);

      // User scrolls up with wheel (deltaY < 0): immediately unpins and locks against overwrite
      listEl.scrollTop = 120;
      await fireEvent.wheel(listEl, { deltaY: -80 });
      expect(listEl.getAttribute('data-pinned')).toBe('false');

      Object.defineProperty(listEl, 'scrollHeight', { value: 1200, configurable: true });
      await view.rerender({
        items: [baseItems[0]!, { ...baseItems[1]!, content: '第一行\n第二行\n第三行继续输出' }],
      });
      vi.advanceTimersByTime(100);
      expect(listEl.scrollTop).toBe(120);
    } finally {
      raf.restore();
    }
  });

  it('TC-L1-23 & TC-L1-24 & TC-L1-27: error_message is never swallowed, plan routes by conv_id, and pre-output waiting copy is accurate', () => {
    const convA = 52901;
    const convB = 52902;

    // 1. error_message with Chinese and quotes preserved intact
    const realErr = 'CLI 未登录："请先执行 agy login 完成鉴权"';
    streamStore.ingestStreamDelta({
      conv_id: convA,
      turn_id: 1,
      bot_id: 5,
      kind: 'error',
      error_code: 'AUTH_REQUIRED',
      error_message: realErr,
    });
    expect(streamStore.get(convA)?.errorCode).toBe('AUTH_REQUIRED');
    expect(streamStore.get(convA)?.errorMessage).toBe(realErr);

    const timeline = buildConvTimeline(chatStore.getMessages(convA), streamStore.get(convA));
    const bubble = render(MessageBubble, { msg: timeline[0]! });
    expect(screen.getByTestId(`msg-error-card-${timeline[0]!.id}`).textContent).toContain(realErr);
    bubble.unmount();

    // Empty error_message must not swallow fallback
    streamStore.ingestStreamDelta({
      conv_id: convB,
      turn_id: 2,
      bot_id: 5,
      kind: 'error',
      error_message: '   ',
    });
    expect(streamStore.get(convB)?.errorMessage).toBe('生成过程中发生错误');

    // 2. kind='plan' routes to convA without leaking to convB
    streamStore.ingestStreamDelta({
      conv_id: convA,
      turn_id: 3,
      bot_id: 5,
      kind: 'plan',
      items: [
        { id: 'p1', title: '检查构建', status: 'in_progress' },
        { id: 'p2', title: '运行回归', status: 'pending' },
      ],
    });
    expect(streamStore.get(convA)?.plan).toEqual([
      { id: 'p1', title: '检查构建', status: 'in_progress' },
      { id: 'p2', title: '运行回归', status: 'pending' },
    ]);
    expect(streamStore.get(convB)?.plan).toEqual([]);

    // 3. Waiting-for-first-token pre-output label (zh + en)
    expect(
      formatProcessHeaderLabel({
        isStreaming: true,
        isPreOutputPhase: true,
        phase: 'thinking',
        phaseLabel: '',
        toolCount: 0,
        displayMs: 0,
      }),
    ).toBe('等待首字响应…');
    prefsStore.setLang('en-US');
    expect(
      formatProcessHeaderLabel({
        isStreaming: true,
        isPreOutputPhase: true,
        phase: 'thinking',
        phaseLabel: '',
        toolCount: 0,
        displayMs: 0,
      }),
    ).toBe('Waiting for first token…');
  });

  it('TC-L1-25: slash commands include /clear, /compact, /history, consume TOPIC_BOT ACP_U_COMMANDS, and echo /history output', async () => {
    chatStore.init();
    const initialNames = chatStore.slashCommands.map((c) => c.name);
    expect(initialNames).toEqual(expect.arrayContaining(['clear', 'compact', 'history']));

    // TOPIC_BOT push with ACP_U_COMMANDS immediately updates harness commands
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_BOT,
      payload: {
        type: 'ACP_U_COMMANDS',
        event: 'slash_commands_updated',
        bot_id: 7,
        commands: [
          { name: '/review', description: '代码审查' },
          { name: 'init', hint: '初始化工作区' },
        ],
      },
    });
    expect(chatStore.slashCommands.some((c) => c.name === 'review' && c.layer === 'harness')).toBe(true);
    expect(chatStore.slashCommands.some((c) => c.name === 'init' && c.description === '初始化工作区')).toBe(true);

    // /history formats and echoes notice
    mockRpcTransport(async (req) => {
      const body = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as {
        params?: Record<string, unknown>;
      };
      if (req.method === 'chat.slash.exec' && body.params?.cmd === 'history') {
        return { ok: true, result: { ok: true, output: '最近 2 条历史摘要：\n[我] 你好' } };
      }
      return { ok: true, result: { ok: true } };
    });
    const res = await chatStore.execSlashCommand({
      projId: 1,
      convId: 52910,
      botId: 7,
      cmd: '/history',
      args: '',
    });
    expect(res.ok).toBe(true);
    expect(res.output).toContain('最近 2 条历史摘要');
    expect(chatStore.vendorNoticeByConv[52910]).toContain('最近 2 条历史摘要');
  });

  it('TC-L1-32: ChatAcpToast shows circuit-breaker codes for 8s, ChatPane manual handoff calls RPC 5931, and HandoffDivider expands', async () => {
    vi.useFakeTimers();
    const toastView = render(ChatAcpToast, { convId: 53301 });

    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_TURN_STREAM,
      payload: {
        kind: 'notice',
        conv_id: 53301,
        code: 'HANDOFF_SAME_BLOCKER_CIRCUIT_OPEN',
        level: 'error',
        message: '连续 2 次相同卡点触发熔断，请先人工排查',
      },
    });
    const toastEl = screen.getByTestId('chat-acp-toast');
    expect(toastEl.getAttribute('data-code')).toBe('HANDOFF_SAME_BLOCKER_CIRCUIT_OPEN');
    expect(toastEl.classList.contains('is-error')).toBe(true);

    // Must still be visible at 5500ms (8000ms duration for circuit codes)
    vi.advanceTimersByTime(5500);
    await tick();
    expect(screen.queryByTestId('chat-acp-toast')).not.toBeNull();
    vi.advanceTimersByTime(2600);
    await tick();
    expect(screen.queryByTestId('chat-acp-toast')).toBeNull();

    // Second circuit code with empty message uses localized default
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_TURN_STREAM,
      payload: {
        kind: 'notice',
        conv_id: 53301,
        code: 'HANDOFF_HOURLY_CAP_REACHED',
      },
    });
    expect(screen.getByTestId('chat-acp-toast').getAttribute('data-code')).toBe('HANDOFF_HOURLY_CAP_REACHED');
    toastView.unmount();
    vi.useRealTimers();

    // Manual seamless handoff button in ChatPane -> ChatMoreMenu
    const rpcCalls: Array<{ method: string; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      const body = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as {
        params?: Record<string, unknown>;
      };
      rpcCalls.push({ method: req.method, params: body.params ?? {} });
      if (req.method === 'chat.handoff.trigger') {
        return { ok: true, result: { ok: true, deferred: true } };
      }
      return { ok: true, result: { items: [] } };
    });
    workspaceStore.projects = [
      {
        id: 1,
        projUid: 'p1',
        name: 'BotFlow',
        description: '',
        workspacePath: '/tmp/bf',
        managerBotId: 10,
        archived: false,
        stages: [],
        homeModulesOrder: [],
      },
    ];
    workspaceStore.bots = [makeBot({ id: 10, name: 'DevBot' })];
    chatStore.conversations = [
      {
        id: 53301,
        projId: 1,
        title: 'DevBot',
        isGroup: false,
        dissolved: false,
        memberBotIds: [10],
      },
    ];
    const pane = render(ChatPane, { projId: 1, convId: 53301 });
    await fireEvent.click(screen.getByTestId('chat-more-btn'));
    await fireEvent.click(screen.getByTestId('chat-handoff-trigger-btn'));
    await waitFor(() => {
      expect(rpcCalls.some((c) => c.method === 'chat.handoff.trigger')).toBe(true);
    });
    const call = rpcCalls.find((c) => c.method === 'chat.handoff.trigger')!;
    expect(call.params).toMatchObject({
      bot_id: 10,
      conv_id: 53301,
      reason: 'manual_ui',
      defer_after_turn: true,
    });
    expect(pane.container.textContent).toContain('已预约本轮结束后无感换新会话');
    pane.unmount();

    // HandoffDivider starts collapsed and expands on click
    const handoffMsg: ChatTimelineMsg = {
      id: 777,
      key: '777',
      convId: 53301,
      convSeq: 5,
      msgKind: 'session_handoff',
      senderRole: 'system',
      senderName: '系统',
      content: '已完成交接摘要',
      cardMeta: {
        kind: 'handoff',
        summary: '唯一标记 W1_HO_9527',
        oldSess: 'sess_old_1234567890',
        newSess: 'sess_new_0987654321',
        reason: 'manual_ui',
      },
      status: 'SENT',
      createdAtMs: 5000,
    };
    const divView = render(HandoffDivider, { msg: handoffMsg });
    expect(screen.queryByTestId('msg-handoff-summary-777')).toBeNull();
    await fireEvent.click(screen.getByTestId('msg-handoff-toggle-777'));
    const summaryEl = screen.getByTestId('msg-handoff-summary-777');
    expect(summaryEl.textContent).toContain('唯一标记 W1_HO_9527');
    expect(summaryEl.textContent).toContain('sess_o…7890');
    divView.unmount();
  });

  it('TC-L1-33 & TC-L1-34: SafeMarkdown renders per-block copy button, copies raw block.code pre/post Shiki, stops propagation, and handles clipboard errors', async () => {
    vi.useFakeTimers();
    const writeSpy = vi.fn().mockResolvedValue(undefined);
    Object.defineProperty(navigator, 'clipboard', {
      value: { writeText: writeSpy },
      configurable: true,
    });

    const code1 = 'const x = "hello";';
    const code2 = '// 中文注释\nconst tag = "<script>alert(1)</script>";\n\nconsole.log(tag);';
    const md = `第一段：\n\n\`\`\`ts\n${code1}\n\`\`\`\n\n第二段：\n\n\`\`\`js\n${code2}\n\`\`\``;

    const fakeHighlighter = {
      highlight: vi.fn(async (code: string, _lang: string, theme: 'light' | 'dark', jobVersion: number) => ({
        jobId: jobVersion,
        html: `<span class="tok-kw">${code.replace(/</g, '&lt;')}</span>`,
        theme,
        jobVersion,
        fallback: false,
      })),
    };

    const parentClick = vi.fn();
    const view = render(SafeMarkdown, {
      source: md,
      streaming: true,
      highlighter: fakeHighlighter,
    });
    view.container.addEventListener('click', parentClick);

    const btns = screen.getAllByTestId('md-code-copy-btn');
    expect(btns).toHaveLength(2);

    // Click block #2 copy button: copies exact raw code2 (no HTML tags/entities), stops propagation
    await fireEvent.click(btns[1]!);
    expect(writeSpy).toHaveBeenCalledWith(code2);
    expect(parentClick).not.toHaveBeenCalled();
    expect(btns[1]!.textContent).toContain('已复制');
    expect(btns[0]!.textContent).toContain('复制代码');

    // Resets after 1500ms
    vi.advanceTimersByTime(1550);
    await tick();
    expect(btns[1]!.textContent).toContain('复制代码');

    // Transition streaming -> finalized keeps exactly 2 copy buttons and copies raw code post-Shiki
    await view.rerender({ source: md, streaming: false, highlighter: fakeHighlighter });
    await tick();
    const btnsAfter = screen.getAllByTestId('md-code-copy-btn');
    expect(btnsAfter).toHaveLength(2);
    await fireEvent.click(btnsAfter[0]!);
    expect(writeSpy).toHaveBeenLastCalledWith(code1);

    // Clipboard error rejects safely without throwing unhandled rejection
    writeSpy.mockRejectedValueOnce(new Error('Clipboard denied'));
    await fireEvent.click(btnsAfter[1]!);
    await tick();
    expect(btnsAfter[1]!.textContent).toContain('复制代码');
  });
});

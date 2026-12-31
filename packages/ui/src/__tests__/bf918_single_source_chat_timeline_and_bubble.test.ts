import { readFileSync } from 'node:fs';
import path from 'node:path';
import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { chatStore, type ChatMessage } from '../bindings/chat.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { secondClock } from '../bindings/second_clock.svelte';
import { streamStore, type TurnStreamState } from '../bindings/stream.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import CompactChatView from '../shells/compact/CompactChatView.svelte';
import { resetTestHarness } from './test_harness';

const readUi = (rel: string): string => readFileSync(path.resolve(process.cwd(), rel), 'utf8');

function seedChatFixture(convId: number, msgs: ChatMessage[], extraConv?: { id: number; msgs: ChatMessage[] }): void {
  workspaceStore.projects = [
    {
      id: 1,
      projUid: 'proj-918',
      name: 'BotFlow',
      description: '',
      workspacePath: '/tmp/bf',
      archived: false,
      managerBotId: 42,
      stages: [],
      homeModulesOrder: [],
    },
  ];
  workspaceStore.bots = [
    {
      id: 42,
      botUid: 'bot-42',
      projId: 1,
      groupId: null,
      name: 'FE Worker',
      role: '研发',
      vendor: 'agy',
      model: 'Gemini',
      reasoningTier: 'high',
      permMode: 'default',
      isManager: false,
      orgRole: 'worker',
      sortOrder: 0,
      hidden: false,
      pinned: false,
      handoffSummary: '',
      execDeviceId: 'dev-local',
      bindEpoch: 1,
      extraDirs: [],
      dmConvId: convId,
    },
  ];
  chatStore.conversations = [
    { id: convId, projId: 1, title: 'DM Primary', isGroup: false, dissolved: false, memberBotIds: [42] },
    ...(extraConv
      ? [{ id: extraConv.id, projId: 1, title: 'DM Secondary', isGroup: false, dissolved: false, memberBotIds: [42] }]
      : []),
  ];
  chatStore.messagesByConv = {
    [convId]: msgs,
    ...(extraConv ? { [extraConv.id]: extraConv.msgs } : {}),
  };
  vi.spyOn(chatStore, 'loadHistory').mockResolvedValue([]);
}

describe('BF-918: Single-Source Chat Timeline Merge + MessageBubble Reuse (Wide == Compact)', () => {
  beforeEach(() => {
    resetTestHarness();
    streamStore.byConv = {};
    chatStore.conversations = [];
    chatStore.messagesByConv = {};
    chatStore.queuedByConv = {};
    prefsStore.systemNoticeDisplayMode = 'collapse';
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
  });

  it('structural convergence: CompactChatView reuses Wide buildCombinedConvMessages/buildBotPerspectiveMessages (0 forked footer/map) and CompactMessageRow is a thin MessageBubble adapter', () => {
    const chatViewSrc = readUi('src/shells/compact/CompactChatView.svelte');
    const rowSrc = readUi('src/shells/compact/CompactMessageRow.svelte');

    // CompactChatView: single-source Wide merge + LOC <= 374L + 0 forked live-stream footer
    expect(chatViewSrc).toContain('buildCombinedConvMessages');
    expect(chatViewSrc).toContain('buildBotPerspectiveMessages');
    expect(chatViewSrc).toContain('isHideableOrdinarySystemNotice');
    expect(chatViewSrc).not.toContain('phone-chat-live-stream');
    expect(chatViewSrc).not.toContain('visibleMessages.map');
    expect(chatViewSrc).not.toContain('mergeUnifiedBotMessages');
    expect(chatViewSrc.split(/\r?\n/).length).toBeLessThanOrEqual(374);

    // CompactMessageRow: thin adapter <= 65L delegating directly to MessageBubble compact={true}
    expect(rowSrc).toContain('<MessageBubble');
    expect(rowSrc).toContain('compact={true}');
    expect(rowSrc).not.toContain('<SafeMarkdown');
    expect(rowSrc).not.toContain('<TurnProcessPanel');
    expect(rowSrc).not.toContain('<MessageTimelineBlocks');
    expect(rowSrc).not.toContain('<ComposerAttachmentsBar');
    expect(rowSrc.split(/\r?\n/).length).toBeLessThanOrEqual(65);
  });

  it('runtime parity: CompactChatView inherits Wide SystemNoticeCard (BF-874 collapsed + hide pref), MessageQuoteCard, synthetic live stream bubble & BF-916 timer', async () => {
    const now = Date.now();
    const startedAtMs = now - 12_000;
    secondClock.tickNow(now);

    const msgs: ChatMessage[] = [
      {
        id: 1001,
        convId: 9181,
        convSeq: 1,
        senderRole: 'system',
        senderName: '系统',
        content: '[任务状态变更] 任务 #4661 已流转至进行中',
        status: 'SENT',
        queueState: 'SENT',
        msgStatus: 'done',
        createdAtMs: startedAtMs - 5000,
      },
      {
        id: 1002,
        convId: 9181,
        convSeq: 2,
        senderRole: 'user',
        senderName: '我',
        content: '第一条原始消息',
        status: 'SENT',
        queueState: 'SENT',
        msgStatus: 'done',
        createdAtMs: startedAtMs - 3000,
      },
      {
        id: 1003,
        convId: 9181,
        convSeq: 3,
        replyToMsgId: 1002,
        senderRole: 'user',
        senderName: '我',
        content: '引用回复检查',
        status: 'SENT',
        queueState: 'SENT',
        msgStatus: 'done',
        createdAtMs: startedAtMs - 1000,
      },
    ];
    seedChatFixture(9181, msgs, {
      id: 9182,
      msgs: [
        {
          id: 2001,
          convId: 9182,
          convSeq: 1,
          senderRole: 'assistant',
          senderBotId: 42,
          senderName: 'FE Worker',
          content: '来自另一会话的 Bot 视角消息',
          status: 'SENT',
          queueState: 'SENT',
          msgStatus: 'done',
          createdAtMs: startedAtMs - 2000,
        },
      ],
    });
    const activeStream: TurnStreamState = {
      convId: 9181,
      turnId: 918,
      botId: 42,
      active: true,
      phase: 'thinking',
      phaseLabel: '正在分析源码…',
      startedAtMs,
      elapsedMs: 0,
      lastHeartbeatMs: now,
      plan: [],
      contextUsed: 0,
      contextSize: 0,
      contextRatio: 0,
      ttftMs: 0,
      tps: 0,
      cacheHitRate: 0,
    };
    streamStore.byConv = { 9181: activeStream };

    const view = render(CompactChatView, {
      props: {
        convId: 9181,
        projId: 1,
        botId: 42,
        onBack: vi.fn(),
        onOpenBotSpace: vi.fn(),
        onOpenPreviewUrl: vi.fn(),
      },
    });
    await tick();

    // 1) Shared MessageBubble renders SystemNoticeCard (default collapsed per BF-874!)
    const sysCard = view.container.querySelector('[data-testid="system-notice-collapsed-1001"]');
    expect(sysCard).toBeTruthy();
    expect(sysCard?.getAttribute('aria-expanded')).toBe('false');

    // 2) Shared MessageBubble renders MessageQuoteCard for replyToMsgId
    expect(screen.getByTestId('msg-reply-ref-1003').textContent).toContain('第一条原始消息');

    // 3) buildCombinedConvMessages synthesizes live streaming MessageBubble (no forked footer) + live timer ticks 12s -> 15s
    expect(view.container.querySelector('[data-testid="phone-chat-live-stream"]')).toBeNull();
    const toggle = screen.getByTestId('turn-process-toggle');
    expect(toggle.textContent).toContain('正在分析源码… · 12s');
    secondClock.tickNow(now + 3_000);
    await tick();
    expect(toggle.textContent).toContain('正在分析源码… · 15s');

    // 4) prefsStore.systemNoticeDisplayMode === 'hide' hides ordinary system notice identically to Wide ChatPane
    prefsStore.systemNoticeDisplayMode = 'hide';
    await tick();
    expect(view.container.querySelector('[data-testid="system-notice-collapsed-1001"]')).toBeNull();

    // 5) Switching to Bot perspective invokes Wide buildBotPerspectiveMessages across both conversations
    await fireEvent.click(screen.getByTestId('chat-conv-switcher-btn'));
    await fireEvent.click(screen.getByTestId('phone-perspective-opt-bot'));
    await tick();
    expect(screen.getByTestId('phone-msg-bot-2001').textContent).toContain('来自另一会话的 Bot 视角消息');
    expect(screen.getByTestId('phone-msg-user-1002')).toBeTruthy();
    view.unmount();
  });
});

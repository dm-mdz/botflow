// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { cleanup, render } from '@testing-library/svelte';
import { afterEach, describe, expect, it } from 'vitest';
import type { ChatMessage, ConversationItem } from '../bindings/chat.svelte';
import type { TurnStreamState } from '../bindings/stream.svelte';
import type { BotItem } from '../bindings/workspace.svelte';
import SafeMarkdown from '../components/common/SafeMarkdown.svelte';
import { buildDynamicTaskState, resolveTurnPromptTitle } from '../components/workbench/workbench/bot_dynamic_model';

const BOT: BotItem = {
  id: 42,
  botUid: 'bot_42',
  projId: 1,
  groupId: null,
  name: '前端内核研发',
  role: 'dev',
  vendor: 'agy',
  model: 'Gemini Neon',
  reasoningTier: 'high',
  permMode: 'default',
  isManager: false,
  orgRole: 'worker',
  sortOrder: 0,
  hidden: false,
  pinned: false,
  handoffSummary: '',
  execDeviceId: 'dev-mac',
  bindEpoch: 1,
  extraDirs: [],
  dmConvId: 901,
};

const CONVS: ConversationItem[] = [
  { id: 901, projId: 1, title: 'DM', isGroup: false, dissolved: false, memberBotIds: [42] },
];

function makeStream(overrides: Partial<TurnStreamState> = {}): TurnStreamState {
  return {
    turnId: 101,
    convId: 901,
    botId: 42,
    activeMsgId: 2,
    active: true,
    phase: 'streaming',
    plan: [],
    contextUsed: 1000,
    contextSize: 100000,
    contextRatio: 0.01,
    ttftMs: 120,
    tps: 20,
    cacheHitRate: 0.5,
    ...overrides,
  };
}

function makeMsg(overrides: Partial<ChatMessage> & { id: number; senderRole: 'user' | 'assistant' | 'system'; content: string }): ChatMessage {
  return {
    convId: 901,
    convSeq: overrides.id,
    senderName: overrides.senderRole === 'user' ? 'User' : 'Bot',
    status: 'SENT',
    createdAtMs: 1_700_000_000_000 + overrides.id * 1000,
    ...overrides,
  };
}

describe('P1 BF-1178 (#1513): Workbench Current Task & Turn Steps Queued Prompt Guard', () => {
  it('matches turnId/fedTurnId first and NEVER displays queued msg #2 or #3 while Turn #1 runs', () => {
    const history: ChatMessage[] = [
      makeMsg({ id: 1, senderRole: 'user', content: '任务一：执行首页网格拖拽修复', queueState: 'DISPATCHED', status: 'DISPATCHED', fedTurnId: 101 }),
      makeMsg({ id: 2, senderRole: 'assistant', content: '正在修改代码…', turnId: 101, msgStatus: 'streaming' }),
      makeMsg({ id: 3, senderRole: 'user', content: '排队消息二：补跑全量单测', queueState: 'QUEUED', status: 'QUEUED' }),
      makeMsg({ id: 4, senderRole: 'user', content: '排队消息三：稍后切到设置页检查', queueState: 'QUEUED', status: 'QUEUED' }),
    ];

    const state = buildDynamicTaskState({
      projId: 1,
      bot: BOT,
      isBusy: true,
      formalTasks: [],
      activeStreams: [makeStream({ turnId: 101, activeMsgId: 2 })],
      pendingTodos: [],
      conversations: CONVS,
      listMsgsByConv: (cid) => (cid === 901 ? history : []),
    });

    expect(state.currentTask?.title).toBe('任务一：执行首页网格拖拽修复');
    expect(state.turnSteps[0]?.title).toBe('任务一：执行首页网格拖拽修复');
    expect(state.currentTask?.title).not.toContain('排队消息三');
    expect(state.turnSteps[0]?.title).not.toContain('排队消息三');
  });

  it('uses liveMsg upper-bound (liveIdx - 1) when fedTurnId/turnId are absent on user messages', () => {
    const liveMsg = makeMsg({ id: 20, senderRole: 'assistant', content: '分析中…', turnId: 202, msgStatus: 'streaming' });
    const history: ChatMessage[] = [
      makeMsg({ id: 19, senderRole: 'user', content: '第一轮真实请求：排查工作台标题', queueState: 'SENT', status: 'SENT' }),
      liveMsg,
      makeMsg({ id: 21, senderRole: 'user', content: '后续入队消息二', queueState: 'QUEUED', status: 'QUEUED' }),
      makeMsg({ id: 22, senderRole: 'user', content: '后续入队消息三（即便缺少QUEUED也不可越过liveMsg）', queueState: 'SENT', status: 'SENT' }),
    ];

    const state = buildDynamicTaskState({
      projId: 1,
      bot: BOT,
      isBusy: true,
      formalTasks: [],
      activeStreams: [makeStream({ turnId: 202, activeMsgId: 20 })],
      pendingTodos: [],
      conversations: CONVS,
      listMsgsByConv: (cid) => (cid === 901 ? history : []),
    });

    expect(state.currentTask?.title).toBe('第一轮真实请求：排查工作台标题');
    expect(state.turnSteps[0]?.title).toBe('第一轮真实请求：排查工作台标题');
  });

  it('skips QUEUED, sending, and error user messages even without fedTurnId or liveMsg in history', () => {
    const history: ChatMessage[] = [
      makeMsg({ id: 31, senderRole: 'user', content: '真正运行中的第一条需求', queueState: 'DISPATCHED', status: 'DISPATCHED' }),
      makeMsg({ id: 32, senderRole: 'user', content: '排队中的第二条', queueState: 'QUEUED', status: 'QUEUED' }),
      makeMsg({ id: 33, senderRole: 'user', content: '发送失败的干扰消息', queueState: 'SENT', status: 'SENT', msgStatus: 'error' }),
      makeMsg({ id: 34, senderRole: 'user', content: '本地发送中的消息', queueState: 'SENT', status: 'SENT', msgStatus: 'sending' as unknown as ChatMessage['msgStatus'] }),
      makeMsg({ id: 35, senderRole: 'user', content: '仅status标QUEUED的第三条', status: 'QUEUED' }),
    ];

    const streamNoLive = makeStream({ turnId: 0, activeMsgId: 0 });
    const state = buildDynamicTaskState({
      projId: 1,
      bot: BOT,
      isBusy: true,
      formalTasks: [],
      activeStreams: [streamNoLive],
      pendingTodos: [],
      conversations: CONVS,
      listMsgsByConv: (cid) => (cid === 901 ? history : []),
    });

    expect(state.currentTask?.title).toBe('真正运行中的第一条需求');
    expect(state.turnSteps[0]?.title).toBe('真正运行中的第一条需求');
    expect(resolveTurnPromptTitle(streamNoLive, () => history, null)).toBe('真正运行中的第一条需求');
  });

  it('negative/boundary: returns safe fallback (never leaks queued msg) when all user messages are QUEUED/sending/error', () => {
    const history: ChatMessage[] = [
      makeMsg({ id: 41, senderRole: 'user', content: '排队一', queueState: 'QUEUED', status: 'QUEUED', fedTurnId: 303 }),
      makeMsg({ id: 42, senderRole: 'user', content: '失败二', queueState: 'SENT', status: 'SENT', msgStatus: 'error', turnId: 303 }),
      makeMsg({ id: 43, senderRole: 'user', content: '排队三', queueState: 'QUEUED', status: 'QUEUED' }),
    ];

    const state = buildDynamicTaskState({
      projId: 1,
      bot: BOT,
      isBusy: true,
      formalTasks: [],
      activeStreams: [makeStream({ turnId: 303, activeMsgId: 0 })],
      pendingTodos: [],
      conversations: CONVS,
      listMsgsByConv: (cid) => (cid === 901 ? history : []),
    });

    expect(state.currentTask?.title).toBe('正在处理当前对话任务');
    expect(state.turnSteps[0]?.title).toBe('正在处理当前对话请求');
  });
});

describe('P2 BF-1179 (#1514): Mobile Portrait 4-Col Markdown Table Horizontal Scroll & Readable Columns', () => {
  afterEach(() => {
    cleanup();
  });

  it('keeps width: max-content + min-width: 100% + readable min-width: 84px in SafeMarkdown & compact_markdown.css without growing compact_loc', () => {
    const safeMdSrc = fs.readFileSync(
      path.resolve(__dirname, '../components/common/SafeMarkdown.svelte'),
      'utf8',
    );
    const compactMdCss = fs.readFileSync(
      path.resolve(__dirname, '../shells/compact/compact_markdown.css'),
      'utf8',
    );

    // SafeMarkdown @media (max-width: 640px)
    const mobileBlock = safeMdSrc.match(/@media\s*\(max-width:\s*640px\)\s*\{([\s\S]*?)\n\s*\}/);
    expect(mobileBlock).not.toBeNull();
    const mobileCss = mobileBlock![1]!;
    expect(mobileCss).toMatch(/\.bf-md-block\s+:global\(table\)\s*\{[^}]*width:\s*max-content;[^}]*min-width:\s*100%;[^}]*font-size:\s*0\.8rem;/s);
    expect(mobileCss).toMatch(/\.bf-md-block\s+:global\(th\),\s*\.bf-md-block\s+:global\(td\)\s*\{[^}]*min-width:\s*84px;[^}]*max-width:\s*240px;/s);
    expect(mobileCss).toMatch(/\.bf-md-block\s+:global\(th\)\s*\{[^}]*white-space:\s*nowrap;/s);

    // compact_markdown.css aligned + net LOC <= 0 (baseline 55 lines)
    expect(compactMdCss).toMatch(/\.bf-phone-chat-md\s+\.bf-md-table-wrap\s+table\s*\{[^}]*width:\s*max-content;[^}]*min-width:\s*100%;/s);
    expect(compactMdCss).toMatch(/\.bf-phone-chat-md\s+\.bf-md-table-wrap\s+td\s*\{[^}]*min-width:\s*84px;[^}]*max-width:\s*240px;/s);
    expect(compactMdCss.trimEnd().split('\n').length).toBeLessThanOrEqual(55);
  });

  it('renders a 4-column CJK Markdown table inside scrollable .bf-md-table-wrap.bf-md-table-scroll container', () => {
    const md = [
      '| 检查项 | 移动端状态 | 桌面端状态 | 备注说明 |',
      '| --- | --- | --- | --- |',
      '| 表格横向滚动 | 已修复可左右滑动 | 正常展开 | 避免列宽挤压成两三个汉字 |',
      '| 队列任务标题 | 显示当前运行轮次 | 显示当前运行轮次 | 不提前显示排队消息 |',
    ].join('\n');

    const view = render(SafeMarkdown, { props: { source: md } });
    const wrap = view.container.querySelector('.bf-md-table-wrap.bf-md-table-scroll');
    expect(wrap).not.toBeNull();
    const headers = Array.from(wrap!.querySelectorAll('th')).map((el) => el.textContent?.trim());
    expect(headers).toEqual(['检查项', '移动端状态', '桌面端状态', '备注说明']);
    expect(wrap!.querySelectorAll('tbody tr')).toHaveLength(2);
    view.unmount();
  });
});

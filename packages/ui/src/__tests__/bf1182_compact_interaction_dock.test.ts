import { readFileSync } from 'node:fs';
import { resolve } from 'node:path';
import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { chatStore, type ChatMessage, type ConversationItem } from '../bindings/chat.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { routerStore } from '../bindings/router.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { normalizeTodoItem, todosStore } from '../bindings/todos.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot, normalizeProject } from '../bindings/workspace_normalizers';
import CompactChatView from '../shells/compact/CompactChatView.svelte';
import { mockRpcTransport, resetTestHarness } from './test_harness';

const UI_SRC = resolve(process.cwd(), 'src');

function seedCompactChat(options: { convId?: number; projId?: number; botId?: number; retired?: boolean } = {}): {
  convId: number;
  projId: number;
  botId: number;
} {
  const convId = options.convId ?? 11820;
  const projId = options.projId ?? 1;
  const botId = options.botId ?? 182;

  const proj = normalizeProject({ id: projId, name: 'BF1182Proj', work_dir: '/tmp/bf1182', manager_bot_id: botId });
  const bot = normalizeBot({
    id: botId,
    proj_id: projId,
    name: '对话研发',
    role: '前端研发',
    vendor: 'agy',
    model: 'Gemini Neon',
    perm_mode: 'default',
    is_manager: false,
    dm_conv_id: convId,
    ...(options.retired ? { ephemeral: 1, retired_ms: 1_700_000_250_000 } : {}),
  });
  const conv: ConversationItem = {
    id: convId,
    projId,
    title: '对话研发',
    kind: 'dm_human',
    isGroup: false,
    dissolved: false,
    lastSeq: 2,
    lastMsgMs: 1_700_000_200_000,
    memberBotIds: [botId],
  };
  const msgs: ChatMessage[] = [
    {
      id: 8201,
      convId,
      convSeq: 1,
      senderRole: 'user',
      senderName: '我',
      content: '帮我确认一下提交前需要哪些审批步骤？',
      status: 'SENT',
      queueState: 'SENT',
      msgStatus: 'done',
      createdAtMs: 1_700_000_190_000,
      finishedAtMs: 1_700_000_190_040,
    },
    {
      id: 8202,
      convId,
      convSeq: 2,
      senderRole: 'assistant',
      senderBotId: botId,
      senderName: '对话研发',
      content: '已准备好待审批项，请在输入框上方确认。',
      status: 'SENT',
      queueState: 'SENT',
      msgStatus: 'done',
      turnUid: 'turn-1182',
      createdAtMs: 1_700_000_200_000,
      finishedAtMs: 1_700_000_200_080,
    },
  ];

  workspaceStore.projects = [proj];
  workspaceStore.bots = options.retired ? [] : [bot];
  workspaceStore.retiredById = options.retired ? { [botId]: bot } : {};
  chatStore.conversations = [conv];
  chatStore.messagesByConv = { [convId]: msgs };
  routerStore.projId = projId;
  routerStore.convId = convId;
  routerStore.selectedBotId = botId;
  routerStore.activePane = 'chat';

  return { convId, projId, botId };
}

function isCssEmptyEligible(el: Element): boolean {
  return Array.from(el.childNodes).every(
    (n) => n.nodeType === Node.COMMENT_NODE || (n.nodeType === Node.TEXT_NODE && (n.nodeValue ?? '') === ''),
  );
}

describe('P1 BF-1182 (#1517): CompactChatView docks InteractionHost above CompactChatComposer', () => {
  beforeEach(() => {
    resetTestHarness();
    chatStore.resetForHostSwitch();
    streamStore.resetForHostSwitch();
    presenceStore.byBot = {};
    draftsStore.clearAll();
    todosStore.items = [];
    tasksStore.decisions = [];
    workspaceStore.retiredById = {};
    mockRpcTransport(async () => ({ ok: true, result: { ok: true } }));
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
    todosStore.items = [];
    tasksStore.decisions = [];
    workspaceStore.retiredById = {};
  });

  it('1) mounts InteractionHost OUTSIDE .ph-chat-list-host / VirtualMessageList and directly above CompactChatComposer', async () => {
    const { convId, projId, botId } = seedCompactChat();
    const approvalTodo = normalizeTodoItem({
      todo_id: 'td-bf1182-1',
      proj_id: projId,
      conv_id: convId,
      bot_id: botId,
      kind: 'acp_perm',
      title: '运行 pnpm fe:typecheck',
      command: 'pnpm fe:typecheck',
      detail: '确认竖屏审批卡片紧贴输入框上方，不粘在消息流底部',
    })!;
    todosStore.items = [approvalTodo];

    const view = render(CompactChatView, {
      convId,
      projId,
      botId,
      onBack: vi.fn(),
      onOpenBotSpace: vi.fn(),
      onOpenPreviewUrl: vi.fn(),
    });
    await tick();

    const listHost = view.container.querySelector('.ph-chat-list-host');
    const msgList = screen.getByTestId('phone-chat-messages');
    const dock = screen.getByTestId('phone-interaction-dock');
    const approvalDock = screen.getByTestId('chat-approval-dock');
    const card = screen.getByTestId('approval-card-td-bf1182-1');
    const composer = screen.getByTestId('phone-chat-composer');

    expect(listHost).toBeTruthy();
    expect(dock.classList.contains('ph-interaction-dock')).toBe(true);

    // Strictly OUTSIDE message stream & list host
    expect(listHost!.contains(dock)).toBe(false);
    expect(msgList.contains(dock)).toBe(false);
    expect(listHost!.contains(approvalDock)).toBe(false);
    expect(msgList.contains(card)).toBe(false);

    // Card lives inside .ph-interaction-dock
    expect(dock.contains(approvalDock)).toBe(true);
    expect(dock.contains(card)).toBe(true);

    // Directly precedes CompactChatComposer & follows .ph-chat-list-host
    expect(Boolean(listHost!.compareDocumentPosition(dock) & Node.DOCUMENT_POSITION_FOLLOWING)).toBe(true);
    expect(dock.nextElementSibling).toBe(composer);
  });

  it('2) collapses cleanly (:empty with 0 element/text child nodes) when no interaction is active and after settlement', async () => {
    const { convId, projId, botId } = seedCompactChat({ convId: 11821 });

    const view = render(CompactChatView, {
      convId,
      projId,
      botId,
      onBack: vi.fn(),
      onOpenBotSpace: vi.fn(),
      onOpenPreviewUrl: vi.fn(),
    });
    await tick();

    const dock = screen.getByTestId('phone-interaction-dock');
    expect(dock.childElementCount).toBe(0);
    expect(isCssEmptyEligible(dock)).toBe(true);
    expect(dock.matches(':empty')).toBe(true);
    expect(screen.queryByTestId('chat-approval-dock')).toBeNull();

    // Populate pending interaction -> dock renders card
    todosStore.items = [
      normalizeTodoItem({
        todo_id: 'td-bf1182-toggle',
        proj_id: projId,
        conv_id: convId,
        bot_id: botId,
        kind: 'acp_perm',
        title: '临时审批',
        command: 'echo ok',
      })!,
    ];
    await tick();
    expect(dock.childElementCount).toBe(1);
    expect(dock.matches(':empty')).toBe(false);
    expect(screen.getByTestId('approval-card-td-bf1182-toggle')).toBeTruthy();

    // Settle/clear -> dock returns to strictly :empty (0 element & 0 non-empty text nodes)
    todosStore.items = [];
    await tick();
    expect(dock.childElementCount).toBe(0);
    expect(isCssEmptyEligible(dock)).toBe(true);
    expect(dock.matches(':empty')).toBe(true);
    expect(screen.queryByTestId('chat-approval-dock')).toBeNull();
    expect(view.container.querySelector('.ph-chat-list-host')?.contains(dock)).toBe(false);
  });

  it('3) supports multi-item stepper & tall structured question inside .ph-interaction-dock without leaking into VirtualMessageList', async () => {
    const { convId, projId, botId } = seedCompactChat({ convId: 11822 });
    const qTodo = normalizeTodoItem({
      todo_id: 'td-bf1182-q1',
      proj_id: projId,
      conv_id: convId,
      bot_id: botId,
      kind: 'elicitation',
      title: '请选择竖屏交互卡片的默认行为（多选项长卡片测试）',
      detail: '验证长卡片在 .ph-interaction-dock 内可滚动且不会把输入框顶出屏幕',
      options_json: JSON.stringify({
        multi_select: false,
        options: [
          { id: 'opt_a', label: 'A（推荐）紧贴输入框上方停靠', description: '与桌面端 ChatApprovalDock 一致，不随消息流漂浮' },
          { id: 'opt_b', label: 'B 保留高卡片内部滚动边界', description: 'max-height: min(42dvh, 320px) + overflow-y: auto' },
          { id: 'opt_c', label: 'C 无待办时 :empty 零高度折叠', description: '0px 高度且 0px 内边距，不遮挡消息流' },
          { id: 'opt_d', label: 'D 兼容多张卡片步进切换', description: '1 / N 步进器保留在停靠区内部' },
        ],
      }),
    })!;
    const aTodo = normalizeTodoItem({
      todo_id: 'td-bf1182-a2',
      proj_id: projId,
      conv_id: convId,
      bot_id: botId,
      kind: 'acp_perm',
      title: '执行检查',
      command: 'pnpm test',
    })!;
    todosStore.items = [qTodo, aTodo];

    const view = render(CompactChatView, {
      convId,
      projId,
      botId,
      onBack: vi.fn(),
      onOpenBotSpace: vi.fn(),
      onOpenPreviewUrl: vi.fn(),
    });
    await tick();

    const dock = screen.getByTestId('phone-interaction-dock');
    const listHost = view.container.querySelector('.ph-chat-list-host')!;
    const stepper = screen.getByTestId('interaction-stepper');
    expect(dock.contains(stepper)).toBe(true);
    expect(listHost.contains(stepper)).toBe(false);
    expect(screen.getByTestId('interaction-stepper-counter').textContent?.trim()).toBe('1 / 2');

    await fireEvent.click(screen.getByTestId('interaction-stepper-next'));
    await tick();
    expect(screen.getByTestId('interaction-stepper-counter').textContent?.trim()).toBe('2 / 2');
    expect(dock.contains(screen.getByTestId('chat-approval-dock'))).toBe(true);
  });

  it('4) keeps .ph-interaction-dock directly above CompactChatComposer even when RetiredWorkerBanner is mounted', async () => {
    const { convId, projId, botId } = seedCompactChat({ convId: 11823, retired: true });
    todosStore.items = [
      normalizeTodoItem({
        todo_id: 'td-bf1182-retired',
        proj_id: projId,
        conv_id: convId,
        bot_id: botId,
        kind: 'acp_perm',
        title: '归档前确认',
        command: 'echo retired',
      })!,
    ];

    const view = render(CompactChatView, {
      convId,
      projId,
      botId,
      onBack: vi.fn(),
      onOpenBotSpace: vi.fn(),
      onOpenPreviewUrl: vi.fn(),
    });
    await tick();

    const retiredBanner = view.container.querySelector('[data-testid="retired-worker-banner"], .bf-retired-banner');
    const dock = screen.getByTestId('phone-interaction-dock');
    const composer = screen.getByTestId('phone-chat-composer');
    expect(retiredBanner).toBeTruthy();
    expect(Boolean(retiredBanner!.compareDocumentPosition(dock) & Node.DOCUMENT_POSITION_FOLLOWING)).toBe(true);
    expect(dock.nextElementSibling).toBe(composer);
    expect(dock.contains(screen.getByTestId('approval-card-td-bf1182-retired'))).toBe(true);
  });

  it('5) enforces CSS & source contracts: bounded max-height + scroll + :empty collapse + 0 footerSnippet + 0 hardcoded hex/blur', () => {
    const viewSrc = readFileSync(resolve(UI_SRC, 'shells/compact/CompactChatView.svelte'), 'utf8');
    const chatCss = readFileSync(resolve(UI_SRC, 'shells/compact/compact_chat.css'), 'utf8');

    // CompactChatView must not mount InteractionHost inside VirtualMessageList footerSnippet
    expect(viewSrc).not.toMatch(/footerSnippet/);
    // Zero inner whitespace around <InteractionHost ... /> so :empty reliably collapses across all engines
    expect(viewSrc).toMatch(/<div class="ph-interaction-dock" data-testid="phone-interaction-dock"><InteractionHost\b[^\n]+\/><\/div>/);
    expect(viewSrc.split('\n').length).toBeLessThanOrEqual(374);

    // Bounded scrollable dock & :empty zero-height collapse
    const dockBlock = chatCss.match(/\.ph-interaction-dock\s*\{[^}]*\}/s)?.[0] ?? '';
    expect(dockBlock).toMatch(/flex-shrink:\s*0;/);
    expect(dockBlock).toMatch(/max-height:\s*min\(42dvh,\s*320px\);/);
    expect(dockBlock).toMatch(/overflow-y:\s*auto;/);
    expect(dockBlock).toMatch(/overscroll-behavior:\s*contain;/);
    expect(dockBlock).toMatch(/-webkit-overflow-scrolling:\s*touch;/);
    expect(dockBlock).toMatch(/padding:\s*0\s+12px\s+6px;/);
    expect(dockBlock).toMatch(/box-sizing:\s*border-box;/);

    const emptyBlock = chatCss.match(/\.ph-interaction-dock:empty\s*\{[^}]*\}/s)?.[0] ?? '';
    expect(emptyBlock).toMatch(/display:\s*none;/);
    expect(emptyBlock).toMatch(/padding:\s*0;/);

    const innerCardsBlock = chatCss.match(/\.ph-interaction-dock\s+\.bf-cards\s*\{[^}]*\}/s)?.[0] ?? '';
    expect(innerCardsBlock).toMatch(/max-height:\s*none;/);
    expect(innerCardsBlock).toMatch(/overflow:\s*visible;/);
    expect(innerCardsBlock).toMatch(/padding:\s*0;/);

    // CSS hygiene on newly added rules: 0 hardcoded hex/rgba, 0 backdrop-filter
    const allDockCss = `${dockBlock}\n${emptyBlock}\n${innerCardsBlock}`;
    expect(allDockCss).not.toMatch(/#[0-9a-fA-F]{3,8}\b/);
    expect(allDockCss).not.toMatch(/rgba?\(/i);
    expect(allDockCss).not.toMatch(/backdrop-filter/i);
  });
});

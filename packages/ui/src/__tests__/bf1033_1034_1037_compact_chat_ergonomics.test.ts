import { readFileSync } from 'node:fs';
import { resolve } from 'node:path';
import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import * as chatRpcActions from '../bindings/actions/chat_rpc_actions';
import { chatStore, type ChatMessage, type ConversationItem } from '../bindings/chat.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { routerStore } from '../bindings/router.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot, normalizeProject } from '../bindings/workspace_normalizers';
import CompactChatView from '../shells/compact/CompactChatView.svelte';
import { resetTestHarness } from './test_harness';

const UI_SRC = resolve(process.cwd(), 'src');

function seedPortraitChat(convId = 10340, projId = 1, botId = 101): void {
  const proj = normalizeProject({ id: projId, name: 'UXProj', work_dir: '/tmp/ux', manager_bot_id: botId });
  const bot = normalizeBot({
    id: botId,
    proj_id: projId,
    name: '前端架构师',
    role: '前端架构师',
    vendor: 'claude',
    model: 'claude-sonnet-4-6',
    perm_mode: 'default',
    is_manager: true,
    dm_conv_id: convId,
  });
  const conv: ConversationItem = {
    id: convId,
    projId,
    title: '前端架构师',
    kind: 'dm_human',
    isGroup: false,
    dissolved: false,
    lastSeq: 2,
    lastMsgMs: 1_700_000_100_000,
    memberBotIds: [botId],
  };
  const msgs: ChatMessage[] = [
    {
      id: 5001,
      convId,
      convSeq: 1,
      senderRole: 'user',
      senderName: '我',
      content: '请检查移动端交互体验',
      status: 'SENT',
      queueState: 'SENT',
      msgStatus: 'done',
      createdAtMs: 1_700_000_090_000,
      finishedAtMs: 1_700_000_090_050,
    },
    {
      id: 5002,
      convId,
      convSeq: 2,
      senderRole: 'assistant',
      senderBotId: botId,
      senderName: '前端架构师',
      content: '这是可供竖屏局部选中引用的关键结论文本',
      status: 'SENT',
      queueState: 'SENT',
      msgStatus: 'done',
      turnUid: 'turn-1037',
      createdAtMs: 1_700_000_100_000,
      finishedAtMs: 1_700_000_100_100,
    },
  ];
  workspaceStore.projects = [proj];
  workspaceStore.bots = [bot];
  chatStore.conversations = [conv];
  chatStore.messagesByConv = { [convId]: msgs };
  routerStore.projId = projId;
  routerStore.convId = convId;
  routerStore.selectedBotId = botId;
  routerStore.activePane = 'chat';
}

describe('UX-B: BF-1033 Scroll-Btn + BF-1034 Portrait SelectionQuotePill + BF-1037 Chat Ergonomics', () => {
  beforeEach(() => {
    resetTestHarness();
    chatStore.resetForHostSwitch();
    streamStore.resetForHostSwitch();
    presenceStore.byBot = {};
    draftsStore.clearAll();
    document.documentElement.style.removeProperty('--bf-safe-top');
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
    document.documentElement.style.removeProperty('--bf-safe-top');
  });

  it('1) BF-1101 & BF-1037 CSS contracts: centered 40px scroll-btn (left:50% + translateX(-50%)), >=36-40px mobile touch targets with touch-action:manipulation, and CompactChatView <=374L', () => {
    const chatCss = readFileSync(resolve(UI_SRC, 'shells/compact/compact_chat.css'), 'utf8');
    const bubbleCss = readFileSync(resolve(UI_SRC, 'components/chat/message_bubble.css'), 'utf8');
    const viewSrc = readFileSync(resolve(UI_SRC, 'shells/compact/CompactChatView.svelte'), 'utf8');

    // BF-1101: restored centered >=40px circular scroll-to-bottom button (left:50% + translateX(-50%), never right-shifted)
    expect(chatCss).toMatch(/\.ph-scroll-bottom-btn\s*\{[^}]*left:\s*50%;[^}]*right:\s*auto;[^}]*bottom:\s*12px;[^}]*transform:\s*translateX\(-50%\);/s);
    expect(chatCss).toMatch(/\.ph-scroll-bottom-btn\s*\{[^}]*width:\s*40px;[^}]*height:\s*40px;[^}]*touch-action:\s*manipulation;/s);
    expect(chatCss).not.toMatch(/\.ph-scroll-bottom-btn\s*\{[^}]*right:\s*14px;/s);

    // BF-1037: >=36-40px mobile touch targets + touch-action: manipulation
    expect(chatCss).toMatch(/\.ph-queued-promote\s*\{[^}]*width:\s*28px;[^}]*height:\s*28px;[^}]*touch-action:\s*manipulation;/s);
    expect(chatCss).toMatch(/\.ph-queued-withdraw\s*\{[^}]*width:\s*28px;[^}]*height:\s*28px;[^}]*touch-action:\s*manipulation;/s);
    expect(chatCss).toMatch(/\.ph-queued-promote::after,\s*\.ph-queued-withdraw::after\s*\{[^}]*inset:\s*-6px;/s);
    expect(chatCss).toMatch(/\.ph-quote-bar-clear\s*\{[^}]*min-width:\s*36px;[^}]*min-height:\s*36px;[^}]*touch-action:\s*manipulation;/s);
    const telCss = readFileSync(resolve(UI_SRC, 'components/chat/composer_telemetry_pill.css'), 'utf8');
    expect(telCss).toMatch(/\.ph-composer-controls\s+\.bf-cp-tel\s*\{[^}]*min-width:\s*36px;[^}]*min-height:\s*36px;[^}]*touch-action:\s*manipulation;/s);
    expect(bubbleCss).toMatch(/\.bf-qa-btn\s*\{[^}]*touch-action:\s*manipulation;/s);
    expect(bubbleCss).toMatch(/\.bf-bubble-row\.is-compact\s+\.bf-qa-btn\s*\{[^}]*min-height:\s*36px;[^}]*min-width:\s*36px;/s);
    expect(bubbleCss).toMatch(/@media\s*\(pointer:\s*coarse\),\s*\(max-width:\s*760px\)\s*\{[^}]*\.bf-qa-btn\s*\{[^}]*min-height:\s*36px;[^}]*min-width:\s*36px;/s);

    // CompactChatView hard line-count budget <= 374L
    expect(viewSrc.split('\n').length).toBeLessThanOrEqual(374);
  });

  it('2) BF-1034: CompactChatView mounts shared SelectionQuotePill, clamps above --bf-safe-top, and quotes selection into portrait draft bar', async () => {
    seedPortraitChat(10340, 1, 101);
    document.documentElement.style.setProperty('--bf-safe-top', '59px');
    const view = render(CompactChatView, {
      convId: 10340,
      projId: 1,
      botId: 101,
      onBack: vi.fn(),
      onOpenBotSpace: vi.fn(),
      onOpenPreviewUrl: vi.fn(),
    });
    await tick();

    const body = view.container.querySelector<HTMLElement>('[data-msg-id="5002"] .bf-bubble-body');
    expect(body).toBeTruthy();
    const textNode = document.createTextNode('可供竖屏局部选中引用的关键结论');
    body!.appendChild(textNode);

    const mockRange = {
      startContainer: textNode,
      endContainer: textNode,
      getBoundingClientRect: () => ({ top: 10, bottom: 26, left: 40, right: 200, width: 160, height: 16 }),
    };
    const removeAllRanges = vi.fn();
    vi.spyOn(window, 'getSelection').mockReturnValue({
      isCollapsed: false,
      rangeCount: 1,
      anchorNode: textNode,
      focusNode: textNode,
      toString: () => '可供竖屏局部选中引用的关键结论',
      getRangeAt: () => mockRange,
      removeAllRanges,
    } as unknown as Selection);

    await fireEvent.mouseUp(view.container.querySelector('.ph-chat-list-host')!);
    await tick();

    const pill = document.querySelector<HTMLElement>('[data-testid="selection-quote-pill"]');
    expect(pill).toBeTruthy();
    expect(Number.parseFloat(pill!.style.top)).toBeGreaterThanOrEqual(67);

    await fireEvent.click(document.querySelector('[data-testid="selection-quote-btn"]')!);
    await tick();

    expect(draftsStore.get(10340)?.replyTo?.snippet).toContain('可供竖屏局部选中引用的关键结论');
    expect(removeAllRanges).toHaveBeenCalled();
    expect(screen.getByTestId('phone-composer-quote-bar').textContent).toContain('可供竖屏局部选中引用的关键结论');
    view.unmount();
  });

  it('3) BF-1037(a): touch scroll >16px on chat stream blurs focused composer input while <=16px tap does not', async () => {
    seedPortraitChat(10340, 1, 101);
    const view = render(CompactChatView, {
      convId: 10340,
      projId: 1,
      botId: 101,
      onBack: vi.fn(),
      onOpenBotSpace: vi.fn(),
      onOpenPreviewUrl: vi.fn(),
    });
    await tick();

    const input = screen.getByTestId('phone-composer-input') as HTMLTextAreaElement;
    const host = view.container.querySelector<HTMLElement>('.ph-chat-list-host')!;
    input.focus();
    expect(document.activeElement).toBe(input);

    // Small <=16px vertical jitter must NOT dismiss keyboard
    await fireEvent.touchStart(host, { touches: [{ clientY: 200 }] });
    await fireEvent.touchMove(host, { touches: [{ clientY: 212 }] });
    expect(document.activeElement).toBe(input);

    // Vertical drag >16px blurs focused composer textarea
    await fireEvent.touchMove(host, { touches: [{ clientY: 224 }] });
    expect(document.activeElement).not.toBe(input);
    view.unmount();
  });

  it('4) BF-1037(b): double-tap lock prevents duplicate stop & retry RPC calls while in flight', async () => {
    seedPortraitChat(10340, 1, 101);
    streamStore.beginOptimisticSend(10340, { botId: 101 });

    let resolveStop!: () => void;
    const stopSpy = vi.spyOn(chatStore, 'stopActiveTurn').mockImplementation(
      () => new Promise<void>((res) => { resolveStop = res; }),
    );
    let resolveContinue!: () => void;
    const continueSpy = vi.spyOn(chatRpcActions, 'continueChatMessageRpc').mockImplementation(
      () => new Promise<void>((res) => { resolveContinue = res; }),
    );

    const view = render(CompactChatView, {
      convId: 10340,
      projId: 1,
      botId: 101,
      onBack: vi.fn(),
      onOpenBotSpace: vi.fn(),
      onOpenPreviewUrl: vi.fn(),
    });
    await tick();

    // Rapid double-tap on Stop dispatches ONLY 1 stopActiveTurn call
    const stopBtn = screen.getByTestId('phone-composer-stop-btn');
    await fireEvent.click(stopBtn);
    await fireEvent.click(stopBtn);
    expect(stopSpy).toHaveBeenCalledTimes(1);
    resolveStop();
    await tick();

    // Rapid double-tap on Retry dispatches ONLY 1 continueChatMessageRpc call
    const retryBtn = screen.getByTestId('phone-msg-retry-5002');
    await fireEvent.click(retryBtn);
    await fireEvent.click(retryBtn);
    expect(continueSpy).toHaveBeenCalledTimes(1);
    resolveContinue();
    await tick();
    view.unmount();
  });
});

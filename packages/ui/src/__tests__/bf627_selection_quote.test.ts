import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { chatStore } from '../bindings/chat.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { routerStore } from '../bindings/router.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { workspaceStore, type BotItem } from '../bindings/workspace.svelte';
import ChatPane from '../components/chat/ChatPane.svelte';
import type { ChatPaneSendPayload } from '../components/chat/bot_perspective';
import {
  clampPillPosition,
  formatPartialQuoteSnippet,
  getSelectionQuoteShortcutHint,
} from '../components/chat/selection_quote';

const CONV_ID = 62701;
const BOT_ID = 6271;

function makeBot(): BotItem {
  return {
    id: BOT_ID,
    projId: 1,
    groupId: null,
    name: 'ArchitectBot',
    role: 'Architect',
    vendor: 'claude',
    model: 'claude-sonnet-4-5',
    reasoningTier: 'high',
    permMode: 'default',
    isManager: true,
    sortOrder: 0,
    hidden: false,
    pinned: false,
    handoffSummary: '',
    execDeviceId: 'dev-local',
    bindEpoch: 1,
    extraDirs: [],
  };
}

function seedChat(): void {
  routerStore.activePane = 'chat';
  routerStore.projId = 1;
  routerStore.convId = CONV_ID;
  routerStore.selectedBotId = BOT_ID;
  workspaceStore.projects = [
    {
      id: 1,
      projUid: 'proj-bf627',
      name: 'BF627 Project',
      description: '',
      workspacePath: '/workspace/bf627',
      managerBotId: BOT_ID,
      archived: false,
      stages: [],
      homeModulesOrder: [],
    },
  ];
  workspaceStore.bots = [makeBot()];
  chatStore.conversations = [
    {
      id: CONV_ID,
      projId: 1,
      title: 'ArchitectBot',
      isGroup: false,
      memberBotIds: [BOT_ID],
      pinned: false,
      dissolved: false,
    },
  ];
  chatStore.messagesByConv = {
    [CONV_ID]: [
      {
        id: 101,
        convId: CONV_ID,
        convSeq: 1,
        senderRole: 'assistant',
        senderBotId: BOT_ID,
        senderName: 'ArchitectBot',
        content: 'Alpha prefix CRITICAL_SNIPPET_ONE trailing text for message one.',
        status: 'SENT',
        createdAtMs: 1_700_000_001_000,
      },
      {
        id: 102,
        convId: CONV_ID,
        convSeq: 2,
        senderRole: 'user',
        senderName: '我',
        content: 'User prefix SECOND_EXCERPT_TWO trailing text for message two.',
        status: 'SENT',
        createdAtMs: 1_700_000_002_000,
      },
    ],
  };
}

function findTextNodeContaining(root: HTMLElement, needle: string): Text {
  const walker = document.createTreeWalker(root, NodeFilter.SHOW_TEXT);
  let cur = walker.nextNode();
  while (cur) {
    if (cur.textContent && cur.textContent.includes(needle)) {
      return cur as Text;
    }
    cur = walker.nextNode();
  }
  throw new Error(`Text node containing "${needle}" not found`);
}

function selectSubstringInBubble(bubbleTestId: string, substring: string): Range {
  const bubble = screen.getByTestId(bubbleTestId);
  const textNode = findTextNodeContaining(bubble, substring);
  const start = textNode.textContent!.indexOf(substring);
  const range = document.createRange();
  range.setStart(textNode, start);
  range.setEnd(textNode, start + substring.length);
  range.getBoundingClientRect = () =>
    ({
      top: 120,
      bottom: 140,
      left: 200,
      right: 360,
      width: 160,
      height: 20,
      x: 200,
      y: 120,
      toJSON: () => ({}),
    }) as DOMRect;
  const sel = window.getSelection()!;
  sel.removeAllRanges();
  sel.addRange(range);
  return range;
}

describe('BF-627: Desktop Partial Text-Selection Quote (Ctrl+L / ⌘L, no Side Question)', () => {
  beforeEach(() => {
    draftsStore.clearAll();
    streamStore.clearConv(CONV_ID);
    window.getSelection()?.removeAllRanges();
    seedChat();
  });

  afterEach(() => {
    window.getSelection()?.removeAllRanges();
    draftsStore.clearAll();
    chatStore.messagesByConv = {};
    chatStore.conversations = [];
  });

  it('pure helpers format shortcut hints, normalize snippets, and clamp pill within viewport', () => {
    expect(getSelectionQuoteShortcutHint(false)).toBe('Ctrl+L');
    expect(getSelectionQuoteShortcutHint(true)).toBe('⌘L');
    expect(formatPartialQuoteSnippet('  hello\n   world  ')).toBe('hello world');

    const below = clampPillPosition(
      { top: 100, bottom: 120, left: 200, right: 320, width: 120, height: 20 },
      { width: 800, height: 600 },
    );
    expect(below.placement).toBe('below');
    expect(below.y).toBe(128);

    const above = clampPillPosition(
      { top: 560, bottom: 585, left: 10, right: 40, width: 30, height: 25 },
      { width: 800, height: 600 },
    );
    expect(above.placement).toBe('above');
    expect(above.x).toBeGreaterThanOrEqual(8);
    expect(above.y).toBeLessThan(560);
  });

  it('selecting text inside a bubble shows ONLY 引用 + Ctrl+L pill (no Side Question), and clicking 引用 quotes ONLY the snippet', async () => {
    const view = render(ChatPane, { projId: 1, convId: CONV_ID });
    await tick();

    const listWrap = view.container.querySelector('.bf-list') as HTMLElement;
    selectSubstringInBubble('msg-bubble-101', 'CRITICAL_SNIPPET_ONE');
    await fireEvent.mouseUp(listWrap);
    await tick();

    const pill = screen.getByTestId('selection-quote-pill');
    expect(pill).toBeTruthy();
    expect(pill.textContent).toContain('引用');
    expect(screen.getByTestId('selection-quote-kbd').textContent).toMatch(/Ctrl\+L|⌘L/);
    // Strictly NO Side Question / 旁路侧问 button (BF-716: dual-action 引用 + 复制选中 pill)
    const pillButtons = pill.querySelectorAll('button');
    expect(pillButtons).toHaveLength(2);
    expect(screen.getByTestId('selection-quote-btn')).toBeTruthy();
    expect(screen.getByTestId('selection-copy-btn')).toBeTruthy();
    expect(pill.textContent).not.toMatch(/侧问|旁路|Side Question|Ask/i);

    const btn = screen.getByTestId('selection-quote-btn');
    const mdEv = new MouseEvent('mousedown', { bubbles: true, cancelable: true });
    btn.dispatchEvent(mdEv);
    expect(mdEv.defaultPrevented).toBe(true);

    await fireEvent.click(btn);
    await tick();

    // Pill dismissed & DOM selection cleared
    expect(screen.queryByTestId('selection-quote-pill')).toBeNull();
    expect(window.getSelection()?.toString()).toBe('');

    // Composer quote bar contains ONLY the selected snippet, NOT full message text
    const quoteBar = screen.getByTestId('composer-quote-bar');
    expect(quoteBar.textContent).toContain('ArchitectBot');
    expect(quoteBar.textContent).toContain('CRITICAL_SNIPPET_ONE');
    expect(quoteBar.textContent).not.toContain('Alpha prefix');
    expect(quoteBar.textContent).not.toContain('trailing text');
    expect(draftsStore.get(CONV_ID).replyTo?.msgId).toBe(101);
    expect(draftsStore.get(CONV_ID).replyTo?.isPartial).toBe(true);
    expect(document.activeElement).toBe(screen.getByTestId('composer-textarea'));

    view.unmount();
  });

  it('Ctrl+L quotes selected snippet, prevents default, and supports stacking multiple partial quotes into send payload', async () => {
    const sentPayloads: ChatPaneSendPayload[] = [];
    const view = render(ChatPane, {
      projId: 1,
      convId: CONV_ID,
      onSendMessage: async (payload: ChatPaneSendPayload) => {
        sentPayloads.push(payload);
      },
    });
    await tick();

    const listWrap = view.container.querySelector('.bf-list') as HTMLElement;

    // 1st partial quote via pill click
    selectSubstringInBubble('msg-bubble-101', 'CRITICAL_SNIPPET_ONE');
    await fireEvent.mouseUp(listWrap);
    await tick();
    await fireEvent.click(screen.getByTestId('selection-quote-btn'));
    await tick();

    // 2nd partial quote via Ctrl+L shortcut
    selectSubstringInBubble('msg-bubble-102', 'SECOND_EXCERPT_TWO');
    await fireEvent.mouseUp(listWrap);
    await tick();
    expect(screen.getByTestId('selection-quote-pill')).toBeTruthy();

    const keyEv = new KeyboardEvent('keydown', {
      key: 'l',
      ctrlKey: true,
      bubbles: true,
      cancelable: true,
    });
    window.dispatchEvent(keyEv);
    await tick();

    expect(keyEv.defaultPrevented).toBe(true);
    expect(screen.queryByTestId('selection-quote-pill')).toBeNull();
    expect(document.activeElement).toBe(screen.getByTestId('composer-textarea'));

    // Both partial quotes stacked cleanly in composer quote queue
    const quoteBar = screen.getByTestId('composer-quote-bar');
    expect(quoteBar.getAttribute('data-quote-count')).toBe('2');
    expect(screen.getByTestId('composer-quote-item-0').textContent).toContain('CRITICAL_SNIPPET_ONE');
    expect(screen.getByTestId('composer-quote-item-1').textContent).toContain('SECOND_EXCERPT_TWO');
    expect(quoteBar.textContent).not.toContain('Alpha prefix');
    expect(quoteBar.textContent).not.toContain('User prefix');

    // Submit message and verify both partial excerpts are included cleanly
    const textarea = screen.getByTestId('composer-textarea') as HTMLTextAreaElement;
    await fireEvent.input(textarea, { target: { value: '请对比这两处片段' } });
    await fireEvent.click(screen.getByTestId('composer-send-btn'));
    await waitFor(() => expect(sentPayloads).toHaveLength(1));

    const sentText = sentPayloads[0]!.text;
    expect(sentText).toContain('> ArchitectBot: CRITICAL_SNIPPET_ONE');
    expect(sentText).toContain('> 我: SECOND_EXCERPT_TWO');
    expect(sentText).toContain('请对比这两处片段');
    expect(sentText).not.toContain('Alpha prefix');
    expect(sentText).not.toContain('User prefix');

    view.unmount();
  });

  it('ignores selection inside composer textarea or collapsed cursor, and dismisses pill on Escape or scroll', async () => {
    const view = render(ChatPane, { projId: 1, convId: CONV_ID });
    await tick();

    const listWrap = view.container.querySelector('.bf-list') as HTMLElement;
    const textarea = screen.getByTestId('composer-textarea') as HTMLTextAreaElement;
    textarea.value = 'draft text inside composer';
    textarea.focus();
    textarea.setSelectionRange(0, 10);

    // Selection inside textarea must NOT show pill
    const taRange = document.createRange();
    taRange.selectNodeContents(textarea);
    const sel = window.getSelection()!;
    sel.removeAllRanges();
    sel.addRange(taRange);
    await fireEvent.mouseUp(listWrap);
    await tick();
    expect(screen.queryByTestId('selection-quote-pill')).toBeNull();

    // Collapsed cursor inside bubble must NOT show pill
    const bubble = screen.getByTestId('msg-bubble-101');
    const tn = findTextNodeContaining(bubble, 'CRITICAL_SNIPPET_ONE');
    const collapsed = document.createRange();
    collapsed.setStart(tn, 3);
    collapsed.setEnd(tn, 3);
    sel.removeAllRanges();
    sel.addRange(collapsed);
    await fireEvent.mouseUp(listWrap);
    await tick();
    expect(screen.queryByTestId('selection-quote-pill')).toBeNull();

    // Non-empty selection shows pill -> Escape dismisses pill
    selectSubstringInBubble('msg-bubble-101', 'CRITICAL_SNIPPET_ONE');
    await fireEvent.mouseUp(listWrap);
    await tick();
    expect(screen.getByTestId('selection-quote-pill')).toBeTruthy();

    const escEv = new KeyboardEvent('keydown', { key: 'Escape', bubbles: true, cancelable: true });
    window.dispatchEvent(escEv);
    await tick();
    expect(escEv.defaultPrevented).toBe(true);
    expect(screen.queryByTestId('selection-quote-pill')).toBeNull();

    // Show again -> scroll dismisses pill
    selectSubstringInBubble('msg-bubble-101', 'CRITICAL_SNIPPET_ONE');
    await fireEvent.mouseUp(listWrap);
    await tick();
    expect(screen.getByTestId('selection-quote-pill')).toBeTruthy();

    const scrollEl = view.container.querySelector('.bf-virtual-list') as HTMLElement;
    scrollEl.dispatchEvent(new Event('scroll', { bubbles: false }));
    await tick();
    expect(screen.queryByTestId('selection-quote-pill')).toBeNull();

    view.unmount();
  });
});

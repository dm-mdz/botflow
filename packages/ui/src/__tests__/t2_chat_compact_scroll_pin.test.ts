/**
 * L1 jsdom component suite (R3 B1 + T2-M07):
 * Verifies exact non-zero viewport scroll-pin (`clientHeight=600, scrollHeight=1420 -> scrollTop=820`),
 * exact 179/180/181px back-to-bottom threshold, hot re-entry, quote/reference jump,
 * reading-mode no-yank across streaming/IME, and click-to-re-pin on mounted UI components.
 */
import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { chatStore, type ChatMessage } from '../bindings/chat.svelte';
import { connStore } from '../bindings/conn.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { ChatPane, VirtualMessageList, type ChatTimelineMsg } from '../components/chat';
import CompactChatView from '../shells/compact/CompactChatView.svelte';
import { resetTestHarness } from './test_harness';

function makeChatMessages(count: number, convId: number): ChatMessage[] {
  return Array.from({ length: count }, (_, idx) => ({
    id: idx + 1,
    convId,
    convSeq: idx + 1,
    senderRole: idx % 2 === 0 ? 'user' : 'assistant',
    senderName: idx % 2 === 0 ? 'User' : 'Bot',
    content: `msg-${convId}-${idx + 1}`,
    status: 'SENT',
    msgStatus: 'done',
    createdAtMs: 1_700_000_000_000 + idx * 1000,
  }));
}

function makeTimelineMessages(count: number, convId: number): ChatTimelineMsg[] {
  return makeChatMessages(count, convId).map((m) => ({
    key: `msg:${m.id}`,
    ...m,
  }));
}

describe('T2-S2 R3 B1 & Scroll-Pin Continuity (L1 jsdom)', () => {
  beforeEach(() => {
    resetTestHarness();
    prefsStore.setLang('zh-CN');
    connStore.status = 'connected';
    workspaceStore.projects = [
      {
        id: 1,
        projUid: 'p-1',
        name: 'BotFlow',
        description: '',
        workspacePath: '/tmp/bf',
        archived: false,
        managerBotId: 11,
        stages: [],
        homeModulesOrder: [],
      },
    ];
    workspaceStore.bots = [
      {
        id: 11,
        botUid: 'b-11',
        projId: 1,
        groupId: null,
        name: '总监',
        role: '管理',
        vendor: 'agy',
        model: 'Gemini Neon',
        reasoningTier: '高',
        permMode: 'default',
        isManager: true,
        orgRole: 'worker',
        sortOrder: 0,
        hidden: false,
        pinned: true,
        handoffSummary: '',
        execDeviceId: 'dev-mac',
        bindEpoch: 1,
        extraDirs: [],
        dmConvId: 9101,
      },
    ];
    chatStore.conversations = [
      { id: 9101, projId: 1, title: 'ConvA', isGroup: false, dissolved: false, memberBotIds: [11] },
      { id: 9102, projId: 1, title: 'ConvB', isGroup: false, dissolved: false, memberBotIds: [11] },
    ];
    chatStore.messagesByConv = {
      9101: makeChatMessages(36, 9101),
      9102: makeChatMessages(8, 9102),
    };
    window.bfHost = {
      isControlOnly: true,
      formFactor: 'phone',
      triggerHaptic: vi.fn(async () => ({ ok: true })),
      onMemoryPressure: vi.fn(() => () => undefined),
      onViewportMetrics: vi.fn(() => () => undefined),
    };
  });

  afterEach(() => {
    delete window.bfHost;
  });

  it('R3 B1 non-zero viewport: clientHeight=600, scrollHeight=1420, scrollTop=600 -> keyboard lift pins to exact 820 (distanceFromBottom === 0)', async () => {
    const appHost = document.createElement('div');
    appHost.className = 'bf-app';
    appHost.style.setProperty('--bf-kb-height', '0px');
    appHost.style.setProperty('--bf-safe-bottom', '20px');
    document.body.appendChild(appHost);

    try {
      const view = render(CompactChatView, {
        target: appHost,
        props: {
          convId: 9101,
          projId: 1,
          botId: 11,
          onBack: () => undefined,
          onOpenBotSpace: () => undefined,
          onOpenPreviewUrl: () => undefined,
          onOpenVoiceSheet: () => undefined,
        },
      });
      const phoneChat = screen.getByTestId('phone-chat-view');
      const streamEl = screen.getByTestId('phone-chat-messages');
      Object.defineProperty(streamEl, 'clientHeight', { configurable: true, value: 600 });
      Object.defineProperty(streamEl, 'scrollHeight', { configurable: true, value: 1420 });
      streamEl.scrollTop = 600;
      expect(phoneChat.getAttribute('data-kb-height')).toBe('0');

      appHost.style.setProperty('--bf-kb-height', '300px');
      await waitFor(() => {
        expect(phoneChat.getAttribute('data-kb-height')).toBe('300');
      });
      await waitFor(() => {
        expect(streamEl.scrollTop).toBe(820);
      });
      const distanceFromBottom = Math.max(0, streamEl.scrollHeight - (streamEl.scrollTop + streamEl.clientHeight));
      expect(distanceFromBottom).toBe(0);
      view.unmount();
    } finally {
      appHost.remove();
    }
  });

  it('mounted CompactChatView enforces exact 179/180/181px back-to-bottom button visibility & click re-pins cleanly', async () => {
    const view = render(CompactChatView, {
      props: {
        convId: 9101,
        projId: 1,
        botId: 11,
        onBack: () => undefined,
        onOpenBotSpace: () => undefined,
        onOpenPreviewUrl: () => undefined,
        onOpenVoiceSheet: () => undefined,
      },
    });
    const streamEl = screen.getByTestId('phone-chat-messages');
    Object.defineProperty(streamEl, 'clientHeight', { configurable: true, value: 500 });
    Object.defineProperty(streamEl, 'scrollHeight', { configurable: true, value: 2500 });

    // Start pinned at bottom (maxTop = 2000), then unpin upward
    streamEl.scrollTop = 2000;
    await fireEvent.wheel(streamEl, { deltaY: -120 });
    await tick();
    expect(streamEl.getAttribute('data-pinned')).toBe('false');

    // dist = 179 -> button hidden
    streamEl.scrollTop = 1821;
    await fireEvent.scroll(streamEl);
    await tick();
    expect(screen.queryByTestId('phone-scroll-bottom-btn')).toBeNull();

    // dist = 180 -> button visible
    streamEl.scrollTop = 1820;
    await fireEvent.scroll(streamEl);
    await tick();
    expect(screen.getByTestId('phone-scroll-bottom-btn')).toBeTruthy();

    // dist = 181 -> button visible
    streamEl.scrollTop = 1819;
    await fireEvent.scroll(streamEl);
    await tick();
    const backBtn = screen.getByTestId('phone-scroll-bottom-btn');
    expect(backBtn).toBeTruthy();

    // Click back-to-bottom -> snaps to 2000 and re-pins
    await fireEvent.click(backBtn);
    await tick();
    expect(streamEl.scrollTop).toBe(2000);
    expect(streamEl.getAttribute('data-pinned')).toBe('true');
    expect(screen.queryByTestId('phone-scroll-bottom-btn')).toBeNull();
    view.unmount();
  });

  it('hot re-entry restores bottom pin on warm cached conversation switch (ConvA -> ConvB -> ConvA)', async () => {
    const view = render(CompactChatView, {
      props: {
        convId: 9101,
        projId: 1,
        botId: 11,
        onBack: () => undefined,
        onOpenBotSpace: () => undefined,
        onOpenPreviewUrl: () => undefined,
        onOpenVoiceSheet: () => undefined,
      },
    });
    const streamEl = screen.getByTestId('phone-chat-messages');
    Object.defineProperty(streamEl, 'clientHeight', { configurable: true, value: 500 });
    Object.defineProperty(streamEl, 'scrollHeight', { configurable: true, value: 2400 });

    // Unpin in ConvA
    streamEl.scrollTop = 1200;
    await fireEvent.wheel(streamEl, { deltaY: -100 });
    await fireEvent.scroll(streamEl);
    await tick();
    expect(streamEl.getAttribute('data-pinned')).toBe('false');

    // Switch to ConvB then hot re-enter warm ConvA
    await view.rerender({
      convId: 9102,
      projId: 1,
      botId: 11,
      onBack: () => undefined,
      onOpenBotSpace: () => undefined,
      onOpenPreviewUrl: () => undefined,
      onOpenVoiceSheet: () => undefined,
    });
    await tick();
    await view.rerender({
      convId: 9101,
      projId: 1,
      botId: 11,
      onBack: () => undefined,
      onOpenBotSpace: () => undefined,
      onOpenPreviewUrl: () => undefined,
      onOpenVoiceSheet: () => undefined,
    });
    await tick();
    expect(streamEl.getAttribute('data-pinned')).toBe('true');
    expect(streamEl.scrollTop).toBe(1900);
    view.unmount();
  });

  it('quote/reference jump holds reading mode across incoming messages & IME lift until explicit re-pin', async () => {
    const items = makeTimelineMessages(36, 9101);
    const view = render(VirtualMessageList, {
      props: {
        items,
        listKey: 'quote-jump:9101',
        viewportHeight: 500,
      },
    });
    const listEl = view.container.querySelector('.bf-virtual-list') as HTMLDivElement;
    Object.defineProperty(listEl, 'clientHeight', { configurable: true, value: 500 });
    Object.defineProperty(listEl, 'scrollHeight', { configurable: true, value: 3000 });

    // Jump to historical message index 4 (quote/reference jump)
    view.component.scrollToIndex(4);
    await tick();
    expect(listEl.getAttribute('data-pinned')).toBe('false');
    const anchorTop = listEl.scrollTop;

    // Append new streaming message while user is reading historical target -> MUST NOT yank to bottom
    const nextItems: ChatTimelineMsg[] = [
      ...items,
      {
        key: 'msg:37',
        id: 37,
        convId: 9101,
        convSeq: 37,
        senderRole: 'assistant',
        senderName: 'Bot',
        content: 'fresh streaming chunk',
        status: 'SENT',
        msgStatus: 'streaming',
        streaming: true,
        createdAtMs: 1_700_000_099_000,
      },
    ];
    await view.rerender({ items: nextItems, listKey: 'quote-jump:9101', viewportHeight: 500 });
    await tick();
    expect(listEl.getAttribute('data-pinned')).toBe('false');
    expect(listEl.scrollTop).toBe(anchorTop);

    // Explicit scrollToBottom re-pins to exact bottom (3000 - 500 = 2500)
    view.component.scrollToBottom(false);
    await tick();
    expect(listEl.getAttribute('data-pinned')).toBe('true');
    expect(listEl.scrollTop).toBe(2500);
    view.unmount();

    // Confirm mounted ChatPane also keeps reading mode pinned=false on IME lift
    const appHost = document.createElement('div');
    appHost.className = 'bf-app';
    appHost.style.setProperty('--bf-kb-height', '0px');
    document.body.appendChild(appHost);
    try {
      const pane = render(ChatPane, { target: appHost, props: { projId: 1, convId: 9101 } });
      const paneList = pane.container.querySelector('.bf-virtual-list') as HTMLDivElement;
      Object.defineProperty(paneList, 'clientHeight', { configurable: true, value: 500 });
      Object.defineProperty(paneList, 'scrollHeight', { configurable: true, value: 3000 });
      paneList.scrollTop = 1000;
      await fireEvent.wheel(paneList, { deltaY: -80 });
      await fireEvent.scroll(paneList);
      await tick();
      expect(paneList.getAttribute('data-pinned')).toBe('false');

      appHost.style.setProperty('--bf-kb-height', '310px');
      await tick();
      expect(paneList.scrollTop).toBe(1000);
      expect(paneList.getAttribute('data-pinned')).toBe('false');
      pane.unmount();
    } finally {
      appHost.remove();
    }
  });
});

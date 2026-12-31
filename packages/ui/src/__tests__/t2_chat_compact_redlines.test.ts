import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import {
  insertVoiceTranscriptIntoDraft,
  mergeVoiceTextAtCursor,
} from '../bindings/actions/voice_rpc_actions';
import { chatStore } from '../bindings/chat.svelte';
import { connStore } from '../bindings/conn.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import ChatPane from '../components/chat/ChatPane.svelte';
import VirtualMessageList from '../components/chat/VirtualMessageList.svelte';
import type { ChatTimelineMsg } from '../components/chat/chat_timeline_merge';
import {
  SCROLL_BTN_THRESHOLD_PX,
  isFarFromBottom,
  shouldPinOnKeyboardGrow,
} from '../components/chat/virtual_list_helper';
import CompactChatComposer from '../shells/compact/CompactChatComposer.svelte';
import CompactShell from '../shells/compact/CompactShell.svelte';
import { DEFAULT_PHONE_METRICS } from '../shells/compact/compact_types';
import { resetTestHarness } from './test_harness';

const HERE = path.dirname(fileURLToPath(import.meta.url));
const SRC_ROOT = path.resolve(HERE, '..');

function readSrc(relPath: string): string {
  return fs.readFileSync(path.join(SRC_ROOT, relPath), 'utf8');
}

function makeMessages(count: number, convId = 8101): ChatTimelineMsg[] {
  return Array.from({ length: count }, (_, idx) => ({
    key: `msg:${idx + 1}`,
    id: idx + 1,
    convId,
    convSeq: idx + 1,
    senderRole: idx % 2 === 0 ? 'user' : 'assistant',
    senderName: idx % 2 === 0 ? 'User' : 'Bot',
    content: `message-${idx + 1}`,
    status: 'SENT',
    msgStatus: 'done',
    createdAtMs: 1_700_000_000_000 + idx * 1000,
  }));
}

describe('Train 2 Slice 2: BF-ARCH-23 Demolition, 179/180/181px Threshold, IME No-Yank, Voice & Router SSOT', () => {
  beforeEach(() => {
    resetTestHarness();
    prefsStore.setLang('zh-CN');
    connStore.status = 'connected';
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

  it('BF-ARCH-23 + BF-1168: CompactChatComposer mounts unified ComposerTelemetryPill (0 dead compact_composer_ring, true-zero idle ring)', () => {
    const composerSrc = readSrc('shells/compact/CompactChatComposer.svelte');
    expect(composerSrc).not.toContain('0.28');
    expect(composerSrc).not.toContain('0.06');
    expect(composerSrc).not.toContain('compact_composer_ring');
    expect(composerSrc).toContain('<ComposerTelemetryPill');
    expect(fs.existsSync(path.join(SRC_ROOT, 'shells/compact/compact_composer_ring.ts'))).toBe(false);

    render(CompactChatComposer, {
      props: {
        convId: 8101,
        draftText: '',
        isStreaming: false,
        sending: false,
        sendError: null,
        modelChipLabel: 'Neon',
        permLabel: '默认',
        contextUsed: 0,
        contextSize: 0,
        onDraftChange: vi.fn(),
        onSend: vi.fn(),
        onStop: vi.fn(),
        onOpenAttach: vi.fn(),
        onOpenVoiceSheet: vi.fn(),
      },
    });
    const pill = screen.getByTestId('composer-telemetry-pill');
    expect(pill.getAttribute('data-context-used')).toBe('0');
    expect(pill.getAttribute('data-context-tone')).toBe('idle');
    const arc = screen.getByTestId('composer-context-ring-arc');
    expect(arc.getAttribute('stroke-dashoffset')).toBe('47.124');
  });

  it('BF-ARCH-23: Back-to-bottom threshold is exact >= 180px (179=false, 180=true, 181=true) in helper & VirtualMessageList', async () => {
    expect(SCROLL_BTN_THRESHOLD_PX).toBe(180);
    expect(isFarFromBottom(179, false)).toBe(false);
    expect(isFarFromBottom(180, false)).toBe(true);
    expect(isFarFromBottom(181, false)).toBe(true);
    expect(isFarFromBottom(240, true)).toBe(false);

    const farStates: boolean[] = [];
    const view = render(VirtualMessageList, {
      props: {
        items: makeMessages(12),
        listKey: 'thresh:180',
        viewportHeight: 500,
        onFarFromBottomChange: (far: boolean) => farStates.push(far),
      },
    });
    const listEl = view.container.querySelector('.bf-virtual-list') as HTMLDivElement;
    Object.defineProperty(listEl, 'clientHeight', { configurable: true, value: 500 });
    Object.defineProperty(listEl, 'scrollHeight', { configurable: true, value: 2000 });

    // Unpin via upward wheel, then test dist = 179, 180, 181 (maxTop = 1500)
    listEl.scrollTop = 1500;
    await fireEvent.wheel(listEl, { deltaY: -100 });
    await tick();

    listEl.scrollTop = 1321; // dist = 179
    await fireEvent.scroll(listEl);
    await tick();
    expect(farStates.at(-1)).toBe(false);

    listEl.scrollTop = 1320; // dist = 180
    await fireEvent.scroll(listEl);
    await tick();
    expect(farStates.at(-1)).toBe(true);

    listEl.scrollTop = 1319; // dist = 181
    await fireEvent.scroll(listEl);
    await tick();
    expect(farStates.at(-1)).toBe(true);

    view.unmount();
  });

  it('BF-ARCH-23: IME growth NEVER yanks reading mode back to bottom in ChatPane', async () => {
    expect(shouldPinOnKeyboardGrow(true, false)).toBe(false);
    expect(shouldPinOnKeyboardGrow(true, true)).toBe(true);
    expect(shouldPinOnKeyboardGrow(false, true)).toBe(false);

    chatStore.conversations = [
      { id: 8102, projId: 1, title: 'ReadingConv', isGroup: false, dissolved: false, memberBotIds: [] },
    ];
    chatStore.messagesByConv = { 8102: makeMessages(12, 8102) };

    const appHost = document.createElement('div');
    appHost.className = 'bf-app';
    appHost.style.setProperty('--bf-kb-height', '0px');
    document.body.appendChild(appHost);

    try {
      const view = render(ChatPane, { target: appHost, props: { projId: 1, convId: 8102 } });
      const listEl = view.container.querySelector('.bf-virtual-list') as HTMLDivElement;
      Object.defineProperty(listEl, 'clientHeight', { configurable: true, value: 500 });
      Object.defineProperty(listEl, 'scrollHeight', { configurable: true, value: 2000 });

      listEl.scrollTop = 900;
      await fireEvent.wheel(listEl, { deltaY: -120 });
      await fireEvent.scroll(listEl);
      await tick();
      expect(listEl.getAttribute('data-pinned')).toBe('false');

      appHost.style.setProperty('--bf-kb-height', '320px');
      await tick();
      await new Promise((r) => setTimeout(r, 40));
      expect(listEl.scrollTop).toBe(900);
      expect(listEl.getAttribute('data-pinned')).toBe('false');
      view.unmount();
    } finally {
      appHost.remove();
    }
  });

  it('BF-ARCH-23: Voice transcript inserts at cursor / appends without overwriting draft', () => {
    const mid = mergeVoiceTextAtCursor('hello world', 'dear', 5, 5);
    expect(mid.text).toBe('hello dear world');
    expect(mid.caretPos).toBe(10);

    draftsStore.setText(8103, 'existing draft');
    const appended = insertVoiceTranscriptIntoDraft({ convId: 8103, text: 'more notes' });
    expect(appended.text).toBe('existing draft more notes');
    expect(draftsStore.get(8103).text).toBe('existing draft more notes');
  });

  it('BF-ARCH-23: CompactShell uses routerStore as single source of truth (0 activeChatConvId shadow state) & preserves draft on voice commit', async () => {
    const shellSrc = readSrc('shells/compact/CompactShell.svelte');
    expect(shellSrc).not.toContain('activeChatConvId');
    expect(shellSrc).not.toContain('active_chat_conv_id');

    const chatViewSrc = readSrc('shells/compact/CompactChatView.svelte');
    expect(chatViewSrc).not.toContain('chatStore.sendMessage');
    expect(chatViewSrc).not.toContain('pinStreamBottom');
    expect(chatViewSrc).toContain('VirtualMessageList');

    workspaceStore.projects = [
      {
        id: 1,
        projUid: 'p-1',
        name: 'BotFlow',
        description: '',
        workspacePath: '/tmp/bf',
        archived: false,
        managerBotId: 101,
        stages: [],
        homeModulesOrder: [],
      },
    ];
    workspaceStore.bots = [
      {
        id: 101,
        botUid: 'b-101',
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
        dmConvId: 8104,
      },
    ];
    chatStore.conversations = [
      { id: 8104, projId: 1, title: '总监', isGroup: false, dissolved: false, memberBotIds: [101] },
    ];
    routerStore.projId = 1;
    routerStore.convId = 8104;
    routerStore.activePane = 'chat';

    render(CompactShell, { props: { metrics: DEFAULT_PHONE_METRICS } });
    expect(screen.getByTestId('phone-chat-view')).toBeTruthy();

    window.dispatchEvent(new CustomEvent('bf:phone-back', { cancelable: true }));
    await tick();
    expect(routerStore.convId).toBe(0);
    expect(routerStore.activePane).toBe('home');
    expect(screen.queryByTestId('phone-chat-view')).toBeNull();
  });

  it('BF-ARCH-05 / BF-ARCH-19 / BF-ARCH-21: 0 rpcClient/RpcError imports in chat/bots/compact & all split targets within physical line caps', () => {
    const svelteTargets = [
      'components/chat/ChatPane.svelte',
      'components/chat/ComposerModelPopover.svelte',
      'components/chat/MessageBubble.svelte',
      'components/chat/ComposerAttachmentsBar.svelte',
      'components/chat/cards/StructuredQuestionCard.svelte',
      'components/chat/ComposerBar.svelte',
      'components/chat/VirtualMessageList.svelte',
      'components/chat/ComposerVoiceButton.svelte',
    ];
    for (const rel of svelteTargets) {
      const lines = readSrc(rel).split('\n').length;
      expect(lines, `${rel} physical lines`).toBeLessThanOrEqual(400);
    }

    const tsTargets = [
      'components/chat/bot_perspective_hydrator.ts',
      'components/chat/turn_process_model.ts',
      'components/chat/tool_media_path.ts',
    ];
    for (const rel of tsTargets) {
      const lines = readSrc(rel).split('\n').length;
      expect(lines, `${rel} physical lines`).toBeLessThanOrEqual(500);
    }

    const scanDirs = [
      path.join(SRC_ROOT, 'components/chat'),
      path.join(SRC_ROOT, 'shells/compact'),
    ];
    const collect = (dir: string): string[] => {
      const out: string[] = [];
      if (!fs.existsSync(dir)) return out;
      for (const ent of fs.readdirSync(dir, { withFileTypes: true })) {
        const full = path.join(dir, ent.name);
        if (ent.isDirectory()) out.push(...collect(full));
        else if (/\.(ts|svelte)$/.test(ent.name)) out.push(full);
      }
      return out;
    };
    for (const dir of scanDirs) {
      for (const file of collect(dir)) {
        const src = fs.readFileSync(file, 'utf8');
        expect(src, `${file} must not import rpc/client`).not.toMatch(/from\s+['"][^'"]*rpc\/client['"]/);
        expect(src, `${file} must not reference rpcClient`).not.toMatch(/\brpcClient\b/);
        expect(src, `${file} must not reference RpcError`).not.toMatch(/\bRpcError\b/);
      }
    }
  });
});

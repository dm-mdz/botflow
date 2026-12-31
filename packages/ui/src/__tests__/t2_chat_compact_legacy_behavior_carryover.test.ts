/**
 * L1 jsdom mounted-UI carryover suite (R3 E3 / T2-M05A / TC-CUT-03).
 *
 * SCOPE HONESTY: L1 jsdom component verification ONLY (NOT L2 real-core or physical device).
 * Mounts ACTUAL Svelte UI components — ZERO helper-only substitutes:
 *   1) Actual CompactChatView: real message list (bf705/bf569) + scroll-pin bottom settle;
 *   2) Actual App.svelte layout root (adaptive_shell): compact portrait 390x844 -> compact,
 *      compact landscape 844x390 & 874x402 -> wide;
 *   3) Actual CompactChatComposer: bf475 queue/interrupt state machine & pure-icon controls
 *      (queue=corner-down-left, send/steer=arrow-up, busy-no-draft=stop, 0 text, 0 fake 0.28/0.06);
 *   4) Actual CompactShell: LIFO navigation back-stack, voice cursor-insert preserving draft,
 *      and Bot title preservation.
 */
import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { voiceAsrConfigStore } from '../bindings/voice_asr_config.svelte';
import type { NativeMicChunkPayload } from '../rpc/host_bridge_types';
import { deriveResponsiveShellMode } from '@botflow/core/viewmodels';
import App from '../app/App.svelte';
import { chatStore } from '../bindings/chat.svelte';
import { connStore } from '../bindings/conn.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { routerStore } from '../bindings/router.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import type { ViewportMetricsPayload } from '../rpc/host_bridge';
import CompactChatComposer from '../shells/compact/CompactChatComposer.svelte';
import CompactChatView from '../shells/compact/CompactChatView.svelte';
import CompactShell from '../shells/compact/CompactShell.svelte';
import { DEFAULT_PHONE_METRICS } from '../shells/compact/compact_types';
import { mockRpcTransport, resetTestHarness } from './test_harness';

function seedWorkspaceAndChat(convId = 9301): void {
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
      dmConvId: convId,
    },
  ];
  chatStore.conversations = [
    { id: convId, projId: 1, title: '总监', isGroup: false, dissolved: false, memberBotIds: [101] },
  ];
  chatStore.messagesByConv = {
    [convId]: [
      {
        id: 1,
        convId,
        convSeq: 1,
        senderRole: 'user',
        senderName: 'Boss',
        content: '检查构建产物并同步状态',
        status: 'SENT',
        msgStatus: 'done',
        createdAtMs: 1_700_000_001_000,
      },
      {
        id: 2,
        convId,
        convSeq: 2,
        senderRole: 'assistant',
        senderName: '总监',
        content: '已完成检查并生成报告',
        thinking: '核对门禁输出与清单哈希',
        toolSteps: [{ id: 'tool-1', name: 'run_command', status: 'done', summary: 'pnpm test' }],
        status: 'SENT',
        msgStatus: 'done',
        createdAtMs: 1_700_000_002_000,
      },
    ],
  };
}

describe('T2-S2 R3 E3 / TC-CUT-03 Mounted-UI Legacy Behavior Carryover (L1 jsdom)', () => {
  let viewportListeners: Array<(metrics: ViewportMetricsPayload) => void> = [];

  beforeEach(() => {
    resetTestHarness();
    viewportListeners = [];
    prefsStore.setLang('zh-CN');
    connStore.status = 'connected';
    seedWorkspaceAndChat(9301);
    window.bfHost = {
      isControlOnly: true,
      formFactor: 'phone',
      apiBaseUrl: 'http://127.0.0.1:41689',
      wsUrl: 'ws://127.0.0.1:41689/ws',
      authToken: 'test-token-carryover',
      triggerHaptic: vi.fn(async () => ({ ok: true })),
      onMemoryPressure: vi.fn(() => () => undefined),
      onViewportMetrics: vi.fn((cb: (m: ViewportMetricsPayload) => void) => {
        viewportListeners.push(cb);
        return () => {
          viewportListeners = viewportListeners.filter((fn) => fn !== cb);
        };
      }),
    };
  });

  afterEach(() => {
    delete window.bfHost;
  });

  it('CUT-03 #1: actual mounted CompactChatView renders bf705/bf569 real message list, perspective switch, and VirtualMessageList bottom settle', async () => {
    streamStore.byConv = {
      ...streamStore.byConv,
      9301: {
        turnId: 501,
        convId: 9301,
        botId: 101,
        active: true,
        phase: 'thinking',
        phaseLabel: '思考中',
        startedAtMs: Date.now() - 2000,
        elapsedMs: 2000,
        plan: [],
        contextUsed: 0,
        contextSize: 0,
        contextRatio: 0,
        ttftMs: 0,
        tps: 0,
        cacheHitRate: 0,
      },
    };

    const view = render(CompactChatView, {
      props: {
        convId: 9301,
        projId: 1,
        botId: 101,
        onBack: () => undefined,
        onOpenBotSpace: () => undefined,
        onOpenPreviewUrl: () => undefined,
        onOpenVoiceSheet: () => undefined,
      },
    });

    // Real rendered user + assistant messages & single-source live streaming MessageBubble (BF-918: no forked footer)
    expect(screen.getByTestId('phone-msg-user-1').textContent).toContain('检查构建产物并同步状态');
    expect(screen.getByTestId('phone-msg-bot-2').textContent).toContain('已完成检查并生成报告');
    expect(view.container.querySelector('[data-streaming="true"]')).toBeTruthy();

    // Real VirtualMessageList container settles to bottom (scrollHeight - clientHeight)
    const streamEl = screen.getByTestId('phone-chat-messages');
    expect(streamEl.classList.contains('bf-virtual-list')).toBe(true);
    Object.defineProperty(streamEl, 'clientHeight', { configurable: true, value: 600 });
    Object.defineProperty(streamEl, 'scrollHeight', { configurable: true, value: 1850 });
    streamEl.scrollTop = 200;

    // Switch perspective to bot and back to dialog -> preserves live stream & pins at bottom in dialog
    await fireEvent.click(screen.getByTestId('chat-conv-switcher-btn'));
    expect(screen.queryByTestId('phone-perspective-opt-chat_only')).toBeNull();
    await fireEvent.click(screen.getByTestId('phone-perspective-opt-bot'));
    await tick();
    expect(screen.getByTestId('phone-chat-view').getAttribute('data-perspective')).toBe('bot');
    expect(view.container.querySelector('[data-streaming="true"]')).toBeTruthy();

    await fireEvent.click(screen.getByTestId('chat-conv-switcher-btn'));
    await fireEvent.click(screen.getByTestId('phone-perspective-opt-dialog'));
    await tick();
    expect(screen.getByTestId('phone-chat-view').getAttribute('data-perspective')).toBe('dialog');
    expect(streamEl.getAttribute('data-pinned')).toBe('true');
    expect(streamEl.scrollTop).toBe(1250);
    view.unmount();
  });

  it('CUT-03 #2: actual mounted App.svelte (adaptive_shell root) routes portrait 390x844 -> phone_portrait and landscape 844x390 & 874x402 -> three_pane', async () => {
    Object.defineProperty(window, 'innerWidth', { configurable: true, value: 390 });
    Object.defineProperty(window, 'innerHeight', { configurable: true, value: 844 });
    routerStore.projId = 1;
    routerStore.activePane = 'home';

    const view = render(App);
    const appRoot = view.container.querySelector('.bf-app') as HTMLDivElement;
    expect(appRoot).toBeTruthy();

    // Portrait 390x844 -> phone_portrait (CompactShell mounted)
    expect(appRoot.getAttribute('data-shell-mode')).toBe('phone_portrait');
    expect(screen.getByTestId('phone-shell')).toBeTruthy();

    // Landscape 844x390 -> switches to wide three_pane (CompactShell unmounted)
    for (const cb of viewportListeners) {
      cb({
        ...DEFAULT_PHONE_METRICS,
        width: 844,
        height: 390,
        formFactor: 'phone',
        sizeClass: 'regular',
        orientation: 'landscape',
      });
    }
    await waitFor(() => {
      expect(appRoot.getAttribute('data-shell-mode')).toBe('three_pane');
    });
    expect(screen.queryByTestId('phone-shell')).toBeNull();

    // Landscape 874x402 -> remains wide three_pane
    for (const cb of viewportListeners) {
      cb({
        ...DEFAULT_PHONE_METRICS,
        width: 874,
        height: 402,
        formFactor: 'phone',
        sizeClass: 'regular',
        orientation: 'landscape',
      });
    }
    await tick();
    expect(appRoot.getAttribute('data-shell-mode')).toBe('three_pane');
    expect(screen.queryByTestId('phone-shell')).toBeNull();

    // Compact landscape 844x390 & 874x402 MUST route strictly to literal 'three_pane' (TC-PH-01-R2 / CUT-03 #2)
    for (const dim of [
      { width: 844, height: 390 },
      { width: 874, height: 402 },
    ]) {
      const compactLand: ViewportMetricsPayload = {
        ...DEFAULT_PHONE_METRICS,
        width: dim.width,
        height: dim.height,
        formFactor: 'phone',
        sizeClass: 'compact',
        orientation: 'landscape',
      };
      expect(deriveResponsiveShellMode(compactLand, true)).toBe('three_pane');
      for (const cb of viewportListeners) cb(compactLand);
      await waitFor(() => {
        expect(appRoot.getAttribute('data-shell-mode')).toBe('three_pane');
      });
      expect(screen.queryByTestId('phone-shell')).toBeNull();
    }

    // Rotate back to portrait 390x844 -> returns to phone_portrait (CompactShell mounted)
    for (const cb of viewportListeners) {
      cb({
        ...DEFAULT_PHONE_METRICS,
        width: 390,
        height: 844,
        formFactor: 'phone',
        sizeClass: 'compact',
        orientation: 'portrait',
      });
    }
    await waitFor(() => {
      expect(appRoot.getAttribute('data-shell-mode')).toBe('phone_portrait');
    });
    expect(screen.getByTestId('phone-shell')).toBeTruthy();
    view.unmount();
  });

  it('CUT-03 #3: actual mounted CompactChatComposer enforces bf475 queue/interrupt state machine & PRODUCT_UI_REDLINES pure icons', async () => {
    const onSend = vi.fn();
    const onQueue = vi.fn();
    const onStop = vi.fn();

    // 1) Idle + draft -> pure arrow-up send button, 0 visible text, 0% neutral ring when unknown
    const view = render(CompactChatComposer, {
      props: {
        draftText: 'hello',
        isStreaming: false,
        sending: false,
        sendError: null,
        modelChipLabel: 'Neon',
        permLabel: '默认',
        contextUsed: 0,
        contextSize: 0,
        onDraftChange: vi.fn(),
        onSend,
        onQueue,
        onStop,
        onOpenAttach: vi.fn(),
        onOpenVoiceSheet: vi.fn(),
      },
    });
    const sendBtn = screen.getByTestId('phone-composer-send-btn');
    expect(sendBtn.textContent?.trim()).toBe('');
    expect(sendBtn.querySelector('[data-icon="arrow-up"]')).toBeTruthy();
    expect(screen.queryByTestId('phone-composer-queue-btn')).toBeNull();
    expect(screen.queryByTestId('phone-composer-stop-btn')).toBeNull();
    const telemetryPill = screen.getByTestId('composer-telemetry-pill');
    expect(telemetryPill.getAttribute('data-context-used')).toBe('0');
    expect(telemetryPill.getAttribute('data-context-tone')).toBe('idle');
    await fireEvent.click(sendBtn);
    expect(onSend).toHaveBeenCalledTimes(1);

    // 2) Streaming + empty draft -> pure red stop button, hides queue & send
    await view.rerender({
      draftText: '',
      isStreaming: true,
      sending: false,
      sendError: null,
      modelChipLabel: 'Neon',
      permLabel: '默认',
      contextUsed: 0,
      contextSize: 0,
      onDraftChange: vi.fn(),
      onSend,
      onQueue,
      onStop,
      onOpenAttach: vi.fn(),
      onOpenVoiceSheet: vi.fn(),
    });
    const stopBtn = screen.getByTestId('phone-composer-stop-btn');
    expect(stopBtn.textContent?.trim()).toBe('');
    expect(stopBtn.querySelector('[data-icon="stop"]')).toBeTruthy();
    expect(screen.queryByTestId('phone-composer-send-btn')).toBeNull();
    expect(screen.queryByTestId('phone-composer-queue-btn')).toBeNull();
    await fireEvent.click(stopBtn);
    expect(onStop).toHaveBeenCalledTimes(1);

    // 3) Streaming + non-empty draft -> BOTH queue (corner-down-left) AND steer (arrow-up), 0 visible text
    await view.rerender({
      draftText: '补充说明',
      isStreaming: true,
      sending: false,
      sendError: null,
      modelChipLabel: 'Neon',
      permLabel: '默认',
      contextUsed: 0,
      contextSize: 0,
      onDraftChange: vi.fn(),
      onSend,
      onQueue,
      onStop,
      onOpenAttach: vi.fn(),
      onOpenVoiceSheet: vi.fn(),
    });
    const queueBtn = screen.getByTestId('phone-composer-queue-btn');
    const steerBtn = screen.getByTestId('phone-composer-send-btn');
    expect(queueBtn.textContent?.trim()).toBe('');
    expect(queueBtn.querySelector('[data-icon="corner-down-left"]')).toBeTruthy();
    expect(steerBtn.textContent?.trim()).toBe('');
    expect(steerBtn.classList.contains('is-steer')).toBe(true);
    expect(steerBtn.querySelector('[data-icon="arrow-up"]')).toBeTruthy();
    await fireEvent.click(queueBtn);
    expect(onQueue).toHaveBeenCalledTimes(1);
    await fireEvent.click(steerBtn);
    expect(onSend).toHaveBeenCalledTimes(2);
    view.unmount();
  });

  it('CUT-03 #4: actual mounted CompactShell preserves LIFO back-stack, inserts voice transcript at cursor preserving draft, and keeps Bot title intact', async () => {
    draftsStore.setText(9301, 'hello world');
    routerStore.projId = 1;
    routerStore.convId = 9301;
    routerStore.selectedBotId = 101;
    routerStore.activePane = 'chat';

    const view = render(CompactShell, { props: { metrics: DEFAULT_PHONE_METRICS } });
    expect(screen.getByTestId('phone-chat-view')).toBeTruthy();
    expect(screen.getByTestId('phone-chat-header').textContent).toContain('总监');

    // Place caret at index 5 inside mounted composer textarea ("hello| world")
    const inputEl = screen.getByTestId('phone-composer-input') as HTMLTextAreaElement;
    expect(inputEl.value).toBe('hello world');
    inputEl.setSelectionRange(5, 5);
    await fireEvent.select(inputEl);

    // Inline ComposerVoiceButton (BF-808 + BF-867): VoiceSessionController (5724/5728/5725 + TOPIC_VOICE(15)) inserts "dear" at caret with 0 popup sheet
    voiceAsrConfigStore.update({ enabled: true, language: 'en', formatBullets: false, loaded: true });
    let onMicChunk: ((payload: NativeMicChunkPayload) => void) | null = null;
    window.bfHost = {
      ...window.bfHost,
      nativeMicStart: vi.fn(async (cb: (payload: NativeMicChunkPayload) => void) => {
        onMicChunk = cb;
        return { ok: true };
      }),
      nativeMicStop: vi.fn(async () => ({ ok: true })),
    };
    mockRpcTransport(async (req) => {
      if (req.method === 'voice.asr.config.get') return { ok: true, result: { enabled: true, language: 'en', format_bullets: false } };
      if (req.method === 'voice.session.start') return { ok: true, result: { ok: true, session_id: 9301 } };
      if (req.method === 'voice.session.pcm') return { ok: true, result: { ok: true, accepted_bytes: 12800 } };
      if (req.method === 'voice.session.stop') {
        setTimeout(() => {
          void pushRouter.handleMessage({
            topic: TOPICS.TOPIC_VOICE,
            payload: { session_id: 9301, conv_id: 9301, state: 'idle', level: 0, speech_active: false, seg_seq: 1, final_text: 'dear', warn_code: 0, err_code: 0 },
          });
        }, 0);
        return { ok: true, result: { ok: true, session_id: 9301, flushing: true } };
      }
      return { ok: true, result: { items: [] } };
    });

    await fireEvent.click(screen.getByTestId('phone-composer-voice-btn'));
    await waitFor(() => expect(onMicChunk).not.toBeNull());
    expect(screen.queryByTestId('phone-voice-command-sheet')).toBeNull();
    onMicChunk!({ sampleRate: 16000, elapsedMs: 400, rmsLevel: 0.4, pcm16leBase64: 'AAAA' });
    await fireEvent.click(screen.getByTestId('phone-composer-voice-btn'));
    await waitFor(() => {
      expect(draftsStore.get(9301).text).toBe('hello dear world');
      expect((screen.getByTestId('phone-composer-input') as HTMLTextAreaElement).value).toBe('hello dear world');
    });
    expect(screen.getByTestId('phone-chat-header').textContent).toContain('总监');

    // LIFO navigation stack: open BotSpace overlay -> back closes BotSpace first, then next back exits Chat to Master
    await fireEvent.click(screen.getByTestId('phone-chat-botspace-trigger'));
    await tick();
    expect(screen.getByTestId('phone-bot-space-overlay')).toBeTruthy();

    window.dispatchEvent(new CustomEvent('bf:phone-back', { cancelable: true }));
    await tick();
    expect(screen.queryByTestId('phone-bot-space-overlay')).toBeNull();
    expect(screen.getByTestId('phone-chat-view')).toBeTruthy();

    window.dispatchEvent(new CustomEvent('bf:phone-back', { cancelable: true }));
    await tick();
    expect(screen.queryByTestId('phone-chat-view')).toBeNull();
    expect(routerStore.convId).toBe(0);
    expect(routerStore.activePane).toBe('home');
    view.unmount();
  });
});

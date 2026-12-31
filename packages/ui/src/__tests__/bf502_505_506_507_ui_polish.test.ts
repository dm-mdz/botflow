import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import App from '../app/App.svelte';
import { RPC_LINK_IDS } from '@botflow/core/protocol';
import { resolveBotStatusFromParts } from '../lib/bot_status';
import { clientDiagRing } from '../lib/client_diag_ring';
import { rpcClient } from '../rpc/client';
import { chatStore } from '../bindings/chat.svelte';
import { normalizeChatMessage } from '../bindings/chat_normalizers';
import { mediaPreviewStore } from '../bindings/media_preview.svelte';
import { formatExactTimestamp, minuteClock } from '../bindings/minute_clock.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { routerStore } from '../bindings/router.svelte';
import { STREAM_HEARTBEAT_TIMEOUT_MS, streamStore } from '../bindings/stream.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import ComposerBar from '../components/chat/ComposerBar.svelte';
import ComposerVoiceButton from '../components/chat/ComposerVoiceButton.svelte';
import MessageBubble from '../components/chat/MessageBubble.svelte';
import TurnProcessPanel from '../components/chat/TurnProcessPanel.svelte';
import { toTimelineMsg } from '../components/chat/chat_timeline_merge';
import { resolveToolImageTarget } from '../components/chat/tool_media_path';
import { buildStyleBBlocks, classifyToolStep } from '../components/chat/turn_process_model';
import PrefsSettingsPane from '../components/settings/settings/PrefsSettingsPane.svelte';
import { mockRpcTransport } from './test_harness';

describe('BF-505, BF-506, BF-502, BF-507, WS race guard & steer segment reset', () => {
  afterEach(() => {
    vi.useRealTimers();
    vi.restoreAllMocks();
    mockRpcTransport(null);
    mediaPreviewStore.closeLightbox();
    streamStore.clearConv(5021);
    streamStore.clearConv(5022);
    streamStore.clearConv(5023);
    presenceStore.byBot = {};
    prefsStore.setProcessFoldMode('auto');
    routerStore.settingsOpen = false;
    routerStore.settingsTab = 'prefs';
    routerStore.clearSettingsFocusSection();
    chatStore.conversations = [];
    chatStore.messagesByConv = {};
    workspaceStore.projects = [];
    workspaceStore.bots = [];
  });

  it('BF-505: classifies File <image> vs File <source> accurately, isolates image groups, resolves relative paths to file:///, renders inline thumbnails & falls back silently onerror', async () => {
    const imgStep = classifyToolStep({
      id: 't-img-1',
      title: 'File ../../../../workspace/demo/.gemini/media_0.png',
      status: 'completed',
    });
    const tsStep = classifyToolStep({
      id: 't-ts-1',
      title: 'File ../Projects/BotFlow_C_wt_opt/packages/ui/src/rpc/client.ts',
      status: 'completed',
    });
    const shotStep = classifyToolStep({
      id: 't-img-2',
      title: 'File /workspace/demo/Desktop/screenshot_1.png',
      status: 'completed',
    });

    expect(imgStep.category).toBe('image');
    expect(imgStep.icon).toBe('image');
    expect(imgStep.imagePath).toBe('../../../../workspace/demo/.gemini/media_0.png');
    expect(tsStep.category).toBe('read_file');
    expect(tsStep.icon).toBe('file-code');
    expect(tsStep.imagePath).toBeUndefined();
    expect(shotStep.category).toBe('image');
    expect(shotStep.imagePath).toBe('/workspace/demo/Desktop/screenshot_1.png');

    // Mixed image + .ts source file must NOT merge into "已查看 2 张图像"
    const blocks = buildStyleBBlocks(
      [
        { kind: 'tool', id: 't-img-1', title: 'File ../../../../workspace/demo/.gemini/media_0.png', status: 'completed' },
        { kind: 'tool', id: 't-ts-1', title: 'File ../Projects/BotFlow_C_wt_opt/packages/ui/src/rpc/client.ts', status: 'completed' },
        { kind: 'tool', id: 't-img-2', title: 'File /workspace/demo/Desktop/screenshot_1.png', status: 'completed' },
        { kind: 'tool', id: 't-img-3', title: 'File /workspace/demo/Desktop/chart 2#a.webp', status: 'completed' },
      ],
      '',
      [],
    );
    expect(blocks).toHaveLength(3);
    expect(blocks[0]?.kind === 'group' && blocks[0].summary).toBe('已查看 1 张图像');
    expect(blocks[1]?.kind === 'group' && blocks[1].summary).toBe('已读取文件');
    expect(blocks[2]?.kind === 'group' && blocks[2].summary).toBe('已查看 2 张图像');

    // Path resolution collapses `..` against workspacePath and emits file:/// URI (never botflow://)
    // Explicitly mock macOS host chrome style so POSIX /Volumes/... assertions are deterministic across Win11 & macOS
    const origBfHost = (window as { bfHost?: unknown }).bfHost;
    Object.defineProperty(window, 'bfHost', {
      value: { ...(typeof origBfHost === 'object' && origBfHost ? origBfHost : {}), windowChromeStyle: 'mac' },
      configurable: true,
      writable: true,
    });
    const resolvedRel = resolveToolImageTarget(
      '../../../../workspace/demo/.gemini/media_0.png',
      '/Volumes/Example/Developer/BotFlow',
    );
    expect(resolvedRel).toEqual({
      absPath: '/workspace/demo/.gemini/media_0.png',
      fileUri: 'file:///workspace/demo/.gemini/media_0.png',
      name: 'media_0.png',
    });
    const resolvedSpecial = resolveToolImageTarget('/workspace/demo/Desktop/chart 2#a.webp');
    expect(resolvedSpecial?.fileUri).toBe('file:///workspace/demo/Desktop/chart%202%23a.webp');
    expect(resolvedSpecial?.fileUri).not.toContain('botflow://');

    // Verify Windows host rejects cross-OS POSIX paths and accepts Windows drive paths
    Object.defineProperty(window, 'bfHost', {
      value: { ...(typeof origBfHost === 'object' && origBfHost ? origBfHost : {}), windowChromeStyle: 'win' },
      configurable: true,
      writable: true,
    });
    expect(resolveToolImageTarget('/workspace/demo/Desktop/chart 2#a.webp')).toBeNull();
    const resolvedWin = resolveToolImageTarget('C:\\workspace\\demo\\shot 1.png');
    expect(resolvedWin?.fileUri).toBe('file:///C:/workspace/demo/shot%201.png');

    // Restore macOS host chrome for the POSIX TurnProcessPanel workspacePath fixture below
    Object.defineProperty(window, 'bfHost', {
      value: { ...(typeof origBfHost === 'object' && origBfHost ? origBfHost : {}), windowChromeStyle: 'mac' },
      configurable: true,
      writable: true,
    });

    // TurnProcessPanel renders inline thumbnail inside image group, opens lightbox on click, and hides silently onerror
    workspaceStore.projects = [
      {
        id: 505,
        projUid: 'p-505',
        name: 'BF505',
        description: '',
        workspacePath: '/Volumes/Example/Developer/BotFlow',
        managerBotId: 1,
        archived: false,
        stages: [],
        homeModulesOrder: [],
      },
    ];
    chatStore.conversations = [
      {
        id: 5050,
        projId: 505,
        title: 'Image Test',
        isGroup: false,
        memberBotIds: [1],
        dissolved: false,
      },
    ];

    const panel = render(TurnProcessPanel, {
      status: 'done',
      convId: 5050,
      toolSteps: [
        { id: 'img-a', title: 'File ../../../../workspace/demo/.gemini/media_0.png', status: 'completed' },
        { id: 'src-b', title: 'File ../Projects/BotFlow/src/main.c', status: 'completed' },
      ],
    });
    await fireEvent.click(screen.getByTestId('turn-process-toggle'));
    expect(screen.getByText('已查看 1 张图像')).toBeTruthy();
    expect(screen.getByText('已读取文件')).toBeTruthy();

    const strip = screen.getByTestId('turn-image-inline-strip');
    const card = screen.getByTestId('turn-image-thumb-card');
    const img = strip.querySelector('img') as HTMLImageElement;
    expect(img.getAttribute('src')).toBe('file:///workspace/demo/.gemini/media_0.png');
    expect(card.getAttribute('title')).toBe('/workspace/demo/.gemini/media_0.png');
    expect(card.textContent?.trim()).toBe('media_0.png');

    await fireEvent.click(card);
    expect(mediaPreviewStore.lightbox).toMatchObject({
      path: '/workspace/demo/.gemini/media_0.png',
      url: 'file:///workspace/demo/.gemini/media_0.png',
      name: 'media_0.png',
      kind: 'image',
    });

    // Broken / deleted temp image falls back cleanly without broken <img>
    await fireEvent.error(img);
    expect(screen.queryByTestId('turn-image-thumb-card')).toBeNull();
    expect(screen.queryByTestId('turn-image-inline-strip')).toBeNull();
    expect(screen.getByText('已查看 1 张图像')).toBeTruthy();
    panel.unmount();
    Object.defineProperty(window, 'bfHost', { value: origBfHost, configurable: true, writable: true });
  });

  it('BF-506: portals .bf-voice-tip to body to avoid clipping, scrolls/focuses voice card in Settings, and surfaces clear mic/ASR errors in ComposerBar', async () => {
    mockRpcTransport(async (req) => {
      if (req.linkId === RPC_LINK_IDS['voice.asr.config.get']) {
        return { ok: true, result: { enabled: false } };
      }
      return { ok: true, result: { ok: true } };
    });

    const tipView = render(ComposerVoiceButton, { onInsertTranscript: () => {} });
    await fireEvent.click(screen.getByTestId('composer-voice-btn'));
    const tip = await screen.findByTestId('composer-voice-enable-tip');
    expect(tip.parentElement).toBe(document.body);

    const openBtn = screen.getByTestId('composer-voice-open-settings');
    await fireEvent.click(openBtn);
    expect(routerStore.settingsOpen).toBe(true);
    expect(routerStore.settingsTab).toBe('prefs');
    expect(routerStore.settingsFocusSection).toBe('voice-asr');
    tipView.unmount();

    // Mounting PrefsSettingsPane scrolls & highlights VoiceAsrSettingsCard
    const scrollSpy = vi.fn();
    const origScroll = HTMLElement.prototype.scrollIntoView;
    HTMLElement.prototype.scrollIntoView = scrollSpy;
    try {
      const prefsView = render(PrefsSettingsPane);
      await waitFor(() => {
        expect(scrollSpy).toHaveBeenCalled();
      });
      expect(routerStore.settingsFocusSection).toBeNull();
      prefsView.unmount();
    } finally {
      HTMLElement.prototype.scrollIntoView = origScroll;
    }

    // Mic permission denied (non-Error DOMException-like object) surfaces clear Chinese alert inside ComposerBar
    const origMediaDevices = navigator.mediaDevices;
    const origAudioCtx = window.AudioContext;
    let voiceStartAttempt = 0;
    mockRpcTransport(async (req) => {
      if (req.linkId === RPC_LINK_IDS['voice.asr.config.get']) {
        return { ok: true, result: { enabled: true, language: 'zh' } };
      }
      if (req.linkId === RPC_LINK_IDS['voice.session.start']) {
        voiceStartAttempt += 1;
        if (voiceStartAttempt === 1) {
          return {
            ok: false,
            error: { code: -206006, name: 'BF_VOICE_E_MIC_PERM', message: 'Permission denied' },
          };
        }
        return {
          ok: false,
          error: { code: -206005, name: 'NotFoundError', message: 'Requested device not found' },
        };
      }
      return { ok: true, result: { ok: true } };
    });
    Object.defineProperty(navigator, 'mediaDevices', {
      configurable: true,
      value: {
        getUserMedia: vi.fn(async () => {
          throw { name: 'NotAllowedError', message: 'Permission denied' };
        }),
      },
    });
    Object.defineProperty(window, 'AudioContext', {
      configurable: true,
      value: class FakeAudioContext {},
    });

    workspaceStore.bots = [
      {
        id: 5061,
        projId: 1,
        groupId: null,
        name: 'MicBot',
        role: '助手',
        vendor: 'claude',
        model: 'claude-sonnet-4-5',
        reasoningTier: 'medium',
        permMode: 'default',
        isManager: false,
        sortOrder: 0,
        hidden: false,
        pinned: false,
        handoffSummary: '',
        execDeviceId: 'dev-1',
        bindEpoch: 1,
        extraDirs: [],
      },
    ];

    try {
      const bar = render(ComposerBar, { convId: 5060, botId: 5061 });
      await fireEvent.click(screen.getByTestId('composer-voice-btn'));
      await waitFor(() => {
        expect(screen.getByRole('alert').textContent).toContain('未授予麦克风权限');
      });

      // No microphone device case
      (navigator.mediaDevices.getUserMedia as ReturnType<typeof vi.fn>).mockRejectedValueOnce({
        name: 'NotFoundError',
        message: 'Requested device not found',
      });
      await fireEvent.click(screen.getByTestId('composer-voice-btn'));
      await waitFor(() => {
        expect(screen.getByRole('alert').textContent).toContain('未检测到可用的麦克风设备');
      });
      bar.unmount();
    } finally {
      Object.defineProperty(navigator, 'mediaDevices', { configurable: true, value: origMediaDevices });
      Object.defineProperty(window, 'AudioContext', { configurable: true, value: origAudioCtx });
    }
  });

  it('BF-502: resets 120s stream watchdog on TOPIC_TURN_STREAM heartbeats & presenceStore active heartbeats without mutating text/blocks, and resets startedAtMs on steer segment rollover', async () => {
    vi.useFakeTimers();
    vi.setSystemTime(new Date('2026-12-15T12:00:00Z'));

    // 1. TOPIC_TURN_STREAM lightweight heartbeats (event/type/kind variants)
    streamStore.ingestStreamDelta({
      conv_id: 5021,
      turn_id: 101,
      bot_id: 701,
      kind: 'text',
      delta: '已输出半段内容',
      block_seq: 1,
    });
    const beforeState = streamStore.get(5021)!;
    const beforeMsg = chatStore.getStreamingMessage(5021, beforeState.activeMsgId, 101)!;
    const beforeBlocksRef = beforeMsg.blocks;
    const beforeHb = beforeState.lastHeartbeatMs ?? 0;

    vi.advanceTimersByTime(90_000);
    streamStore.enqueueStreamDelta({ conv_id: 5021, turn_id: 101, event: 'turn_snapshot', reason: 'heartbeat' });
    expect(streamStore.get(5021)?.active).toBe(true);
    expect(streamStore.get(5021)?.lastHeartbeatMs).toBeGreaterThan(beforeHb);
    expect(chatStore.getStreamingMessage(5021, undefined, 101)?.content).toBe('已输出半段内容');
    expect(chatStore.getStreamingMessage(5021, undefined, 101)?.blocks).toBe(beforeBlocksRef);

    // Mismatched turn_id heartbeat must NOT update lastHeartbeatMs; matching heartbeat updates it cleanly
    const hbAfterFirst = streamStore.get(5021)?.lastHeartbeatMs ?? 0;
    vi.advanceTimersByTime(90_000);
    streamStore.enqueueStreamDelta({ conv_id: 5021, turn_id: 999, event: 'turn_snapshot', reason: 'heartbeat' });
    expect(streamStore.get(5021)?.lastHeartbeatMs).toBe(hbAfterFirst);
    streamStore.enqueueStreamDelta({ conv_id: 5021, turn_id: 101, event: 'turn_snapshot', reason: 'heartbeat' });
    expect(streamStore.get(5021)?.lastHeartbeatMs).toBeGreaterThan(hbAfterFirst);

    vi.advanceTimersByTime(90_000);
    expect(streamStore.get(5021)?.active).toBe(true);
    expect(streamStore.get(5021)?.errorCode).toBe('');

    // 2. presenceStore active heartbeats (STARTING/THINKING/STREAMING/TOOL_CALLING) also keep stream alive
    streamStore.ingestStreamDelta({
      conv_id: 5022,
      turn_id: 202,
      bot_id: 702,
      kind: 'phase',
      phase: 'thinking',
    });
    vi.advanceTimersByTime(100_000);
    presenceStore.ingestTopicBot({
      bot_id: 702,
      presence_seq: 1,
      state: 'THINKING',
      active_conv_id: 5022,
      active_turn_id: 202,
    });
    expect(presenceStore.isBusy(702)).toBe(true);
    expect(resolveBotStatusFromParts('THINKING', false, undefined, true).status).toBe('thinking');

    vi.advanceTimersByTime(100_000);
    presenceStore.ingestTopicBot({
      bot_id: 702,
      presence_seq: 2,
      state: 'TOOL_CALLING',
      active_conv_id: 5022,
      active_turn_id: 202,
    });
    expect(presenceStore.isBusy(702)).toBe(true);
    expect(resolveBotStatusFromParts('TOOL_CALLING', false, undefined, true).status).toBe('busy');
    expect(streamStore.get(5022)?.active).toBe(true);

    // BF-869: 0 client 120s watchdog timer -> backend emits canonical terminal timeout snapshot
    await vi.advanceTimersByTimeAsync(STREAM_HEARTBEAT_TIMEOUT_MS + 100);
    expect(streamStore.get(5022)?.active).toBe(true);
    streamStore.ingestStreamDelta({
      conv_id: 5022,
      turn_id: 202,
      bot_id: 702,
      event: 'turn_snapshot',
      reason: 'terminal',
      phase: 'error',
      err_code: 'HEARTBEAT_TIMEOUT',
      err_msg: '响应超时',
    });
    expect(streamStore.get(5022)?.active).toBe(false);
    expect(streamStore.get(5022)?.errorCode).toBe('HEARTBEAT_TIMEOUT');

    // 3. Steer segment reset resets startedAtMs & elapsedMs for the new Bot bubble
    const seg1Start = Date.now();
    streamStore.ingestStreamDelta({
      conv_id: 5023,
      turn_id: 303,
      bot_id: 703,
      kind: 'text',
      delta: '第一段输出',
    });
    expect(streamStore.get(5023)?.startedAtMs).toBe(seg1Start);

    vi.advanceTimersByTime(185_000); // 3m 5s later user steers
    const seg2Start = Date.now();
    streamStore.ingestStreamDelta({
      conv_id: 5023,
      turn_id: 303,
      bot_id: 703,
      kind: 'turn_segment_reset',
      msg_id: 9001,
      next_msg_id: 9002,
    });
    const seg2 = streamStore.get(5023)!;
    expect(seg2.activeMsgId).toBe(9002);
    expect(seg2.startedAtMs).toBe(seg2Start);
    expect(seg2.elapsedMs).toBe(0);
    const seg2Msg = chatStore.getStreamingMessage(5023, 9002, 303)!;
    const bubbleMsg = toTimelineMsg(seg2Msg, seg2);
    expect(bubbleMsg.key).toBe('msg:9002');
    expect(bubbleMsg.createdAtMs).toBe(seg2Start);
    expect(bubbleMsg.startedAt).toBe(seg2Start);
  });

  it('BF-507 / BF-828: supports 3-way processFoldMode (auto stays collapsed during & after streaming until clicked), PrefsSettingsPane segmented control & bottom relative completion time on MessageBubble', async () => {
    expect(prefsStore.processFoldMode).toBe('auto');

    // 1. Default auto mode (BF-828): collapsed during streaming and on done until manually clicked
    const panel = render(TurnProcessPanel, {
      status: 'streaming',
      reasoning: '正在定位问题根因',
      toolSteps: [{ id: 's1', title: 'read_file src/app.ts', status: 'running' }],
    });
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('false');
    expect(screen.queryByTestId('turn-tool-steps')).toBeNull();

    // Manual click expands & persists across stream completion
    await fireEvent.click(screen.getByTestId('turn-process-toggle'));
    await tick();
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('true');
    expect(screen.getByTestId('turn-tool-steps')).toBeTruthy();

    await panel.rerender({
      status: 'done',
      reasoning: '正在定位问题根因',
      toolSteps: [{ id: 's1', title: 'read_file src/app.ts', status: 'completed' }],
      elapsedMs: 3200,
    });
    await tick();
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('true');

    // Manual click collapses again
    await fireEvent.click(screen.getByTestId('turn-process-toggle'));
    await tick();
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('false');
    expect(screen.queryByTestId('turn-tool-steps')).toBeNull();

    // 2. always_expand keeps done panel expanded
    prefsStore.setProcessFoldMode('always_expand');
    await tick();
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('true');

    // 3. always_fold keeps streaming panel collapsed
    prefsStore.setProcessFoldMode('always_fold');
    await panel.rerender({
      status: 'streaming',
      reasoning: '正在定位问题根因',
      toolSteps: [{ id: 's1', title: 'read_file src/app.ts', status: 'running' }],
    });
    await tick();
    expect(screen.getByTestId('turn-process-toggle').getAttribute('aria-expanded')).toBe('false');
    panel.unmount();

    // 4. PrefsSettingsPane renders 3-option segmented control and updates prefsStore cleanly
    prefsStore.setProcessFoldMode('auto');
    mockRpcTransport(async () => ({ ok: true, result: {} }));
    const prefsView = render(PrefsSettingsPane);
    expect(screen.getByTestId('settings-process-fold-mode')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('settings-process-fold-always_expand'));
    expect(prefsStore.processFoldMode).toBe('always_expand');
    expect(prefsStore.foldThinking).toBe(false);
    await fireEvent.click(screen.getByTestId('settings-process-fold-always_fold'));
    expect(prefsStore.processFoldMode).toBe('always_fold');
    expect(prefsStore.foldThinking).toBe(true);
    prefsView.unmount();

    // 5. MessageBubble displays relative completion time at both top header and bottom action footer
    const doneAt = 1_765_780_000_000;
    minuteClock.tickNow(doneAt + 3 * 60_000);
    const botMsg = toTimelineMsg(
      normalizeChatMessage({
        id: 5071,
        conv_id: 5070,
        conv_seq: 1,
        sender_type: 'bot',
        sender_name: 'DevBot',
        body_text: '这是一条很长的回复正文，拉到底部也能看到完成时间。',
        status: 'SENT',
        created_ms: doneAt - 5000,
        finished_at_ms: doneAt,
      }),
    );
    const bubble = render(MessageBubble, { msg: botMsg, pendingReview: true });
    const topRel = screen.getByTestId('msg-completed-rel-5071');
    const bottomRel = screen.getByTestId('msg-completed-rel-bottom-5071');
    expect(topRel.textContent?.trim()).toBe('已完成 · 3 分钟前 · 待审阅');
    expect(bottomRel.textContent?.trim()).toBe('已完成 · 3 分钟前 · 待审阅');
    expect(bottomRel.getAttribute('title')).toBe(formatExactTimestamp(doneAt));
    bubble.unmount();
  });

  it('App.svelte mount stability & rpcClient stale-socket guard: reactive UI changes never tear down WS, late socket1 onclose/onerror never pollutes socket2, and valid push self-heals connected state', async () => {
    mockRpcTransport(async () => ({ ok: true, result: { items: [], projects: [], bots: [] } }));
    const connectSpy = vi.spyOn(rpcClient, 'connectPush').mockImplementation(() => {});
    const disconnectSpy = vi.spyOn(rpcClient, 'disconnectPush').mockImplementation(() => {});

    const app = render(App);
    await tick();
    expect(connectSpy).toHaveBeenCalledTimes(1);
    expect(disconnectSpy).toHaveBeenCalledTimes(0);

    prefsStore.setThemeMode('dark');
    prefsStore.zoomIn();
    prefsStore.setSidebarOpen(false);
    routerStore.workbenchOpen = false;
    await tick();

    expect(connectSpy).toHaveBeenCalledTimes(1);
    expect(disconnectSpy).toHaveBeenCalledTimes(0);

    app.unmount();
    expect(disconnectSpy).toHaveBeenCalledTimes(1);
    connectSpy.mockRestore();
    disconnectSpy.mockRestore();

    // Verify stale socket1 late onclose/onerror cannot clobber active socket2,
    // and valid push message self-heals connState back to 'connected'
    const origWs = globalThis.WebSocket;
    interface MockWs {
      readyState: number;
      onopen: (() => void) | null;
      onclose: ((ev: { code: number; reason: string }) => void) | null;
      onerror: (() => void) | null;
      onmessage: ((ev: { data: string }) => void) | null;
      send: ReturnType<typeof vi.fn>;
      close: ReturnType<typeof vi.fn>;
    }
    const sockets: MockWs[] = [];
    class FakeWebSocket implements MockWs {
      static OPEN = 1;
      static CONNECTING = 0;
      static CLOSED = 3;
      readyState = 0;
      onopen: (() => void) | null = null;
      onclose: ((ev: { code: number; reason: string }) => void) | null = null;
      onerror: (() => void) | null = null;
      onmessage: ((ev: { data: string }) => void) | null = null;
      send = vi.fn();
      close = vi.fn(() => {
        this.readyState = 3;
      });
      constructor() {
        sockets.push(this);
      }
    }
    vi.useFakeTimers();
    const warnSpy = vi.spyOn(console, 'warn').mockImplementation(() => {});
    const states: string[] = [];
    const offConn = rpcClient.onConnState((st) => states.push(st));
    (globalThis as unknown as { WebSocket: typeof WebSocket }).WebSocket =
      FakeWebSocket as unknown as typeof WebSocket;
    try {
      // Connect socket1, mark it CLOSED without firing onclose yet, then connect socket2
      rpcClient.connectPush();
      const s1 = sockets[0]!;
      const savedS1Close = s1.onclose;
      const savedS1Error = s1.onerror;
      s1.readyState = 3;

      rpcClient.connectPush();
      const s2 = sockets[1]!;
      s2.readyState = 1;
      s2.onopen?.();
      // Superseded by BF-833 (R1227-035814-POWERPC, BF821_833_FE_FIX_LLD_R3.md §1.3):
      // Old spec emitted 'connected' on raw ws.onopen; BF-833 requires dm.hello { ok: true } ack before 'connected'.
      const helloReq = JSON.parse(String(s2.send.mock.calls[0]?.[0] ?? '{}')) as { id?: number };
      s2.onmessage?.({
        data: JSON.stringify({
          id: helloReq.id,
          ok: true,
          result: { boot_id: 'b-502', server_push_seq: 0, need_snapshot: false, replayed: 0 },
        }),
      });
      expect(states[states.length - 1]).toBe('connected');

      // Late callbacks from stale socket1 MUST be ignored (never emit reconnecting or clear socket2)
      savedS1Error?.();
      savedS1Close?.({ code: 1006, reason: 'stale_close' });
      expect(states[states.length - 1]).toBe('connected');
      expect(warnSpy).not.toHaveBeenCalled();

      // If active socket2 briefly errors then delivers a valid push frame, connState self-heals to 'connected'
      s2.onerror?.();
      expect(states[states.length - 1]).toBe('reconnecting');
      s2.onmessage?.({ data: JSON.stringify({ topic: 5, payload: { conv_id: 1, kind: 'heartbeat' } }) });
      expect(states[states.length - 1]).toBe('connected');

      // Active socket2 unexpected close records WS_CLOSE in clientDiagRing without console.warn spam (Stage-2 A-6)
      clientDiagRing.reset();
      s2.onclose?.({ code: 1006, reason: 'abnormal_closure' });
      expect(warnSpy).not.toHaveBeenCalled();
      const closeEntry = clientDiagRing.snapshot().find((e) => e.mod === 'CLI_WS' && e.ev === 'WS_CLOSE');
      expect(closeEntry?.fields.code).toBe(1006);

      rpcClient.disconnectPush();
    } finally {
      offConn();
      (globalThis as unknown as { WebSocket: typeof WebSocket }).WebSocket = origWs;
      warnSpy.mockRestore();
    }
  });
});

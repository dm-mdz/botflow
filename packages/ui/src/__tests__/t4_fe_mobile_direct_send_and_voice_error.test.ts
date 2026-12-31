import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { catalogStore } from '../bindings/catalog.svelte';
import { chatStore, type ChatMessage } from '../bindings/chat.svelte';
import { runSendMessageFlow } from '../bindings/chat_send_actions';
import { draftsStore } from '../bindings/drafts.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { secondClock } from '../bindings/second_clock.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { voiceAsrConfigStore } from '../bindings/voice_asr_config.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import ComposerBar from '../components/chat/ComposerBar.svelte';
import {
  createComposerVoiceFeedbackController,
  isComposerBotBusyOtherConv,
  isComposerConvStreaming,
  resolveComposerDeliveryMode,
} from '../components/chat/composer_selection';
import { pushRouter, TOPICS } from '../rpc/push_router';
import CompactChatComposer from '../shells/compact/CompactChatComposer.svelte';
import CompactChatView from '../shells/compact/CompactChatView.svelte';
import { mockRpcTransport, resetTestHarness } from './test_harness';

const decoder = new TextDecoder();

function decodeParams(bytes: Uint8Array): Record<string, unknown> {
  if (!bytes || bytes.length === 0) return {};
  try {
    const parsed = JSON.parse(decoder.decode(bytes)) as Record<string, unknown>;
    if (parsed && typeof parsed.params === 'object' && parsed.params !== null) {
      return parsed.params as Record<string, unknown>;
    }
    return parsed && typeof parsed === 'object' ? parsed : {};
  } catch (err) {
    void err;
    return {};
  }
}

function seedBotAndConvs(): void {
  workspaceStore.projects = [
    {
      id: 1,
      projUid: 'proj-t4',
      name: 'BotFlow',
      description: '',
      workspacePath: '/repo',
      managerBotId: 301,
      archived: false,
      sortOrder: 0,
      stages: [],
      homeModulesOrder: [],
    },
  ];
  workspaceStore.bots = [
    {
      id: 301,
      projId: 1,
      groupId: null,
      name: '前端研发',
      role: '研发',
      vendor: 'agy',
      model: 'gemini-4-neon-high',
      reasoningTier: 'high',
      permMode: 'default',
      isManager: false,
      sortOrder: 0,
      hidden: false,
      pinned: false,
      handoffSummary: '',
      execDeviceId: 'local',
      bindEpoch: 1,
      extraDirs: [],
    },
  ];
  chatStore.conversations = [
    { id: 101, projId: 1, title: 'dm_bot', isGroup: false, kind: 'dm_bot', dissolved: false, unreadCount: 0, memberBotIds: [301] },
    { id: 202, projId: 1, title: 'dm_human', isGroup: false, kind: 'dm_human', dissolved: false, unreadCount: 0, memberBotIds: [301] },
  ];
}

describe('Train-4 WB-2: T4-ISS-08 Direct-Send Interrupt + T4-ISS-13(BF-913) VoiceErr + BF-915 Scroll + BF-916 Tool Timer', () => {
  beforeEach(() => {
    resetTestHarness();
    chatStore.conversations = [];
    chatStore.messagesByConv = {};
    chatStore.queuedByConv = {};
    presenceStore.byBot = {};
    draftsStore.clear(101);
    draftsStore.clear(202);
    streamStore.clearConv(101);
    streamStore.clearConv(202);
    voiceAsrConfigStore.loaded = true;
    voiceAsrConfigStore.enabled = true;
  });

  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    vi.useRealTimers();
    vi.restoreAllMocks();
  });

  it('T4-ISS-08-A: composer_selection handles activeConvId<=0 & 5939 active_turns other-conv busy -> interrupt', () => {
    const busyUnknownConv = {
      botId: 301,
      state: 'THINKING' as const,
      activeConvId: 0,
      activeTurnId: 55,
      canStop: false,
      presenceSeq: 8,
      bootEpoch: 1,
      execDeviceId: '',
      leaseExpireMs: 0,
      updatedAtMs: Date.now(),
    };
    expect(isComposerBotBusyOtherConv(busyUnknownConv, 202)).toBe(true);
    expect(isComposerBotBusyOtherConv(null, 202, 101)).toBe(true);
    expect(
      isComposerConvStreaming({
        convId: 202,
        streamState: null,
        presenceEntry: busyUnknownConv,
        activeBotStreamConvId: 101,
      }),
    ).toBe(false);
    expect(resolveComposerDeliveryMode(false, true, undefined, true)).toBe('interrupt');
    expect(resolveComposerDeliveryMode(true, false)).toBe('auto');
    expect(resolveComposerDeliveryMode(true, true)).toBe('steer');
    expect(resolveComposerDeliveryMode(true, false, 'queue', true)).toBe('queue');
  });

  it('T4-ISS-08-B: CompactChatView plain Enter & Send button dispatch 5910 delivery_mode=interrupt (never queue!) when bot busy in dm_bot; Alt+Enter & Queue button still queue', async () => {
    seedBotAndConvs();
    const sentPayloads: Array<Record<string, unknown>> = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.send') {
        const params = decodeParams(req.bodyBytes);
        sentPayloads.push(params);
        const isQ = params.delivery_mode === 'queue';
        return {
          ok: true,
          result: {
            msg_id: 9400 + sentPayloads.length,
            conv_seq: sentPayloads.length,
            effective_queue_state: isQ ? 'QUEUED' : 'DISPATCHED',
            actual_delivery_mode: isQ ? 'queued' : 'interrupted',
            exec_device_offline: false,
          },
        };
      }
      if (req.method === 'chat.msg.history') return { ok: true, result: { items: [], has_more: false } };
      return { ok: true, result: {} };
    });

    // Simulate 5939 active turn in dm_bot (101) while presence has active_conv_id=0
    streamStore.beginOptimisticSend(101, { botId: 301 });
    presenceStore.ingestTopicBot({
      bot_id: 301,
      state_name: 'TOOL_CALLING',
      active_conv_id: 0,
      active_turn_id: 77,
      presence_seq: 9,
      boot_epoch: 1,
    });
    vi.spyOn(catalogStore, 'supportsSteer').mockReturnValue(true);

    draftsStore.setText(202, '直接回车打断');
    const view = render(CompactChatView, {
      convId: 202,
      projId: 1,
      botId: 301,
      onBack: vi.fn(),
      onOpenBotSpace: vi.fn(),
      onOpenPreviewUrl: vi.fn(),
    });

    const input = screen.getByTestId('phone-composer-input');
    await fireEvent.keyDown(input, { key: 'Enter' });
    await waitFor(() => {
      expect(sentPayloads.length).toBe(1);
      expect(draftsStore.get(202).text).toBe('');
    });
    expect(sentPayloads[0]?.delivery_mode).toBe('interrupt');

    // Explicit Alt+Enter still queues
    draftsStore.setText(202, 'AltEnter 排队');
    await tick();
    await fireEvent.keyDown(input, { key: 'Enter', altKey: true });
    await waitFor(() => {
      expect(sentPayloads.length).toBe(2);
      expect(draftsStore.get(202).text).toBe('');
    });
    expect(sentPayloads[1]?.delivery_mode).toBe('queue');

    // Explicit Queue button still queues
    draftsStore.setText(202, '点按钮排队');
    await tick();
    await fireEvent.click(screen.getByTestId('phone-composer-queue-btn'));
    await waitFor(() => {
      expect(sentPayloads.length).toBe(3);
      expect(draftsStore.get(202).text).toBe('');
    });
    expect(sentPayloads[2]?.delivery_mode).toBe('queue');

    // Same-conv non-steerable turn: plain Enter dispatches direct 'auto' (never forced 'queue', BF-622/BF-725 parity)
    view.unmount();
    streamStore.clearConv(101);
    streamStore.clearConv(202);
    streamStore.beginOptimisticSend(202, { botId: 301 });
    presenceStore.ingestTopicBot({
      bot_id: 301,
      state_name: 'STREAMING',
      active_conv_id: 202,
      active_turn_id: 88,
      presence_seq: 10,
      boot_epoch: 1,
    });
    vi.spyOn(catalogStore, 'supportsSteer').mockReturnValue(false);
    draftsStore.setText(202, '非steer回车直发');
    const view2 = render(CompactChatView, {
      convId: 202,
      projId: 1,
      botId: 301,
      onBack: vi.fn(),
      onOpenBotSpace: vi.fn(),
      onOpenPreviewUrl: vi.fn(),
    });
    await tick();
    await fireEvent.keyDown(screen.getByTestId('phone-composer-input'), { key: 'Enter' });
    await waitFor(() => {
      expect(sentPayloads.length).toBe(4);
      expect(draftsStore.get(202).text).toBe('');
    });
    expect(sentPayloads[3]?.delivery_mode).toBe('auto');
    view2.unmount();
  });

  it('T4-ISS-08-C: runSendMessageFlow immediately renders optimistic DISPATCHED user bubble & begins optimistic send on deliveryMode=interrupt even while bot busy elsewhere', async () => {
    const upserted: ChatMessage[] = [];
    const beginOpt = vi.fn(() => true);
    let resolveRpc!: (v: Record<string, unknown>) => void;
    const rpcPending = new Promise<Record<string, unknown>>((r) => {
      resolveRpc = r;
    });

    const promise = runSendMessageFlow(
      202,
      '打断主对话',
      { botId: 301, deliveryMode: 'interrupt' },
      {
        getMessages: () => upserted,
        setMessages: () => undefined,
        upsertMessage: (m) => upserted.push(m),
        getConvMeta: () => ({ isGroup: false, memberBotIds: [301] }),
        addPendingSend: () => undefined,
        deletePendingSend: () => undefined,
        clearDraft: () => undefined,
      },
      {
        generateClientMsgId: () => 'cm-int-1',
        computeSendBaseline: () => ({ baselineMsgId: 0, baselineConvSeq: 0 }),
        resolveTargetBotIdForSend: () => 301,
        execSendChatMessageRpc: () => rpcPending,
        isBotBusy: () => true,
        getHotStream: () => null,
        beginOptimisticSend: beginOpt,
        updateOptimisticSend: () => undefined,
        clearOptimistic: () => undefined,
      },
    );

    // Optimistic bubble & stream indicator appear BEFORE 5910 ACK resolves
    expect(upserted.length).toBe(1);
    expect(upserted[0]).toMatchObject({
      content: '打断主对话',
      queueState: 'DISPATCHED',
      status: 'DISPATCHED',
      actualDeliveryMode: 'interrupted',
    });
    expect(beginOpt).toHaveBeenCalledTimes(1);

    resolveRpc({ msg_id: 9501, conv_seq: 1, effective_queue_state: 'DISPATCHED', actual_delivery_mode: 'interrupted' });
    const sent = await promise;
    expect(sent.id).toBe(9501);
    expect(sent.queueState).toBe('DISPATCHED');
  });

  it('T4-ISS-13 (BF-913): voice feedback controller + CompactChatComposer + ComposerBar auto-dismiss voiceError in 3800ms & clear immediately on interact/conv-switch/unmount while preserving sendError', async () => {
    vi.useFakeTimers();

    // 1. Unit contract of shared controller
    let hint: string | null = null;
    let err: string | null = null;
    const ctrl = createComposerVoiceFeedbackController({
      onHintChange: (m) => (hint = m),
      onErrorChange: (m) => (err = m),
    });
    ctrl.showError('声音太小，未识别到语音');
    expect(err).toBe('声音太小，未识别到语音');
    vi.advanceTimersByTime(3799);
    expect(err).toBe('声音太小，未识别到语音');
    vi.advanceTimersByTime(1);
    expect(err).toBeNull();
    ctrl.showHint('提示');
    expect(hint).toBe('提示');
    ctrl.clearAll();
    expect(hint).toBeNull();

    // 2. Mounted CompactChatComposer: voice error auto-dismisses in 3.8s & clears on typing; non-voice sendError persists
    mockRpcTransport(async (req) => {
      if (req.method === 'voice.asr.config.get') {
        return { ok: true, result: { enabled: true, language: 'zh', format_bullets: false } };
      }
      if (req.method === 'voice.session.start') {
        return { ok: false, error: { code: -206008, name: 'BF_VOICE_PIPE_E_EMPTY', message: 'empty audio' } };
      }
      return { ok: true, result: {} };
    });

    const compactView = render(CompactChatComposer, {
      convId: 202,
      projId: 1,
      draftText: '',
      isStreaming: false,
      sending: false,
      sendError: null,
      modelChipLabel: 'Gemini',
      permLabel: '标准审批',
      onDraftChange: vi.fn(),
      onSend: vi.fn(),
      onStop: vi.fn(),
    });

    await fireEvent.click(screen.getByTestId('phone-composer-voice-btn'));
    await vi.advanceTimersByTimeAsync(10);
    expect(screen.getByTestId('phone-composer-error')).toBeTruthy();

    await vi.advanceTimersByTimeAsync(3800);
    await tick();
    expect(screen.queryByTestId('phone-composer-error')).toBeNull();

    // Trigger voice error again -> typing clears immediately
    await fireEvent.click(screen.getByTestId('phone-composer-voice-btn'));
    await vi.advanceTimersByTimeAsync(10);
    expect(screen.getByTestId('phone-composer-error')).toBeTruthy();
    await fireEvent.input(screen.getByTestId('phone-composer-input'), { target: { value: 'a' } });
    await tick();
    expect(screen.queryByTestId('phone-composer-error')).toBeNull();

    // Critical non-voice sendError is NOT dismissed by typing or 3.8s timer
    await compactView.rerender({
      convId: 202,
      projId: 1,
      draftText: 'a',
      isStreaming: false,
      sending: false,
      sendError: '无法连通主设备',
      modelChipLabel: 'Gemini',
      permLabel: '标准审批',
      onDraftChange: vi.fn(),
      onSend: vi.fn(),
      onStop: vi.fn(),
    });
    await vi.advanceTimersByTimeAsync(5000);
    await fireEvent.input(screen.getByTestId('phone-composer-input'), { target: { value: 'ab' } });
    expect(screen.getByTestId('phone-composer-error').textContent).toContain('无法连通主设备');
    compactView.unmount();

    // 3. Mounted Desktop ComposerBar: voice error auto-dismisses in 3.8s & clears on typing
    const deskView = render(ComposerBar, { convId: 202, botId: 301, initialVendor: 'agy', initialModel: 'gemini-4' });
    await fireEvent.click(screen.getByTestId('composer-voice-btn'));
    await vi.advanceTimersByTimeAsync(10);
    expect(deskView.container.querySelector('.bf-cp-err')).toBeTruthy();
    await vi.advanceTimersByTimeAsync(3800);
    await tick();
    expect(deskView.container.querySelector('.bf-cp-err')).toBeNull();

    // Re-trigger -> clear immediately on box click
    await fireEvent.click(screen.getByTestId('composer-voice-btn'));
    await vi.advanceTimersByTimeAsync(10);
    expect(deskView.container.querySelector('.bf-cp-err')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('composer-bar'));
    await tick();
    expect(deskView.container.querySelector('.bf-cp-err')).toBeNull();
    deskView.unmount();
  });

  it('BF-915: live voice dictation rAF-scrolls textarea to bottom in both CompactChatComposer and ComposerBar', async () => {
    const rafQueue: FrameRequestCallback[] = [];
    vi.spyOn(window, 'requestAnimationFrame').mockImplementation((cb) => {
      rafQueue.push(cb);
      return rafQueue.length;
    });
    const flushRaf = (): void => {
      for (const cb of rafQueue.splice(0)) cb(performance.now());
    };

    let startedCount = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'voice.asr.config.get') return { ok: true, result: { enabled: true, language: 'zh', format_bullets: false } };
      if (req.method === 'voice.session.start') {
        startedCount += 1;
        return { ok: true, result: { ok: true, session_id: 77 } };
      }
      if (req.method === 'voice.session.stop') return { ok: true, result: { ok: true } };
      return { ok: true, result: {} };
    });

    // 1. CompactChatComposer
    draftsStore.setText(202, '第一段语音内容');
    const cView = render(CompactChatComposer, {
      convId: 202,
      projId: 1,
      draftText: draftsStore.get(202).text,
      isStreaming: false,
      sending: false,
      sendError: null,
      modelChipLabel: 'Gemini',
      permLabel: '标准审批',
      onDraftChange: (v: string) => draftsStore.setText(202, v),
      onSend: vi.fn(),
      onStop: vi.fn(),
    });
    const cInput = screen.getByTestId('phone-composer-input') as HTMLTextAreaElement;
    Object.defineProperty(cInput, 'scrollHeight', { configurable: true, value: 420 });
    cInput.scrollTop = 0;

    await fireEvent.click(screen.getByTestId('phone-composer-voice-btn'));
    await waitFor(() => expect(startedCount).toBe(1));
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      payload: {
        session_id: 77,
        conv_id: 202,
        state: 'rec',
        seg_seq: 1,
        final_text: '继续追加很长的语音转写结果',
      },
    });
    await tick();
    await Promise.resolve();
    flushRaf();
    expect(cInput.scrollTop).toBe(420);
    cView.unmount();

    // 2. Desktop ComposerBar
    draftsStore.setText(202, '桌面语音开头');
    const dView = render(ComposerBar, { convId: 202, botId: 301, initialVendor: 'agy', initialModel: 'gemini-4' });
    const dInput = screen.getByTestId('composer-textarea') as HTMLTextAreaElement;
    Object.defineProperty(dInput, 'scrollHeight', { configurable: true, value: 510 });
    dInput.scrollTop = 0;

    await fireEvent.click(screen.getByTestId('composer-voice-btn'));
    await waitFor(() => expect(startedCount).toBe(2));
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      payload: {
        session_id: 77,
        conv_id: 202,
        state: 'rec',
        seg_seq: 2,
        final_text: '桌面继续实时语音输入',
      },
    });
    await tick();
    await Promise.resolve();
    flushRaf();
    expect(dInput.scrollTop).toBe(510);
    dView.unmount();
  });

  it('BF-916: CompactChatView keeps secondClock.subscribe() active for live running tool steps across landscape->portrait remount', async () => {
    seedBotAndConvs();
    const unsubSpy = vi.fn();
    const subSpy = vi.spyOn(secondClock, 'subscribe').mockReturnValue(unsubSpy);

    chatStore.messagesByConv = {
      202: [
        {
          id: 9601,
          convId: 202,
          convSeq: 1,
          senderRole: 'assistant',
          senderBotId: 301,
          senderName: '前端研发',
          content: '',
          toolSteps: [{ id: 'tool-live-1', name: 'run_command', status: 'running', summary: 'vitest' }],
          status: 'SENT',
          msgStatus: 'done',
          createdAtMs: Date.now() - 3000,
        },
      ],
    };
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.history') return { ok: true, result: { items: [], has_more: false } };
      return { ok: true, result: {} };
    });

    const view = render(CompactChatView, {
      convId: 202,
      projId: 1,
      botId: 301,
      onBack: vi.fn(),
      onOpenBotSpace: vi.fn(),
      onOpenPreviewUrl: vi.fn(),
    });
    await tick();
    expect(subSpy).toHaveBeenCalledTimes(1);

    view.unmount();
    expect(unsubSpy).toHaveBeenCalledTimes(1);
  });
});

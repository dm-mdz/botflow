import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import type { RpcTransportRequest } from '../rpc/client';
import { chatStore, type ConversationItem } from '../bindings/chat.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { prefsStore } from '../bindings/prefs.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { routerStore } from '../bindings/router.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot, normalizeProject } from '../bindings/workspace_normalizers';
import MessageBubble from '../components/chat/MessageBubble.svelte';
import { continueConvMessage, type ChatTimelineMsg } from '../components/chat/chat_timeline_merge';
import CompactChatView from '../shells/compact/CompactChatView.svelte';
import { mockRpcTransport, resetTestHarness } from './test_harness';

function parseParams(req: RpcTransportRequest): Record<string, unknown> {
  if (!req.bodyBytes || req.bodyBytes.byteLength === 0) return {};
  try {
    const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as {
      params?: Record<string, unknown>;
    };
    return parsed.params ?? {};
  } catch {
    return {};
  }
}

function makeAssistantTimelineMsg(overrides: Partial<ChatTimelineMsg> = {}): ChatTimelineMsg {
  return {
    key: 'msg:501',
    id: 501,
    convId: 63901,
    convSeq: 2,
    senderRole: 'assistant',
    senderBotId: 11,
    senderName: 'DevBot',
    content: 'partial output',
    status: 'SENT',
    queueState: 'SENT',
    msgStatus: 'aborted',
    aborted: true,
    streaming: false,
    turnId: 91,
    turnUid: 'turn_639_91',
    createdAtMs: 1_700_000_000_000,
    ...overrides,
  };
}

function seedConvAndBot(convId = 63901, convUid = 'conv_uid_63901', botId = 11, botUid = 'bot_uid_11'): void {
  const proj = normalizeProject({ id: 1, name: 'BF1135Proj', work_dir: '/tmp/bf1135', manager_bot_id: botId });
  const bot = normalizeBot({
    id: botId,
    proj_id: 1,
    bot_uid: botUid,
    name: 'DevBot',
    vendor: 'agy',
    model: 'gemini-4-neon-high',
    dm_conv_id: convId,
  });
  const conv: ConversationItem = {
    id: convId,
    convUid,
    projId: 1,
    title: 'DevBot',
    kind: 'dm_human',
    isGroup: false,
    dissolved: false,
    lastSeq: 2,
    lastMsgMs: 1_700_000_000_000,
    memberBotIds: [botId],
  };
  workspaceStore.projects = [proj];
  workspaceStore.bots = [bot];
  chatStore.conversations = [conv];
  routerStore.projId = 1;
  routerStore.convId = convId;
  routerStore.selectedBotId = botId;
}

describe('BF-639-D & BF-1135: Scoped Continue UX, stop chips, 5913 UIDs & DM_BUSY live resync/feedback', () => {
  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
    mockRpcTransport(null);
    resetTestHarness();
    prefsStore.setLang('zh-CN');
    chatStore.resetForHostSwitch();
    streamStore.resetForHostSwitch();
    draftsStore.clearAll();
    presenceStore.byBot = {};
    workspaceStore.bots = [];
    workspaceStore.projects = [];
  });

  it('hides Continue button on user_stop / preempt_human / superseded and shows muted stop chip instead', () => {
    for (const [reason, expectedChip] of [
      ['user_stop', '已停止'],
      ['preempt_human', '已切换新请求'],
      ['superseded', '已切换新请求'],
    ] as const) {
      const msg = makeAssistantTimelineMsg({ id: 501, abortReason: reason });
      const view = render(MessageBubble, { msg, fallbackBotId: 11, isLatestAssistantInConv: true });
      expect(screen.queryByTestId('msg-continue-btn-501')).toBeNull();
      const chip = screen.getByTestId('msg-stop-chip-501');
      expect(chip.textContent).toContain(expectedChip);
      view.unmount();
    }
  });

  it('hides Continue button when bot is busy or message is not the latest assistant turn', () => {
    const msg = makeAssistantTimelineMsg({ id: 502, key: 'msg:502', abortReason: 'exec_crash' });

    // 1. Bot is busy (THINKING) -> hidden
    presenceStore.ingestTopicBot({ bot_id: 11, state: 5, state_name: 'THINKING', presence_seq: 1 });
    const busyView = render(MessageBubble, { msg, fallbackBotId: 11, isLatestAssistantInConv: true });
    expect(screen.queryByTestId('msg-continue-btn-502')).toBeNull();
    busyView.unmount();

    // 2. Bot idle, explicit isLatestAssistantInConv=false -> hidden
    presenceStore.byBot = {};
    const olderExplicit = render(MessageBubble, { msg, fallbackBotId: 11, isLatestAssistantInConv: false });
    expect(screen.queryByTestId('msg-continue-btn-502')).toBeNull();
    olderExplicit.unmount();

    // 3. Bot idle, self-contained chatStore tail scan finds newer assistant turn -> hidden
    chatStore.messagesByConv = {
      63901: [
        { ...msg },
        { ...msg, id: 503, convSeq: 3, msgStatus: 'done', aborted: false, content: 'newer reply' },
      ],
    };
    const olderTailScan = render(MessageBubble, { msg, fallbackBotId: 11 });
    expect(screen.queryByTestId('msg-continue-btn-502')).toBeNull();
    olderTailScan.unmount();
  });

  it('sends conv_uid/bot_uid/target_turn_uid on Desktop Continue, locks rapid double-click, and handles happy path cleanly', async () => {
    seedConvAndBot(63901, 'conv_uid_63901', 11, 'bot_uid_11');
    const msg = makeAssistantTimelineMsg({
      id: 504,
      key: 'msg:504',
      abortReason: 'exec_crash',
      turnUid: 'turn_crash_504',
    });

    const continueCalls: Array<Record<string, unknown>> = [];
    let resolveRpc!: () => void;
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.continue') {
        continueCalls.push(parseParams(req));
        await new Promise<void>((res) => { resolveRpc = res; });
        return { ok: true, result: { ok: true } };
      }
      return { ok: true, result: {} };
    });

    const view = render(MessageBubble, { msg, fallbackBotId: 11, isLatestAssistantInConv: true });
    const btn = screen.getByTestId('msg-continue-btn-504') as HTMLButtonElement;
    expect(btn.getAttribute('aria-label')).toBeTruthy();
    expect(btn.getAttribute('title')).toBeNull();

    // Rapid double-click while in flight dispatches ONLY 1 RPC
    await fireEvent.click(btn);
    await tick();
    expect(btn.disabled).toBe(true);
    await fireEvent.click(btn);
    expect(continueCalls).toHaveLength(1);
    expect(continueCalls[0]).toMatchObject({
      conv_id: 63901,
      bot_id: 11,
      conv_uid: 'conv_uid_63901',
      bot_uid: 'bot_uid_11',
      target_turn_uid: 'turn_crash_504',
    });

    resolveRpc();
    await vi.waitFor(() => expect(btn.disabled).toBe(false));
    expect(screen.queryByTestId('msg-continue-err-504')).toBeNull();
    view.unmount();
  });

  it('on DM_BUSY (-100005 / -15): resyncs live stream + history + snapshot; attaches silently if live stream resumes OR shows localized ZH/EN feedback (never raw DM_BUSY)', async () => {
    seedConvAndBot(63901, 'conv_uid_63901', 11, 'bot_uid_11');
    const clearSpy = vi.spyOn(presenceStore, 'clearLocalClearedOnReconnect');
    const historySpy = vi.spyOn(chatStore, 'loadHistory').mockResolvedValue([]);
    const snapSpy = vi.spyOn(workspaceStore, 'loadSnapshot').mockResolvedValue(undefined);

    // Case A: DM_BUSY (-100005) + live stream attaches during resync -> outcome='resumed_live' & 0 error banner
    let attachLive = true;
    const resumeSpy = vi.spyOn(streamStore, 'resumeActiveStreams').mockImplementation(async (cid) => {
      if (attachLive && cid) streamStore.beginOptimisticSend(cid, { botId: 11 });
      return attachLive ? 1 : 0;
    });
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.continue') {
        return { ok: false, error: { code: -100005, name: 'DM_BUSY', message: 'DM_BUSY' } };
      }
      return { ok: true, result: {} };
    });

    const resLive = await continueConvMessage(63901, 11, { targetTurnUid: 'turn_live_1' });
    expect(resLive).toEqual({ outcome: 'resumed_live' });
    expect(clearSpy).toHaveBeenCalledTimes(1);
    expect(resumeSpy).toHaveBeenCalledWith(63901, { bypassCooldown: true });
    expect(historySpy).toHaveBeenCalledWith(63901);
    expect(snapSpy).toHaveBeenCalledTimes(1);

    // Case B: DM_BUSY (-15) + still busy (no active stream) -> shows ZH feedback on BOTH Continue & Error-Retry cards, then EN feedback
    attachLive = false;
    streamStore.resetForHostSwitch();
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.continue') {
        return { ok: false, error: { code: -15, name: 'DM_BUSY', message: 'DM_BUSY' } };
      }
      return { ok: true, result: {} };
    });

    // B1: Continue bar (ZH)
    const msgCont = makeAssistantTimelineMsg({ id: 505, key: 'msg:505', abortReason: 'exec_crash', turnUid: 'turn_505' });
    const viewCont = render(MessageBubble, { msg: msgCont, fallbackBotId: 11, isLatestAssistantInConv: true });
    await fireEvent.click(screen.getByTestId('msg-continue-btn-505'));
    const errCont = await screen.findByTestId('msg-continue-err-505');
    expect(errCont.textContent).toContain('Bot 当前仍在处理中，已同步最新状态，请稍后再试');
    expect(errCont.textContent).not.toMatch(/DM_BUSY|-15|-100005/);
    viewCont.unmount();

    // B2: Error-Retry card (EN)
    prefsStore.setLang('en-US');
    const msgErr = makeAssistantTimelineMsg({
      id: 506,
      key: 'msg:506',
      msgStatus: 'error',
      errorMessage: 'upstream timeout',
      turnUid: 'turn_506',
    });
    const viewErr = render(MessageBubble, { msg: msgErr, fallbackBotId: 11, isLatestAssistantInConv: true });
    await fireEvent.click(screen.getByTestId('msg-error-retry-btn-506'));
    const errRetry = await screen.findByTestId('msg-continue-err-506');
    expect(errRetry.textContent).toContain('Bot is still processing — synced latest status, please try again shortly');
    expect(errRetry.textContent).not.toMatch(/DM_BUSY|-15|-100005/);
    viewErr.unmount();
  });

  it('shows localized error on non-DM_BUSY failure and unlocks Continue button for clean retry', async () => {
    seedConvAndBot(63901, 'conv_uid_63901', 11, 'bot_uid_11');
    const msg = makeAssistantTimelineMsg({ id: 507, key: 'msg:507', abortReason: 'exec_crash', turnUid: 'turn_507' });

    let attempt = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.continue') {
        attempt += 1;
        if (attempt === 1) return { ok: false, error: { code: -1, name: 'BF_INTERNAL', message: 'BF_INTERNAL_ERR' } };
        return { ok: true, result: { ok: true } };
      }
      return { ok: true, result: {} };
    });

    const view = render(MessageBubble, { msg, fallbackBotId: 11, isLatestAssistantInConv: true });
    const btn = screen.getByTestId('msg-continue-btn-507') as HTMLButtonElement;
    await fireEvent.click(btn);
    const errEl = await screen.findByTestId('msg-continue-err-507');
    expect(errEl.textContent).toContain('继续生成失败');
    expect(errEl.textContent).not.toContain('BF_INTERNAL');
    expect(btn.disabled).toBe(false);

    // Retry succeeds and clears error feedback
    await fireEvent.click(btn);
    await vi.waitFor(() => expect(screen.queryByTestId('msg-continue-err-507')).toBeNull());
    expect(attempt).toBe(2);
    view.unmount();
  });

  it('Mobile CompactChatView sends conv_uid/bot_uid/target_turn_uid, locks while in flight, and surfaces localized DM_BUSY feedback', async () => {
    seedConvAndBot(63902, 'conv_uid_mobile_63902', 11, 'bot_uid_11');
    const crashedMsg = makeAssistantTimelineMsg({
      id: 508,
      key: 'msg:508',
      convId: 63902,
      abortReason: 'exec_crash',
      turnUid: 'turn_mobile_508',
    });
    chatStore.messagesByConv = { 63902: [crashedMsg] };
    vi.spyOn(streamStore, 'resumeActiveStreams').mockResolvedValue(0);
    vi.spyOn(chatStore, 'loadHistory').mockResolvedValue([]);
    vi.spyOn(workspaceStore, 'loadSnapshot').mockResolvedValue(undefined);

    const calls: Array<Record<string, unknown>> = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.continue') {
        calls.push(parseParams(req));
        return { ok: false, error: { code: -100005, name: 'DM_BUSY', message: 'DM_BUSY' } };
      }
      return { ok: true, result: {} };
    });

    const view = render(CompactChatView, {
      convId: 63902,
      projId: 1,
      botId: 11,
      onBack: vi.fn(),
      onOpenBotSpace: vi.fn(),
      onOpenPreviewUrl: vi.fn(),
    });
    await tick();

    const btn = screen.getByTestId('msg-continue-btn-508');
    await fireEvent.click(btn);
    await vi.waitFor(() => expect(calls).toHaveLength(1));
    expect(calls[0]).toMatchObject({
      conv_id: 63902,
      bot_id: 11,
      conv_uid: 'conv_uid_mobile_63902',
      bot_uid: 'bot_uid_11',
      target_turn_uid: 'turn_mobile_508',
    });
    await vi.waitFor(() => {
      expect(view.container.textContent).toContain('Bot 当前仍在处理中，已同步最新状态，请稍后再试');
    });
    view.unmount();
  });
});

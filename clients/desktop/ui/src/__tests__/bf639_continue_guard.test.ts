import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, describe, expect, it } from 'vitest';
import type { RpcTransportRequest } from '../rpc/client';
import { chatStore } from '../stores/chat.svelte';
import { presenceStore } from '../stores/presence.svelte';
import { workspaceStore } from '../stores/workspace.svelte';
import { normalizeBot } from '../stores/workspace_normalizers';
import MessageBubble from '../view/chat/MessageBubble.svelte';
import type { ChatTimelineMsg } from '../view/chat/chat-timeline-merge';
import { mockRpcTransport } from './test_harness';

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

describe('BF-639-D: Scoped Continue UX, stop chips & 5913 target_turn_uid contract', () => {
  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    chatStore.messagesByConv = {};
    presenceStore.byBot = {};
    workspaceStore.bots = [];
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

    // 3. Bot idle, self-contained chatStore tail scan finds newer assistant turn -> hidden (0 ChatPane edits needed!)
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

  it('shows Continue button ONLY on latest crashed assistant turn when idle, sends target_turn_uid on 5913, ignores DM_BUSY cleanly, and has no native title attribute', async () => {
    workspaceStore.bots = [
      normalizeBot({ id: 11, proj_id: 1, bot_uid: 'bot_uid_11', name: 'DevBot', vendor: 'agy', model: 'gemini-4-neon-high' }),
    ];
    const msg = makeAssistantTimelineMsg({
      id: 504,
      key: 'msg:504',
      abortReason: 'exec_crash',
      turnUid: 'turn_crash_504',
    });

    const continueCalls: Array<Record<string, unknown>> = [];
    let returnBusy = false;
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.continue') {
        continueCalls.push(parseParams(req));
        if (returnBusy) {
          return { ok: false, error: { code: -15, name: 'DM_BUSY', message: 'DM_BUSY' } };
        }
        return { ok: true, result: { ok: true } };
      }
      return { ok: true, result: {} };
    });

    const view = render(MessageBubble, { msg, fallbackBotId: 11, isLatestAssistantInConv: true });
    const btn = screen.getByTestId('msg-continue-btn-504');
    expect(btn.getAttribute('aria-label')).toBeTruthy();
    expect(btn.getAttribute('title')).toBeNull();

    await fireEvent.click(btn);
    await tick();
    expect(continueCalls).toHaveLength(1);
    expect(continueCalls[0]?.target_turn_uid).toBe('turn_crash_504');
    expect(continueCalls[0]?.bot_uid).toBe('bot_uid_11');
    expect(screen.queryByTestId('msg-continue-err-504')).toBeNull();

    // DM_BUSY response must be swallowed cleanly without exposing raw DM_BUSY error code
    returnBusy = true;
    await fireEvent.click(btn);
    await tick();
    expect(screen.queryByTestId('msg-continue-err-504')).toBeNull();
    view.unmount();
  });
});

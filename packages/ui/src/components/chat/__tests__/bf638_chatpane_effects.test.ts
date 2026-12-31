import { cleanup, render } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, describe, expect, it } from 'vitest';
import { mockRpcTransport } from '../../../__tests__/test_harness';
import { VOICE_PAUSE_LONG_MS, VOICE_PAUSE_SHORT_MS } from '@botflow/core/state/voice';
import { chatStore } from '../../../bindings/chat.svelte';
import { presenceStore } from '../../../bindings/presence.svelte';
import { streamStore } from '../../../bindings/stream.svelte';
import { workspaceStore } from '../../../bindings/workspace.svelte';
import { normalizeBot, normalizeProject } from '../../../bindings/workspace_normalizers';
import ChatPane from '../ChatPane.svelte';

describe('BF-638 P0-7, D2 & BF-643-N5: Split ChatPane hot/cold $effect & Bot View resume', () => {
  const CONV_ID = 63807;
  const BOT_ID = 707;

  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    streamStore.clearConv(CONV_ID);
    presenceStore.byBot = {};
    chatStore.conversations = [];
    chatStore.messagesByConv = {};
    workspaceStore.projects = [];
    workspaceStore.bots = [];
  });

  it('P0-7: cycling presenceStore (IDLE->THINKING->TOOL_CALLING->STREAMING->IDLE) triggers 0 extra chat.msg.history calls while THINKING/TOOL_CALLING trigger resumeActiveStreams', async () => {
    const bot = normalizeBot({
      id: BOT_ID,
      proj_id: 1,
      name: 'CoreBot',
      vendor: 'agy',
      model: 'gemini-4-neon-high',
      is_manager: true,
    });
    workspaceStore.projects = [normalizeProject({ id: 1, name: 'BF', work_dir: '/repo', manager_bot_id: BOT_ID })];
    workspaceStore.bots = [bot];
    chatStore.conversations = [
      { id: CONV_ID, projId: 1, title: 'CoreBot', isGroup: false, dissolved: false, memberBotIds: [BOT_ID], unreadCount: 0, pinned: false },
    ];

    let historyCalls = 0;
    let resumeCalls = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.history') {
        historyCalls += 1;
        return { ok: true, result: { items: [] } };
      }
      if (req.method === 'chat.stream.resume') {
        resumeCalls += 1;
        return { ok: true, result: { active: false } };
      }
      return { ok: true, result: {} };
    });

    const view = render(ChatPane, { convId: CONV_ID, projId: 1 });
    await tick();
    await Promise.resolve();
    const initialHistoryCalls = historyCalls;
    expect(initialHistoryCalls).toBe(1);
    expect(resumeCalls).toBe(0);

    // Cycle presence through THINKING -> TOOL_CALLING -> STREAMING -> IDLE
    presenceStore.ingestTopicBot({ bot_id: BOT_ID, state: 5, state_name: 'THINKING', active_conv_id: CONV_ID, boot_epoch: 10, presence_seq: 1 });
    await tick();
    await Promise.resolve();
    expect(historyCalls).toBe(initialHistoryCalls);
    expect(resumeCalls).toBeGreaterThanOrEqual(1);

    const afterThinkingResume = resumeCalls;
    presenceStore.ingestTopicBot({ bot_id: BOT_ID, state: 6, state_name: 'TOOL_CALLING', active_conv_id: CONV_ID, boot_epoch: 10, presence_seq: 2 });
    await tick();
    await Promise.resolve();
    expect(historyCalls).toBe(initialHistoryCalls);
    // P0-FE-5929-STORM (#32744): rapid TOOL_CALLING push within 3s throttle window MUST NOT storm 5929
    expect(resumeCalls).toBe(afterThinkingResume);

    presenceStore.ingestTopicBot({ bot_id: BOT_ID, state: 3, state_name: 'STREAMING', active_conv_id: CONV_ID, boot_epoch: 10, presence_seq: 3 });
    await tick();
    presenceStore.ingestTopicBot({ bot_id: BOT_ID, state: 0, state_name: 'IDLE', boot_epoch: 10, presence_seq: 4 });
    await tick();
    await Promise.resolve();
    expect(historyCalls).toBe(initialHistoryCalls);

    view.unmount();
  });

  it('D2: BF-867/BF-897 voice pause defaults remain pinned at 1400/1200 ms', () => {
    expect(VOICE_PAUSE_SHORT_MS).toBe(1_400);
    expect(VOICE_PAUSE_LONG_MS).toBe(1_200);
  });
});

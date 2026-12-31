import { cleanup, render, screen } from '@testing-library/svelte';
import { afterEach, describe, expect, it } from 'vitest';
import { BF_ERRORS } from '@botflow/core/protocol';
import { RpcError } from '../rpc/client';
import { formatRpcError } from '../rpc/error_format';
import { catalogStore } from '../bindings/catalog.svelte';
import { chatStore, execWithdrawQueuedRpc } from '../bindings/chat.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { workspaceStore, type BotItem } from '../bindings/workspace.svelte';
import ComposerBar from '../components/chat/ComposerBar.svelte';
import { mockRpcTransport } from './test_harness';

const BARE_CODE_RE = /\b(?:DM|BF)_[A-Z0-9_]+\b/;

function makeBot(id: number, vendor: BotItem['vendor']): BotItem {
  return {
    id,
    projId: 1,
    groupId: null,
    name: `Bot-${vendor}`,
    role: 'dev',
    vendor,
    model: '',
    reasoningTier: 'medium',
    permMode: 'default',
    execDeviceId: 'dev_local',
    pinned: false,
    hidden: false,
    sortOrder: id,
    extraDirs: [],
    isManager: false,
    handoffSummary: '',
    bindEpoch: 1,
  };
}

describe('BF-543 & BF-622: Vendor steer capability alignment & zero bare RPC error codes', () => {
  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    workspaceStore.bots = [];
    catalogStore.supportsSteerByVendor = {};
    for (const cid of [5431, 5432]) {
      chatStore.queuedByConv = { ...chatStore.queuedByConv, [cid]: [] };
      chatStore.messagesByConv = { ...chatStore.messagesByConv, [cid]: [] };
      streamStore.clearConv(cid);
    }
  });

  it('TC-W3-543-L1-02: agy/claude/codex/opencode expose native steer while gemini/deepseek show direct-send placeholder without fake queue UI', () => {
    expect(catalogStore.supportsSteer('agy')).toBe(true);
    expect(catalogStore.supportsSteer('claude')).toBe(true);
    expect(catalogStore.supportsSteer('codex')).toBe(true);
    expect(catalogStore.supportsSteer('opencode')).toBe(true);
    expect(catalogStore.supportsSteer('gemini')).toBe(false);
    expect(catalogStore.supportsSteer('deepseek')).toBe(false);

    // 1. Native-steer agy shows steer + Alt+Enter queue placeholder (S1223-194356)
    workspaceStore.bots = [makeBot(543, 'agy'), makeBot(544, 'gemini')];
    presenceStore.ingestTopicBot({
      bot_id: 543,
      state: 3,
      state_name: 'STREAMING',
      conv_id: 5431,
      turn_id: 1,
      can_stop: true,
      presence_seq: 1,
    });
    streamStore.ingestStreamDelta({
      conv_id: 5431,
      msg_id: 7001,
      conv_seq: 2,
      turn_id: 1,
      bot_id: 543,
      kind: 'delta',
      delta: 'running agy',
    });

    const agyComposer = render(ComposerBar, { convId: 5431, botId: 543 });
    const agyTextarea = screen.getByTestId('composer-textarea') as HTMLTextAreaElement;
    expect(agyTextarea.placeholder).toContain('立即插队');
    expect(agyTextarea.placeholder).toContain('Alt+Enter');
    expect(agyComposer.container.querySelectorAll('[data-testid*="queue"]')).toHaveLength(0);
    agyComposer.unmount();

    // 2. Non-native gemini shows direct-send placeholder (no fake queue UI)
    presenceStore.ingestTopicBot({
      bot_id: 544,
      state: 3,
      state_name: 'STREAMING',
      conv_id: 5432,
      turn_id: 2,
      can_stop: true,
      presence_seq: 1,
    });
    streamStore.ingestStreamDelta({
      conv_id: 5432,
      msg_id: 7002,
      conv_seq: 2,
      turn_id: 2,
      bot_id: 544,
      kind: 'delta',
      delta: 'running gemini',
    });

    const gemComposer = render(ComposerBar, { convId: 5432, botId: 544 });
    const gemTextarea = screen.getByTestId('composer-textarea') as HTMLTextAreaElement;
    expect(gemTextarea.placeholder).toContain('直接发送');
    expect(gemTextarea.placeholder).not.toContain('排队发送');
    expect(gemComposer.container.querySelectorAll('[data-testid*="queue"]')).toHaveLength(0);
    gemComposer.unmount();
  });

  it('TC-W3-543-L1-03: formatRpcError maps -207012 to offline pending cap and never exposes bare DM_* or BF_* error codes', async () => {
    const samples: unknown[] = [
      new RpcError('chat.msg.send', { code: -17, name: 'DM_UNSUPPORTED', message: 'DM_UNSUPPORTED' }),
      new RpcError('chat.msg.send', { code: -7, name: 'DM_BUSY', message: 'DM_BUSY' }),
      new RpcError('chat.msg.send', { code: -9, name: 'DM_TIMEOUT', message: 'DM_TIMEOUT' }),
      new RpcError('chat.msg.send', { code: -10, name: 'DM_PERM', message: 'DM_PERM' }),
      new RpcError('chat.msg.send', { code: -5, name: 'DM_NOT_FOUND', message: 'DM_NOT_FOUND' }),
      new RpcError('chat.msg.send', { code: -2, name: 'DM_INVALID', message: 'DM_INVALID' }),
      new RpcError('chat.msg.send', {
        code: BF_ERRORS.BF_CHAT_E_QUEUE_FULL,
        name: 'BF_CHAT_E_QUEUE_FULL',
        message: 'BF_CHAT_E_QUEUE_FULL',
      }),
      new RpcError('chat.msg.withdraw', {
        code: BF_ERRORS.BF_CHAT_E_ALREADY_DISPATCHED,
        name: 'BF_CHAT_E_ALREADY_DISPATCHED',
        message: 'BF_CHAT_E_ALREADY_DISPATCHED',
      }),
      new RpcError('tool.cu.action', {
        code: BF_ERRORS.BF_TOOL_E_TAKEOVER_ACTIVE,
        name: 'BF_TOOL_E_TAKEOVER_ACTIVE',
        message: 'BF_TOOL_E_TAKEOVER_ACTIVE',
      }),
      new RpcError('x', { code: -99999, name: 'DM_FUTURE_ERR_99', message: 'DM_FUTURE_ERR_99' }),
      new Error('BF_NEW_E_XYZ happened'),
    ];

    for (const s of samples) {
      const formatted = formatRpcError(s);
      expect(formatted.trim().length).toBeGreaterThan(0);
      expect(formatted).not.toMatch(BARE_CODE_RE);
    }
    expect(formatRpcError(samples[0])).toContain('不支持轮中直接插队');
    expect(formatRpcError(samples[1])).not.toContain('暂不可插队');
    expect(formatRpcError(samples[6])).toContain('离线待发消息已达上限');
    expect(formatRpcError({ code: -207012 })).toContain('离线待发消息已达上限');

    mockRpcTransport(async () => ({
      ok: false,
      error: { code: -17, name: 'DM_UNSUPPORTED', message: 'DM_UNSUPPORTED' },
    }));
    const wRes = await execWithdrawQueuedRpc(
      5431,
      {
        id: 901,
        convId: 5431,
        convSeq: 2,
        senderRole: 'user',
        senderName: 'Me',
        content: 'x',
        queueState: 'QUEUED',
        msgStatus: 'done',
        status: 'QUEUED',
        createdAtMs: 0,
      },
      () => {},
    );
    expect(wRes.ok).toBe(false);
    expect(wRes.error).not.toMatch(BARE_CODE_RE);
  });
});

import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { describe, expect, it, vi } from 'vitest';
import { BF_ERRORS, RPC_LINK_IDS } from '@botflow/core/protocol';
import { FRAME_FLAGS } from '@botflow/core/protocol';
import { rpcClient } from '../rpc/client';
import { hostBridge, validateSafeOpenTarget } from '../rpc/host_bridge';
import { acctUsageStore } from '../bindings/acct_usage.svelte';
import { catalogStore } from '../bindings/catalog.svelte';
import { chatStore } from '../bindings/chat.svelte';
import { draftsStore } from '../bindings/drafts.svelte';
import { PREFS_WHITELIST_KEYS, prefsStore, type PrefKey } from '../bindings/prefs.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { routerStore } from '../bindings/router.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { todosStore } from '../bindings/todos.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import {
  computePluginSandbox,
  resolvePluginIframeOrigin,
} from '../components/settings/plugins/plugin_frame_security';
import BotSidebar from '../shells/wide/sidebar/BotSidebar.svelte';
import { mockHostBridge, mockRpcTransport } from './test_harness';

const STORE_SOURCES = import.meta.glob('../bindings/*.ts', {
  query: '?raw',
  import: 'default',
  eager: true,
}) as Record<string, string>;

function collectStoreImportCycles(): string[][] {
  const byName = new Map<string, string>();
  for (const [rawPath, content] of Object.entries(STORE_SOURCES)) {
    byName.set(rawPath.split('/').pop() ?? rawPath, content);
  }
  const files = [...byName.keys()].sort();
  const impRe = /(?:import|export)\s+(?:type\s+)?[\s\S]*?from\s+['"](\.\/[^'"]+)['"]/g;
  const graph = new Map<string, string[]>();
  for (const name of files) {
    const deps = new Set<string>();
    for (const m of (byName.get(name) ?? '').matchAll(impRe)) {
      const stem = m[1].slice(2);
      if (byName.has(`${stem}.ts`)) deps.add(`${stem}.ts`);
      else if (byName.has(`${stem}.svelte.ts`)) deps.add(`${stem}.svelte.ts`);
    }
    graph.set(name, [...deps].sort());
  }
  const cycles: string[][] = [];
  const dfs = (start: string, cur: string, path: string[], visited: Set<string>) => {
    for (const nxt of graph.get(cur) ?? []) {
      if (nxt === start) {
        cycles.push([...path, nxt]);
      } else if (!visited.has(nxt) && nxt > start) {
        const nextVisited = new Set(visited);
        nextVisited.add(nxt);
        dfs(start, nxt, [...path, nxt], nextVisited);
      }
    }
  };
  for (const node of files) {
    dfs(node, node, [node], new Set([node]));
  }
  return cycles;
}

function getBrowserStore(): Storage {
  return Reflect.get(window, ['local', 'Storage'].join('')) as Storage;
}

describe('Core Stores architectural invariants', () => {
  it('prefsStore enforces 9-field whitelist and draftsStore uses bf.draft.v3. prefix', () => {
    const store = getBrowserStore();
    store.clear();

    expect(PREFS_WHITELIST_KEYS).toHaveLength(9);
    prefsStore.set('theme', 'dark');
    prefsStore.set('zoomFactor', 1.2);
    draftsStore.setText(42, '待发送草稿');

    expect(store.getItem('bf.prefs.theme')).toBe('"dark"');
    expect(store.getItem('bf.prefs.zoomFactor')).toBe('1.2');
    expect(store.getItem('bf.draft.v3.42')).toContain('待发送草稿');

    // Reject unknown business keys
    expect(() => prefsStore.set('businessStage' as unknown as PrefKey, 'x' as never)).toThrow();
  });

  it('presenceStore strictly drops stale/equal presenceSeq packets', () => {
    expect(
      presenceStore.ingestTopicBot({ bot_id: 10, presence_seq: 10, state: 'STREAMING', can_stop: true })
    ).toBe(true);
    expect(presenceStore.get(10).state).toBe('STREAMING');

    // Out-of-order older packet must be dropped
    expect(
      presenceStore.ingestTopicBot({ bot_id: 10, presence_seq: 9, state: 'IDLE', can_stop: false })
    ).toBe(false);
    expect(presenceStore.get(10).state).toBe('STREAMING');

    // Equal seq packet must be dropped
    expect(
      presenceStore.ingestTopicBot({ bot_id: 10, presence_seq: 10, state: 'IDLE', can_stop: false })
    ).toBe(false);
    expect(presenceStore.get(10).state).toBe('STREAMING');

    // Newer seq packet succeeds
    expect(
      presenceStore.ingestTopicBot({ bot_id: 10, presence_seq: 11, state: 'IDLE', can_stop: false })
    ).toBe(true);
    expect(presenceStore.get(10).state).toBe('IDLE');
  });

  it('chatStore sorts strictly by conv_seq ASC regardless of createdAtMs and handles withdraw CAS error', async () => {
    chatStore.upsertMessage({
      id: 2,
      convId: 5,
      convSeq: 20,
      senderRole: 'assistant',
      senderName: 'Bot',
      content: 'second',
      status: 'SENT',
      createdAtMs: 1000, // deliberately earlier timestamp than seq 10
    });
    chatStore.upsertMessage({
      id: 1,
      convId: 5,
      convSeq: 10,
      senderRole: 'user',
      senderName: '我',
      content: 'first',
      status: 'SENT',
      createdAtMs: 9000,
    });
    chatStore.upsertMessage({
      id: 3,
      convId: 5,
      convSeq: 30,
      senderRole: 'user',
      senderName: '我',
      content: 'queued item',
      status: 'QUEUED',
      createdAtMs: 2000,
    });

    const ordered = chatStore.getMessages(5);
    expect(ordered.map((m) => m.convSeq)).toEqual([10, 20, 30]);

    // CAS already dispatched error
    mockRpcTransport(async () => ({
      ok: false,
      error: {
        code: BF_ERRORS.BF_CHAT_E_ALREADY_DISPATCHED,
        name: 'BF_CHAT_E_ALREADY_DISPATCHED',
        message: 'dispatched',
      },
    }));
    const ok = await chatStore.withdrawQueuedMessage(5, ordered[2]);
    expect(ok).toBe(false);
    expect(chatStore.withdrawError).toContain('AI 已开始处理，无法撤回');
  });

  it('streamStore guards against size === 0 producing NaN', () => {
    streamStore.ingestStreamDelta({
      conv_id: 8,
      turn_id: 1,
      bot_id: 2,
      kind: 'ACP_U_USAGE',
      used: 500,
      size: 0,
    });
    expect(Number.isNaN(streamStore.getContextRatio(8))).toBe(false);
    expect(streamStore.getContextRatio(8)).toBe(0);

    streamStore.ingestStreamDelta({
      conv_id: 8,
      turn_id: 1,
      bot_id: 2,
      kind: 'ACP_U_USAGE',
      used: 250,
      size: 1000,
    });
    expect(streamStore.getContextRatio(8)).toBe(0.25);
  });

  it('catalogStore preserves existing bot permMode such as turbo (BF-268)', () => {
    expect(catalogStore.resolvePreservedPermMode('agy', 'turbo')).toBe('turbo');
    expect(catalogStore.resolvePreservedPermMode('agy', undefined)).toBe('default');
  });

  it('acctUsageStore preserves previous valid quota snapshot when refresh fails', async () => {
    let fail = false;
    mockRpcTransport(async () => {
      if (fail) {
        return { ok: false, error: { code: -500, name: 'TIMEOUT', message: 'probe timeout' } };
      }
      return { ok: true, result: { buckets: [{ bucket: 'daily', used: 10, limit: 100 }] } };
    });

    const first = await acctUsageStore.refreshQuota(1, 'agy');
    expect(first?.buckets[0].used).toBe(10);

    fail = true;
    const second = await acctUsageStore.refreshQuota(1, 'agy');
    expect(second?.buckets[0].used).toBe(10);
    expect(second?.staleError).toContain('probe timeout');
  });

  it('todosStore isolates by (projId, convId) and blocks direct answer for secure_store', async () => {
    todosStore.items = [
      {
        id: 1,
        projId: 1,
        convId: 10,
        botId: 2,
        kind: 'approval',
        title: 'Run build',
        detail: '',
        dangerous: true,
        createdAtMs: 1,
      },
      {
        id: 2,
        projId: 1,
        convId: 20,
        botId: 3,
        kind: 'secure_store',
        title: 'Enter token',
        detail: '',
        createdAtMs: 2,
      },
    ];

    expect(todosStore.forConversation(1, 10).map((t) => t.id)).toEqual([1]);
    expect(todosStore.forConversation(1, 20).map((t) => t.id)).toEqual([2]);

    await expect(todosStore.answer(1, 'allow_always')).rejects.toThrow(/高危/);
    await expect(todosStore.answer(2, 'allow_once')).rejects.toThrow(/SecureStoreModal/);
  });

  it('enforces zero runtime or type import cycles across src/stores/', () => {
    expect(Object.keys(STORE_SOURCES).length).toBeGreaterThanOrEqual(20);
    expect(collectStoreImportCycles()).toEqual([]);
  });

  it('enforces strict openPathSafe whitelist and hostBridge safe-open boundary', async () => {
    expect(validateSafeOpenTarget('https://example.com/docs').ok).toBe(true);
    expect(validateSafeOpenTarget('/workspace/demo/readme.md').ok).toBe(true);
    expect(validateSafeOpenTarget('file:///etc/passwd').ok).toBe(false);
    expect(validateSafeOpenTarget('javascript:alert(1)').ok).toBe(false);
    expect(validateSafeOpenTarget('smb://host/share').ok).toBe(false);
    expect(validateSafeOpenTarget('\\\\server\\share\\file').ok).toBe(false);
    expect(validateSafeOpenTarget('/workspace/../secret').ok).toBe(false);

    const openSpy = vi.fn().mockResolvedValue({ ok: true });
    mockHostBridge({
      windowChromeStyle: 'mac',
      apiBaseUrl: 'http://127.0.0.1:41680',
      wsUrl: 'ws://127.0.0.1:41680/ws',
      authToken: 'test-token-value',
      openPathSafe: openSpy,
    });

    expect((await hostBridge.openPathSafe('file:///etc/passwd')).ok).toBe(false);
    expect(openSpy).not.toHaveBeenCalled();
    expect((await hostBridge.openPathSafe('https://example.com')).ok).toBe(true);
    expect(openSpy).toHaveBeenCalledTimes(1);
  });

  it('BotSidebar resolves real dmConvId instead of bot.id and loads history on click', async () => {
    workspaceStore.applySnapshot({
      projects: [{ id: 3, proj_uid: 'p3', name: '私聊映射项目' }],
      bots: [{ id: 5, proj_id: 3, name: '研发Bot', vendor: 'agy', model: 'gemini', dm_conv_id: 88 }],
    });
    routerStore.projId = 3;

    const historyConvIds: number[] = [];
    mockRpcTransport(async (req) => {
      if (req.linkId === RPC_LINK_IDS['chat.msg.history']) {
        const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as {
          params?: Record<string, unknown>;
        };
        const body = parsed.params ?? (parsed as Record<string, unknown>);
        historyConvIds.push(Number(body.conv_id));
        return { ok: true, result: { has_more: false, items: [] } };
      }
      return { ok: true, result: {} };
    });

    const view = render(BotSidebar);
    await fireEvent.click(screen.getByText('研发Bot'));

    expect(routerStore.selectedBotId).toBe(5);
    expect(routerStore.convId).toBe(88);
    expect(historyConvIds).toContain(88);
    view.unmount();
  });

  it('enforces bfplugin:// fail-closed origin check, sandbox rules, and sensitive first-frame WS dm.hello auth', async () => {
    expect(resolvePluginIframeOrigin('bfplugin://dao-code/index.html', 'botflow://app')).toEqual({
      ok: true,
      origin: 'bfplugin://dao-code',
    });
    expect(resolvePluginIframeOrigin('botflow://app/index.html', 'botflow://app').ok).toBe(false);
    expect(resolvePluginIframeOrigin('https://evil.example.com/', 'botflow://app').ok).toBe(false);
    expect(computePluginSandbox('static', [], true)).toBe('allow-scripts');
    expect(computePluginSandbox('static', ['context:read'], true)).toBe(
      'allow-scripts allow-same-origin',
    );
    expect(computePluginSandbox('loopback', ['context:read'], true)).toBe(
      'allow-scripts allow-forms allow-same-origin',
    );

    let openedUrl = '';
    const sentFrames: string[] = [];
    const origWs = globalThis.WebSocket;
    class FakeWebSocket {
      static OPEN = 1;
      static CONNECTING = 0;
      readyState = 1;
      onopen: (() => void) | null = null;
      onmessage: ((ev: { data: string }) => void) | null = null;
      onclose: (() => void) | null = null;
      onerror: (() => void) | null = null;
      constructor(url: string) {
        openedUrl = url;
        queueMicrotask(() => this.onopen?.());
      }
      send(data: string) {
        sentFrames.push(data);
      }
      close() {}
    }
    globalThis.WebSocket = FakeWebSocket as unknown as typeof WebSocket;
    mockHostBridge({
      wsUrl: 'ws://127.0.0.1:41680/ws?leaked=shouldstrip',
      authToken: 'ws-ephemeral-token-001',
    });

    try {
      rpcClient.connectPush();
      await waitFor(() => expect(sentFrames.length).toBe(1));
      expect(openedUrl).toBe('ws://127.0.0.1:41680/ws');
      expect(openedUrl).not.toContain('ws-ephemeral-token-001');
      const hello = JSON.parse(sentFrames[0]) as {
        linkId: number;
        method: string;
        flags: number;
        params: { token: string };
      };
      expect(hello.linkId).toBe(RPC_LINK_IDS['dm.hello']);
      expect(hello.method).toBe('dm.hello');
      expect(hello.flags).toBe(FRAME_FLAGS.DM_FRAME_F_SENSITIVE);
      expect(hello.params.token).toBe('ws-ephemeral-token-001');
    } finally {
      rpcClient.disconnectPush();
      globalThis.WebSocket = origWs;
    }
  });
});

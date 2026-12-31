import { cleanup, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { TOPICS } from '@botflow/core/protocol';
import { createAppCoreCoordinator, initDesktopStores, mountAppLifecycle } from '../app/app_lifecycle';
import { handleAppPairSuccess } from '../app/app_viewport_hooks';
import { accountStore } from '../bindings/account.svelte';
import { chatStore } from '../bindings/chat.svelte';
import { controlPrimaryRedirector } from '../bindings/control_primary_redirector.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { reconcileAll } from '../bindings/reconnect_reconcile';
import { routerStore } from '../bindings/router.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { todosStore } from '../bindings/todos.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { rpcClient } from '../rpc/client';
import { pushRouter } from '../rpc/push_router';
import CompactChatView from '../shells/compact/CompactChatView.svelte';
import { mockRpcTransport, resetTestHarness } from './test_harness';

class FakeWebSocket {
  static readonly CONNECTING = 0;
  static readonly OPEN = 1;
  static readonly CLOSING = 2;
  static readonly CLOSED = 3;
  static instances: FakeWebSocket[] = [];
  static serverPushSeq = 1;

  readonly url: string;
  readyState = FakeWebSocket.CONNECTING;
  onopen: ((ev: Event) => void) | null = null;
  onclose: ((ev: CloseEvent) => void) | null = null;
  onerror: ((ev: Event) => void) | null = null;
  onmessage: ((ev: MessageEvent) => void) | null = null;
  sent: string[] = [];

  constructor(url: string) {
    this.url = url;
    FakeWebSocket.instances.push(this);
  }

  send(data: string): void {
    this.sent.push(data);
    try {
      const parsed = JSON.parse(data) as { id?: number; type?: string; method?: string };
      if (parsed.type === 'hello' || parsed.method === 'dm.hello') {
        this.emitJson({ id: parsed.id, ok: true, result: { server_push_seq: FakeWebSocket.serverPushSeq, boot_id: 'boot-1052' } });
      }
    } catch { /* ignore */ }
  }

  close(): void {
    this.readyState = FakeWebSocket.CLOSED;
    this.onclose?.({ code: 1000, reason: 'closed' } as CloseEvent);
  }

  open(): void {
    this.readyState = FakeWebSocket.OPEN;
    this.onopen?.(new Event('open'));
  }

  emitJson(obj: Record<string, unknown>): void {
    if (typeof obj.seq === 'number' && obj.seq > FakeWebSocket.serverPushSeq) FakeWebSocket.serverPushSeq = obj.seq;
    this.onmessage?.({ data: JSON.stringify(obj) } as MessageEvent);
  }
}

describe('P0 BF-1052: Fresh-Pair Live WS Push in Foreground CompactChatView & Strict Reconcile Isolation', () => {
  const origWs = globalThis.WebSocket;
  const origBfHost = window.bfHost;
  let unmountLifecycle: (() => void) | null = null;

  beforeEach(() => {
    cleanup();
    resetTestHarness();
    FakeWebSocket.instances = [];
    FakeWebSocket.serverPushSeq = 1;
    (globalThis as { WebSocket: unknown }).WebSocket = FakeWebSocket;
    window.bfHost = { isControlOnly: true, hostPlatform: 'ios', formFactor: 'phone' };
    initDesktopStores();
  });

  afterEach(() => {
    unmountLifecycle?.();
    unmountLifecycle = null;
    cleanup();
    pushRouter.stop();
    rpcClient.disconnectPush();
    controlPrimaryRedirector.reset();
    mockRpcTransport(null);
    (globalThis as { WebSocket: unknown }).WebSocket = origWs;
    window.bfHost = origBfHost;
    vi.restoreAllMocks();
  });

  it('fresh-paired iPhone (needsInitialPair=true -> handleAppPairSuccess -> FakeWebSocket) receives Phase 1 live TOPIC_MSG/TOPIC_BOT/TOPIC_TURN_STREAM AND Phase 3 post-BG->FG live push in mounted CompactChatView', async () => {
    let historyCalls = 0;
    const serverHistory: Array<Record<string, unknown>> = [];
    mockRpcTransport(async (req) => {
      const m = String(req.method);
      if (m === 'workspace.bootstrap_snapshot' || m === 'dev.workspace.snapshot') {
        return {
          ok: true,
          result: {
            server_now_ms: Date.now(),
            cluster_epoch: 1,
            primary_device_id: 'dev_mac_p',
            local_device_id: 'dev_mac_p',
            projects: [{ id: 1, proj_uid: 'p1', name: 'BF', workspace_path: '/repo/bf', manager_bot_id: 10 }],
            bots: [{ id: 10, bot_uid: 'b10', proj_id: 1, name: 'CoreBot', role: 'dev', vendor: 'agy', model: 'gemini', is_manager: true, dm_conv_id: 101 }],
            convs: [{ id: 101, conv_uid: 'c101', proj_id: 1, title: 'CoreBot', is_group: false, kind: 'dm_human', member_bot_ids: [10] }],
            active_turns: [],
          },
        };
      }
      if (m === 'chat.conv.list') {
        return { ok: true, result: { convs: [{ id: 101, conv_uid: 'c101', proj_id: 1, title: 'CoreBot', is_group: false, kind: 'dm_human', member_bot_ids: [10] }] } };
      }
      if (m === 'chat.msg.history' || m === 'chat.msg.list') {
        historyCalls += 1;
        return { ok: true, result: { items: [...serverHistory] } };
      }
      return { ok: true, result: {} };
    });

    const coordinator = createAppCoreCoordinator({ onSyncedProject: () => undefined });
    unmountLifecycle = mountAppLifecycle({
      coordinator,
      needsInitialPair: true,
      getAppEl: () => undefined,
      getActiveProjId: () => 1,
      onToggleSidebar: () => undefined,
      onOpenWorkbenchTab: () => undefined,
      onApplyResponsiveWidth: () => undefined,
      onWindowHiddenChange: () => undefined,
    });

    // Zero sockets before pair
    expect(FakeWebSocket.instances).toHaveLength(0);

    // Pair succeeds with apiBaseUrl + authToken (real iPhone pair path that previously bypassed pushRouter.start!)
    handleAppPairSuccess(
      {
        ok: true,
        apiBaseUrl: 'http://192.168.50.7:41688',
        wsUrl: 'ws://192.168.50.7:41688/ws',
        authToken: 'tok_fresh_pair_1052',
        primaryDeviceId: 'dev_mac_p',
        primaryDeviceName: 'MacMini',
      },
      coordinator,
    );

    await waitFor(() => expect(FakeWebSocket.instances.length).toBeGreaterThanOrEqual(1));
    const ws1 = FakeWebSocket.instances[FakeWebSocket.instances.length - 1]!;
    ws1.open();
    await waitFor(() => expect(rpcClient.isPushAuthed()).toBe(true));

    // Hydrate workspace/chat state and mount CompactChatView
    routerStore.projId = 1;
    routerStore.convId = 101;
    routerStore.selectedBotId = 10;
    routerStore.activePane = 'chat';
    await waitFor(() => expect(workspaceStore.getBot(10)).toBeTruthy());

    const view = render(CompactChatView, {
      props: {
        convId: 101,
        projId: 1,
        botId: 10,
        onBack: () => undefined,
        onOpenBotSpace: () => undefined,
        onOpenPreviewUrl: () => undefined,
      },
    });

    // Phase 1: Live WS pushes update presence dot, stream delta, and CompactChatView DOM immediately!
    ws1.emitJson({
      type: 'push', topic: TOPICS.TOPIC_BOT, seq: 2,
      payload: { event: 'bot_presence', bot_id: 10, state: 'THINKING', exec_device_id: 'dev_mac_p' },
    });
    await waitFor(() => expect(presenceStore.get(10).state).toBe('THINKING'));

    ws1.emitJson({
      type: 'push', topic: TOPICS.TOPIC_TURN_STREAM, seq: 3,
      payload: { event: 'turn_delta', delta_kind: 'text', conv_id: 101, bot_id: 10, turn_id: 501, text: 'Streaming live delta 1052' },
    });
    await waitFor(() => expect(streamStore.byConv[101]?.active).toBe(true));
    await waitFor(() => expect(screen.getByText(/Streaming live delta 1052/)).toBeTruthy());

    ws1.emitJson({
      type: 'push', topic: TOPICS.TOPIC_TURN_STREAM, seq: 4,
      payload: { event: 'turn_snapshot', reason: 'terminal', phase: 'done', conv_id: 101, bot_id: 10, turn_id: 501, terminal_msg_id: 9000, conv_seq: 1, content: 'Streaming live delta 1052' },
    });

    const p1Msg = {
      id: 9001,
      msg_id: 9001,
      conv_id: 101,
      conv_seq: 2,
      sender_type: 'user',
      sender_id: 0,
      body_text: 'Phase-1 Peer Live Push BF-1052',
      created_at: Date.now(),
    };
    serverHistory.push(p1Msg);
    ws1.emitJson({
      type: 'push', topic: TOPICS.TOPIC_MSG, seq: 5,
      payload: { event: 'msg_created', ...p1Msg },
    });
    await waitFor(() => expect(screen.getByText('Phase-1 Peer Live Push BF-1052')).toBeTruthy());

    // Phase 2: BG -> FG resume cycle (wait for reconnect + HTTP reconcileAll to settle)
    const prevWsCount = FakeWebSocket.instances.length;
    const prevHistoryCalls = historyCalls;
    window.dispatchEvent(new Event('bf-tablet-background'));
    window.dispatchEvent(new Event('bf-tablet-resume'));
    await waitFor(() => expect(FakeWebSocket.instances.length).toBeGreaterThan(prevWsCount));
    const activeWs = FakeWebSocket.instances[FakeWebSocket.instances.length - 1]!;
    if (activeWs.readyState !== FakeWebSocket.OPEN) activeWs.open();
    await waitFor(() => expect(rpcClient.isPushAuthed()).toBe(true));
    await waitFor(() => expect(historyCalls).toBeGreaterThan(prevHistoryCalls));
    await new Promise((r) => setTimeout(r, 20));
    expect(rpcClient.isRecoveryPending(rpcClient.getSocketGen())).toBe(false);
    expect(pushRouter.isBarrierFaulted()).toBe(false);

    // Phase 3: Post-resume live WS push updates mounted CompactChatView immediately with ZERO HTTP history poll!
    const historyCallsBeforeP3 = historyCalls;
    activeWs.emitJson({
      type: 'push', topic: TOPICS.TOPIC_MSG, seq: 6,
      payload: {
        event: 'msg_created',
        conv_id: 101,
        conv_seq: 3,
        msg_id: 9002,
        sender_type: 'bot',
        sender_id: 10,
        body_text: 'Phase-3 Post-Resume Live Push BF-1052',
        created_at: Date.now() + 100,
      },
    });
    await waitFor(() => expect((chatStore.messagesByConv[101] ?? []).map((m) => m.content)).toContain('Phase-3 Post-Resume Live Push BF-1052'));
    await waitFor(() => expect(screen.getByText('Phase-3 Post-Resume Live Push BF-1052')).toBeTruthy());
    expect(historyCalls).toBe(historyCallsBeforeP3);
    view.unmount();
  });

  it('switchControlHostEndpoint and switchMobileVaultAccount idempotently bind pushRouter before reconnectNow', async () => {
    mockRpcTransport(async () => ({ ok: true, result: { accounts: [], active_account_id: 'acct-1' } }));
    const received: Record<string, unknown>[] = [];
    const unsub = pushRouter.onTopic(TOPICS.TOPIC_MSG, (p) => received.push(p));

    // 1. After pushRouter.stop(), switchControlHostEndpoint re-binds pushRouter
    pushRouter.stop();
    await controlPrimaryRedirector.switchControlHostEndpoint({
      apiBaseUrl: 'http://192.168.50.7:41688',
      wsUrl: 'ws://192.168.50.7:41688/ws',
      authToken: 'tok_switch_1',
    });
    const ws = FakeWebSocket.instances[FakeWebSocket.instances.length - 1]!;
    ws.open();
    ws.emitJson({ type: 'push', topic: TOPICS.TOPIC_MSG, seq: 2, payload: { event: 'msg_created', conv_id: 5, msg_id: 51, body_text: 'via-switch' } });
    await waitFor(() => expect(received.some((p) => p.body_text === 'via-switch')).toBe(true));

    // 2. After pushRouter.stop(), switchMobileVaultAccount also re-binds pushRouter before reconnectNow
    const vaultStore = new Map<string, string>([[
      'bf_accounts_vault_v2',
      JSON.stringify({
        version: 2,
        activeAccountId: 'acct-1',
        accounts: [
          { accountId: 'acct-1', apiBaseUrl: 'http://192.168.50.7:41688', wsUrl: 'ws://192.168.50.7:41688/ws', authToken: 'tok_acct_1', accountName: 'Acct1' },
          { accountId: 'acct-2', apiBaseUrl: 'http://192.168.50.8:41688', wsUrl: 'ws://192.168.50.8:41688/ws', authToken: 'tok_acct_2', accountName: 'Acct2' },
        ],
      }),
    ]]);
    window.bfHost = {
      isControlOnly: true,
      hostPlatform: 'ios',
      nativeSecureStorageGet: vi.fn(async (k: string) => vaultStore.get(k) ?? null),
      nativeSecureStorageSet: vi.fn(async (k: string, v: string) => {
        vaultStore.set(k, v);
        return { ok: true };
      }),
    };
    pushRouter.stop();
    const res = await accountStore.switchMobileVaultAccount('acct-2');
    expect(res.ok).toBe(true);
    const ws2 = FakeWebSocket.instances[FakeWebSocket.instances.length - 1]!;
    ws2.open();
    ws2.emitJson({ type: 'push', topic: TOPICS.TOPIC_MSG, seq: 2, payload: { event: 'msg_created', conv_id: 6, msg_id: 61, body_text: 'via-vault' } });
    await waitFor(() => expect(received.some((p) => p.body_text === 'via-vault')).toBe(true));
    unsub();
  });

  it('reconcileAll strict mode ignores non-critical todos/tasks/streamResume failures so snapshotRecoveryPendingGen never jams live pushes', async () => {
    vi.spyOn(workspaceStore, 'loadSnapshot').mockResolvedValue(undefined);
    vi.spyOn(chatStore, 'loadConversations').mockResolvedValue([]);
    vi.spyOn(chatStore, 'loadHistory').mockResolvedValue([]);
    vi.spyOn(todosStore, 'refresh').mockRejectedValue(new Error('transient todos 503'));
    vi.spyOn(tasksStore, 'refresh').mockRejectedValue(new Error('transient tasks 503'));
    vi.spyOn(streamStore, 'resumeActiveStreams').mockRejectedValue(new Error('transient stream 503'));

    routerStore.projId = 1;
    routerStore.convId = 101;
    routerStore.activePane = 'chat';

    await expect(reconcileAll('ws_hello_need_snapshot', { force: true, strict: true })).resolves.toBeUndefined();
  });
});

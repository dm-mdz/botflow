import { fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { rpcClient } from '../rpc/client';
import {
  getCoreEndpoints,
  resetRuntimeCoreCredentials,
  type CoreStatePayload,
} from '../rpc/host_bridge';
import { accountStore } from '../bindings/account.svelte';
import { chatStore } from '../bindings/chat.svelte';
import { connStore } from '../bindings/conn.svelte';
import { reconcileAll, startReconnectReconcile } from '../bindings/reconnect_reconcile';
import { routerStore } from '../bindings/router.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { todosStore } from '../bindings/todos.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import TitleBar from '../components/common/TitleBar.svelte';
import { mockRpcTransport } from './test_harness';

const BARE_CODE_RE = /\b(?:DM|BF)_[A-Z0-9_]+\b/;

describe('BF-545: UI token rotation reconnect, TitleBar self-rescue & reconcileAll single-flight', () => {
  const origBfHost = window.bfHost;

  afterEach(() => {
    window.bfHost = origBfHost;
    resetRuntimeCoreCredentials();
    mockRpcTransport(null);
    connStore.status = 'offline';
    connStore.coreState = 'running';
    connStore.reconnectCount = 0;
    connStore.bannerMessage = null;
    connStore.coreRestartError = null;
    vi.restoreAllMocks();
  });

  it('TC-W3-545-L1-03: updates host_bridge credentials, triggers reconnectNow & renders exact TitleBar copy and buttons', async () => {
    const coreStateHolder: { cb: ((ev: CoreStatePayload) => void) | null } = { cb: null };
    const coreRestartSpy = vi.fn(async () => ({ ok: true }));
    window.bfHost = {
      windowChromeStyle: 'mac',
      apiBaseUrl: 'http://127.0.0.1:41680',
      wsUrl: 'ws://127.0.0.1:41680/ws',
      authToken: 'old_tok',
      coreRestart: coreRestartSpy,
      onCoreState: (cb) => {
        coreStateHolder.cb = cb;
        return () => {
          coreStateHolder.cb = null;
        };
      },
    };

    const reconnectSpy = vi.spyOn(rpcClient, 'reconnectNow').mockImplementation((creds) => {
      if (creds) {
        // Trigger real credential override update via reconnectNow without opening real WS
        vi.restoreAllMocks();
      }
    });
    reconnectSpy.mockRestore();

    const origWs = globalThis.WebSocket;
    const wsInstances: Array<{ url: string; sent: string[]; close: ReturnType<typeof vi.fn>; readyState: number; onopen: (() => void) | null; onmessage: ((e: { data: string }) => void) | null; onclose: (() => void) | null; onerror: (() => void) | null }> = [];
    class FakeWs {
      static OPEN = 1;
      static CONNECTING = 0;
      readyState = 1;
      url: string;
      sent: string[] = [];
      onopen: (() => void) | null = null;
      onmessage: ((e: { data: string }) => void) | null = null;
      onclose: (() => void) | null = null;
      onerror: (() => void) | null = null;
      close = vi.fn(() => {
        this.readyState = 3;
      });
      send(d: string) {
        this.sent.push(d);
      }
      constructor(url: string) {
        this.url = url;
        wsInstances.push(this);
      }
    }
    (globalThis as unknown as { WebSocket: typeof WebSocket }).WebSocket =
      FakeWs as unknown as typeof WebSocket;

    const stopReconcile = startReconnectReconcile();
    try {
      connStore.status = 'offline';
      render(TitleBar, {});

      // 1) restarting state -> exact copy '核心服务自动重启中…'
      coreStateHolder.cb?.({
        state: 'restarting',
        apiBaseUrl: 'http://127.0.0.1:41680',
        wsUrl: 'ws://127.0.0.1:41680/ws',
        authToken: '',
      });
      await tick();
      const banner1 = screen.getByTestId('disconnect-banner');
      expect(banner1.textContent).toContain('核心服务自动重启中…');
      expect(banner1.textContent).not.toMatch(BARE_CODE_RE);

      // 2) tripped state -> exact copy '核心服务异常熔断' + restart button calls coreRestart()
      coreStateHolder.cb?.({
        state: 'tripped',
        apiBaseUrl: 'http://127.0.0.1:41680',
        wsUrl: 'ws://127.0.0.1:41680/ws',
        authToken: '',
      });
      await tick();
      expect(screen.getByTestId('disconnect-banner').textContent).toContain('核心服务异常熔断');
      const restartBtn = screen.getByTestId('titlebar-restart-core-btn');
      await fireEvent.click(restartBtn);
      expect(coreRestartSpy).toHaveBeenCalledTimes(1);

      const reconnectBtn = screen.getByTestId('titlebar-reconnect-btn');
      await fireEvent.click(reconnectBtn);
      expect(wsInstances.length).toBeGreaterThanOrEqual(1);

      // 3) running state with new token -> updates getCoreEndpoints() & reconnects WS with new token
      coreStateHolder.cb?.({
        state: 'running',
        apiBaseUrl: 'http://127.0.0.1:41689',
        wsUrl: 'ws://127.0.0.1:41689/ws',
        authToken: 'new_rotated_tok_64',
      });
      expect(getCoreEndpoints().authToken).toBe('new_rotated_tok_64');
      expect(getCoreEndpoints().apiBaseUrl).toBe('http://127.0.0.1:41689');
      const latestWs = wsInstances[wsInstances.length - 1]!;
      latestWs.onopen?.();
      const hello = JSON.parse(latestWs.sent[0]!) as { params?: { token?: string } };
      expect(hello.params?.token).toBe('new_rotated_tok_64');
    } finally {
      stopReconcile();
      rpcClient.disconnectPush();
      (globalThis as unknown as { WebSocket: typeof WebSocket }).WebSocket = origWs;
    }
  });

  it('TC-W3-545-L1-04: reconcileAll deduplicates concurrent calls and reconciles all 5 stores', async () => {
    mockRpcTransport(async () => ({ ok: true, result: { items: [] } }));
    routerStore.projId = 10;
    routerStore.convId = 20;
    routerStore.activePane = 'chat';

    const snapSpy = vi.spyOn(workspaceStore, 'loadSnapshot').mockResolvedValue();
    const histSpy = vi.spyOn(chatStore, 'loadHistory').mockResolvedValue([]);
    const streamSpy = vi.spyOn(streamStore, 'resumeActiveStreams').mockResolvedValue(0);
    const todoSpy = vi.spyOn(todosStore, 'refresh').mockResolvedValue();
    const taskSpy = vi.spyOn(tasksStore, 'refresh').mockResolvedValue();

    await Promise.all([
      reconcileAll('ws_reconnect', { force: true }),
      reconcileAll('ws_reconnect', { force: true }),
    ]);

    expect(snapSpy).toHaveBeenCalledTimes(1);
    expect(histSpy).toHaveBeenCalledWith(20, 100);
    expect(streamSpy).toHaveBeenCalledWith(20);
    expect(todoSpy).toHaveBeenCalledTimes(1);
    expect(taskSpy).toHaveBeenCalledWith(10);
  });

  it('R3 #3591: post-exit42 core restart clears desktop sync cache & forces post-auth setActiveAccount rebind; non-restart reconnect fires 0 extra account RPCs', async () => {
    const coreStateHolder: { cb: ((ev: CoreStatePayload) => void) | null } = { cb: null };
    const setActiveSpy = vi.fn(async (_id: string | null) => ({ ok: true }));
    (window as { bfHost?: unknown }).bfHost = {
      isControlOnly: false,
      apiBaseUrl: 'http://127.0.0.1:41680',
      wsUrl: 'ws://127.0.0.1:41680/ws',
      authToken: 'tok_initial',
      setActiveAccount: setActiveSpy,
      onCoreState: (cb: (ev: CoreStatePayload) => void) => {
        coreStateHolder.cb = cb;
        return () => { coreStateHolder.cb = null; };
      },
    };

    const origWs = globalThis.WebSocket;
    class FakeWs {
      static OPEN = 1;
      static CONNECTING = 0;
      static instances: FakeWs[] = [];
      readyState = 1;
      sent: string[] = [];
      onopen: (() => void) | null = null;
      onmessage: ((e: { data: string }) => void) | null = null;
      onclose: (() => void) | null = null;
      onerror: (() => void) | null = null;
      close = vi.fn(() => { this.readyState = 3; });
      send(d: string) { this.sent.push(d); }
      constructor(_url: string) { FakeWs.instances.push(this); }
      lastHelloId(): number {
        const frame = this.sent.map((s) => JSON.parse(s) as { id: number; method?: string }).find((f) => f.method === 'dm.hello');
        return frame?.id ?? 0;
      }
    }
    (globalThis as unknown as { WebSocket: typeof WebSocket }).WebSocket = FakeWs as unknown as typeof WebSocket;

    let clusterStatusCalls = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'dev.cluster.status') {
        clusterStatusCalls += 1;
        return { ok: true, result: { active_account_id: 'acct_beta', active_account_name: 'Beta' } };
      }
      if (req.method === 'chat.snapshot') return { ok: true, result: { projects: [], bots: [], presences: [] } };
      if (req.method === 'chat.stream.resume') return { ok: true, result: { active: false, active_streams: [] } };
      return { ok: true, result: { items: [], tasks: [], convs: [] } };
    });

    vi.spyOn(todosStore, 'refresh').mockResolvedValue();
    vi.spyOn(tasksStore, 'refresh').mockResolvedValue();
    vi.spyOn(streamStore, 'resumeActiveStreams').mockResolvedValue(0);

    // Seed desktop sync cache as already synced to acct_beta before exit-42 restart
    accountStore.invalidateDesktopActiveAccountSync();
    accountStore.applyClusterAccount({ active_account_id: 'acct_beta', active_account_name: 'Beta' });
    await Promise.resolve();
    await Promise.resolve();
    expect(setActiveSpy).toHaveBeenCalledTimes(1);

    const stopReconcile = startReconnectReconcile();
    try {
      // 1) Non-restart WS connect + reconnect -> 0 dev.cluster.status calls & 0 extra setActiveAccount calls!
      rpcClient.connectPush();
      const s1 = FakeWs.instances[0]!;
      s1.onopen?.();
      s1.onmessage?.({
        data: JSON.stringify({ id: s1.lastHelloId(), ok: true, result: { boot_id: 'boot-1', server_push_seq: 1, need_snapshot: false, replayed: 0 } }),
      });
      for (let i = 0; i < 10; i++) await Promise.resolve();
      rpcClient.reconnectNow();
      const s2 = FakeWs.instances[1]!;
      s2.onopen?.();
      s2.onmessage?.({
        data: JSON.stringify({ id: s2.lastHelloId(), ok: true, result: { boot_id: 'boot-1', server_push_seq: 1, need_snapshot: false, replayed: 0 } }),
      });
      for (let i = 0; i < 10; i++) await Promise.resolve();
      expect(clusterStatusCalls).toBe(0);
      expect(setActiveSpy).toHaveBeenCalledTimes(1);

      // 2) Post-exit42 core restart (restarting -> running + rotated token) + changed boot_id (need_snapshot: true)
      coreStateHolder.cb?.({
        state: 'restarting',
        apiBaseUrl: 'http://127.0.0.1:41680',
        wsUrl: 'ws://127.0.0.1:41680/ws',
        authToken: '',
      });
      coreStateHolder.cb?.({
        state: 'running',
        apiBaseUrl: 'http://127.0.0.1:41690',
        wsUrl: 'ws://127.0.0.1:41690/ws',
        authToken: 'tok_after_exit42',
      });
      const s3 = FakeWs.instances[FakeWs.instances.length - 1]!;
      s3.onopen?.();
      s3.onmessage?.({
        data: JSON.stringify({ id: s3.lastHelloId(), ok: true, result: { boot_id: 'boot-2', server_push_seq: 1, need_snapshot: true, replayed: 0 } }),
      });
      for (let i = 0; i < 20; i++) await Promise.resolve();
      expect(clusterStatusCalls).toBe(1);
      expect(setActiveSpy).toHaveBeenCalledTimes(2);
      expect(setActiveSpy).toHaveBeenLastCalledWith('acct_beta');

      // 3) Subsequent non-restart reconnect still fires 0 extra dev.cluster.status or setActiveAccount calls!
      rpcClient.reconnectNow();
      const s4 = FakeWs.instances[FakeWs.instances.length - 1]!;
      s4.onopen?.();
      s4.onmessage?.({
        data: JSON.stringify({ id: s4.lastHelloId(), ok: true, result: { boot_id: 'boot-2', server_push_seq: 1, need_snapshot: false, replayed: 0 } }),
      });
      for (let i = 0; i < 10; i++) await Promise.resolve();
      expect(clusterStatusCalls).toBe(1);
      expect(setActiveSpy).toHaveBeenCalledTimes(2);

      // 4) Core restart with need_snapshot: false also forces post-auth refresh -> setActiveAccount rebind!
      coreStateHolder.cb?.({
        state: 'running',
        apiBaseUrl: 'http://127.0.0.1:41691',
        wsUrl: 'ws://127.0.0.1:41691/ws',
        authToken: 'tok_after_exit42_2',
      });
      const s5 = FakeWs.instances[FakeWs.instances.length - 1]!;
      s5.onopen?.();
      s5.onmessage?.({
        data: JSON.stringify({ id: s5.lastHelloId(), ok: true, result: { boot_id: 'boot-3', server_push_seq: 1, need_snapshot: false, replayed: 0 } }),
      });
      for (let i = 0; i < 20; i++) await Promise.resolve();
      expect(clusterStatusCalls).toBe(2);
      expect(setActiveSpy).toHaveBeenCalledTimes(3);
      expect(setActiveSpy).toHaveBeenLastCalledWith('acct_beta');
    } finally {
      stopReconcile();
      rpcClient.disconnectPush();
      (globalThis as unknown as { WebSocket: typeof WebSocket }).WebSocket = origWs;
    }
  });
});

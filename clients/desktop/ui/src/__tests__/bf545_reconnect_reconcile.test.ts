import { fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { rpcClient } from '../rpc/client';
import {
  getCoreEndpoints,
  resetRuntimeCoreCredentials,
  type CoreStatePayload,
} from '../rpc/host_bridge';
import { chatStore } from '../stores/chat.svelte';
import { connStore } from '../stores/conn.svelte';
import { reconcileAll, startReconnectReconcile } from '../stores/reconnect_reconcile';
import { routerStore } from '../stores/router.svelte';
import { streamStore } from '../stores/stream.svelte';
import { tasksStore } from '../stores/tasks.svelte';
import { todosStore } from '../stores/todos.svelte';
import { workspaceStore } from '../stores/workspace.svelte';
import TitleBar from '../view/common/TitleBar.svelte';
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
});

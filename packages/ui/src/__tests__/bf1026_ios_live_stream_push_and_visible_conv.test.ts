import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { TOPICS } from '@botflow/core/protocol';
import { attachVisibilityLifecycle, createAppCoreCoordinator } from '../app/app_reconnect_hooks';
import { chatStore } from '../bindings/chat.svelte';
import { clusterStore } from '../bindings/cluster.svelte';
import { connStore } from '../bindings/conn.svelte';
import { controlPrimaryRedirector } from '../bindings/control_primary_redirector.svelte';
import { presenceStore } from '../bindings/presence.svelte';
import { startReconnectReconcile } from '../bindings/reconnect_reconcile';
import { routerStore } from '../bindings/router.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { rpcClient } from '../rpc/client';
import { pushRouter } from '../rpc/push_router';
import CompactChatView from '../shells/compact/CompactChatView.svelte';
import { mockHostBridge, resetTestHarness } from './test_harness';

function setDocHidden(hidden: boolean): () => void {
  const prev = Object.getOwnPropertyDescriptor(document, 'hidden');
  Object.defineProperty(document, 'hidden', { configurable: true, get: () => hidden });
  return () => {
    if (prev) Object.defineProperty(document, 'hidden', prev);
    else delete (document as unknown as Record<string, unknown>).hidden;
  };
}

class FakeWebSocket {
  static readonly CONNECTING = 0;
  static readonly OPEN = 1;
  static readonly CLOSING = 2;
  static readonly CLOSED = 3;
  static instances: FakeWebSocket[] = [];
  readyState = FakeWebSocket.CONNECTING;
  sent: string[] = [];
  onopen: ((ev?: Event) => void) | null = null;
  onmessage: ((ev: { data: string }) => void) | null = null;
  onclose: ((ev: { code?: number }) => void) | null = null;
  onerror: ((ev?: Event) => void) | null = null;
  closeCount = 0;

  constructor(public readonly url: string) {
    FakeWebSocket.instances.push(this);
  }
  send(data: string): void {
    this.sent.push(data);
  }
  close(): void {
    this.closeCount += 1;
    this.readyState = FakeWebSocket.CLOSED;
  }
  simulateOpenAndHelloAck(): void {
    this.readyState = FakeWebSocket.OPEN;
    this.onopen?.(new Event('open'));
    const hello = JSON.parse(this.sent[0] ?? '{}') as { id?: number };
    this.onmessage?.({
      data: JSON.stringify({ id: hello.id, ok: true, result: { boot_id: 'boot-ios-1', server_push_seq: 10 } }),
    });
  }
}

function seedChatWorkspace(): void {
  workspaceStore.projects = [{ id: 1, name: 'BotFlow', workspacePath: '/workspace/demo' } as never];
  workspaceStore.bots = [
    {
      id: 101,
      projId: 1,
      name: 'DirectorBot',
      role: 'director',
      vendor: 'agy',
      model: 'gemini-3-pro',
      dmConvId: 701,
    } as never,
    {
      id: 102,
      projId: 1,
      name: 'WorkerBot',
      role: 'worker',
      vendor: 'codex',
      model: 'gpt-5',
      dmConvId: 702,
    } as never,
  ];
  chatStore.conversations = [
    { id: 701, projId: 1, title: 'DirectorBot', kind: 'dm_human', isGroup: false, memberBotIds: [101] } as never,
    { id: 702, projId: 1, title: 'Director<->Worker', kind: 'dm_bot', isGroup: false, memberBotIds: [101, 102] } as never,
  ];
  chatStore.messagesByConv = { 701: [], 702: [] };
  clusterStore.nodes = [];
}

describe('P0 BF-1026: iOS live stream push, CompactChatView visibleConvIds & bf-tablet-resume race', () => {
  let restoreDoc: () => void = () => {};
  const origWs = globalThis.WebSocket;

  beforeEach(() => {
    resetTestHarness();
    FakeWebSocket.instances = [];
    restoreDoc = setDocHidden(false);
    seedChatWorkspace();
    routerStore.activePane = 'chat';
    routerStore.projId = 1;
    routerStore.convId = 701;
    routerStore.selectedBotId = 101;
  });

  afterEach(() => {
    cleanup();
    restoreDoc();
    rpcClient.disconnectPush();
    globalThis.WebSocket = origWs;
    vi.restoreAllMocks();
  });

  it('(a) CompactChatView syncs visibleConvIds in dialog & bot perspective, resumes active streams, nudges unhealthy push WS, and streams live deltas without exit/re-enter', async () => {
    vi.spyOn(chatStore, 'loadHistory').mockResolvedValue([]);
    const resumeSpy = vi.spyOn(streamStore, 'resumeActiveStreams').mockResolvedValue(0);
    const selfHealSpy = vi.spyOn(streamStore, 'requestVisibleBusySelfHealResume').mockImplementation(() => true);
    const nudgeSpy = vi.spyOn(rpcClient, 'nudgeOnForeground').mockImplementation(() => undefined);
    vi.spyOn(rpcClient, 'isPushAuthed').mockReturnValue(false);
    connStore.status = 'connected';
    chatStore.init();
    streamStore.init();
    pushRouter.start();

    const view = render(CompactChatView, {
      convId: 701,
      projId: 1,
      botId: 101,
      onBack: vi.fn(),
      onOpenBotSpace: vi.fn(),
      onOpenPreviewUrl: vi.fn(),
    });
    await tick();

    // Dialog perspective: tracks conv 701, resumes stream 701, nudges unauthed WS
    expect(streamStore.isVisibleConv(701)).toBe(true);
    expect(streamStore.visibleConvIds.has(701)).toBe(true);
    expect(resumeSpy).toHaveBeenCalledWith(701);
    expect(nudgeSpy).toHaveBeenCalledWith({ forceProbe: true });

    // Busy self-heal parity with iPad ChatPane: when bot becomes busy while !streamState?.active, immediately triggers requestVisibleBusySelfHealResume(701)
    presenceStore.byBot = {
      ...presenceStore.byBot,
      101: { botId: 101, state: 'THINKING', convId: 701, updatedAt: Date.now() } as never,
    };
    await tick();
    expect(selfHealSpy).toHaveBeenCalledWith(701);

    // Remote-originated live streaming delta on conv 701 renders live immediately (not backgroundDeferred)
    rpcClient.dispatchPush({
      topic: TOPICS.TOPIC_TURN_STREAM,
      payload: {
        conv_id: 701,
        turn_id: 55,
        bot_id: 101,
        event: 'turn_delta',
        delta_kind: 'text',
        text: 'Live iOS streaming reply token',
        seq: 1,
      },
    });
    await tick();
    expect(streamStore.get(701)?.active).toBe(true);
    expect(streamStore.get(701)?.backgroundDeferred).toBeFalsy();
    expect(streamStore.get(701)?.lightweightOnly).toBeFalsy();
    expect(screen.getByTestId('phone-chat-messages').textContent).toContain('Live iOS streaming reply token');

    // Switch to Bot perspective: BOTH conv 701 and bot sibling conv 702 become visibleConvIds
    await fireEvent.click(screen.getByTestId('chat-conv-switcher-btn'));
    await tick();
    await fireEvent.click(screen.getByTestId('phone-perspective-opt-bot'));
    await tick();
    expect(streamStore.isVisibleConv(701)).toBe(true);
    expect(streamStore.isVisibleConv(702)).toBe(true);
    expect(resumeSpy).toHaveBeenCalledWith(702);

    // Unmount clears visibleConvOverride cleanly
    view.unmount();
    expect(streamStore.visibleConvIds.size).toBe(0);
  });

  it('(b) iOS bf-tablet-resume followed by stray focus/pageshow(persisted=false)/blur while document.hidden===true NEVER kills WS or sets streamStore.documentHidden=true', () => {
    globalThis.WebSocket = FakeWebSocket as unknown as typeof WebSocket;
    mockHostBridge({ isControlOnly: true, hostPlatform: 'ios', windowChromeStyle: 'mac' });
    const coordinator = createAppCoreCoordinator({ onSyncedProject: () => undefined });
    const onResumed = vi.fn();
    vi.spyOn(controlPrimaryRedirector, 'onForegroundResume').mockImplementation(() => undefined);

    const unmount = attachVisibilityLifecycle({
      coordinator,
      onWindowHiddenChange: () => undefined,
      onDocHiddenChange: () => undefined,
      onResumedFromHidden: onResumed,
    });

    try {
      // Connect WS & authenticate before backgrounding
      rpcClient.connectPush();
      expect(FakeWebSocket.instances).toHaveLength(1);
      FakeWebSocket.instances[0]!.simulateOpenAndHelloAck();
      expect(rpcClient.isPushAuthed()).toBe(true);

      // 1) App enters iOS background -> document.hidden becomes true & bf-tablet-background suspends WS
      restoreDoc();
      restoreDoc = setDocHidden(true);
      window.dispatchEvent(new Event('bf-tablet-background'));
      expect(streamStore.isDocumentHidden).toBe(true);
      expect(FakeWebSocket.instances[0]!.closeCount).toBe(1);

      // 2) iOS willEnterForeground fires bf-tablet-resume BEFORE WKWebView flips document.hidden to false
      window.dispatchEvent(new Event('bf-tablet-resume'));
      expect(streamStore.isDocumentHidden).toBe(false);
      expect(onResumed).toHaveBeenCalledTimes(1);
      expect(FakeWebSocket.instances).toHaveLength(2);
      const resumedWs = FakeWebSocket.instances[1]!;
      resumedWs.simulateOpenAndHelloAck();
      expect(rpcClient.isPushAuthed()).toBe(true);

      // 3) Stray focus + pageshow(persisted=false) + blur while document.hidden is STILL transiently true!
      window.dispatchEvent(new Event('focus'));
      const psFalse = new Event('pageshow') as PageTransitionEvent;
      Object.defineProperty(psFalse, 'persisted', { value: false });
      window.dispatchEvent(psFalse);
      window.dispatchEvent(new Event('blur'));

      // CRITICAL BF-1026 ASSERTIONS: WS MUST stay alive & authed, streamStore MUST stay visible!
      expect(resumedWs.closeCount).toBe(0);
      expect(rpcClient.isPushAuthed()).toBe(true);
      expect(streamStore.isDocumentHidden).toBe(false);
      expect(document.documentElement.classList.contains('bf-doc-hidden')).toBe(false);
      expect(onResumed).toHaveBeenCalledTimes(1);

      // 4) WKWebView finally flips document.hidden to false -> stays visible without double resume
      restoreDoc();
      restoreDoc = setDocHidden(false);
      document.dispatchEvent(new Event('visibilitychange'));
      expect(streamStore.isDocumentHidden).toBe(false);
      expect(resumedWs.closeCount).toBe(0);
      expect(onResumed).toHaveBeenCalledTimes(1);

      // 5) Genuine later visible->hidden transition still suspends cleanly
      restoreDoc();
      restoreDoc = setDocHidden(true);
      document.dispatchEvent(new Event('visibilitychange'));
      expect(streamStore.isDocumentHidden).toBe(true);
      expect(resumedWs.closeCount).toBe(1);
    } finally {
      unmount();
      coordinator.dispose();
    }
  });

  it('(c) iOS foreground resume & WS open while document.hidden transiently true reconciles active convId history + active streams and probes open WS', async () => {
    globalThis.WebSocket = FakeWebSocket as unknown as typeof WebSocket;
    mockHostBridge({ isControlOnly: true, hostPlatform: 'ios', windowChromeStyle: 'mac' });
    vi.spyOn(workspaceStore, 'loadSnapshot').mockResolvedValue();
    const historySpy = vi.spyOn(chatStore, 'loadHistory').mockResolvedValue([]);
    const resumeSpy = vi.spyOn(streamStore, 'resumeActiveStreams').mockResolvedValue(0);
    const nudgeSpy = vi.spyOn(rpcClient, 'nudgeOnForeground');

    const stopReconcile = startReconnectReconcile();
    try {
      // Connect WS as live foreground app, then suspend on iOS background
      rpcClient.connectPush();
      expect(FakeWebSocket.instances).toHaveLength(1);
      FakeWebSocket.instances[0]!.simulateOpenAndHelloAck();

      restoreDoc();
      restoreDoc = setDocHidden(true);
      rpcClient.setDocumentHidden(true);
      window.dispatchEvent(new Event('bf-tablet-background'));
      historySpy.mockClear();
      resumeSpy.mockClear();
      nudgeSpy.mockClear();

      // Foreground bf-tablet-resume while document.hidden is STILL true -> nudges WS & reconciles active conv 701
      window.dispatchEvent(new Event('bf-tablet-resume'));
      await waitFor(() => {
        expect(nudgeSpy).toHaveBeenCalledWith({ forceProbe: true });
        expect(historySpy).toHaveBeenCalledWith(701, 100);
        expect(resumeSpy).toHaveBeenCalledWith(701, { bypassCooldown: true });
      });

      // Wait for first reconcileAll microtask tail to settle, then WS finishes dm.hello auth while document.hidden is STILL transiently true -> pendingPostAuthReconcile MUST run (not dropped!)
      await new Promise((r) => setTimeout(r, 0));
      expect(FakeWebSocket.instances.length).toBeGreaterThanOrEqual(2);
      const ws = FakeWebSocket.instances[FakeWebSocket.instances.length - 1]!;
      historySpy.mockClear();
      resumeSpy.mockClear();
      ws.simulateOpenAndHelloAck();
      await waitFor(() => {
        expect(historySpy).toHaveBeenCalledWith(701, 100);
        expect(resumeSpy).toHaveBeenCalledWith(701, { bypassCooldown: true });
      });

      // When setDocumentHidden(false) runs on control-only host with already-OPEN WS, it probes with dm.ping
      const sentBefore = ws.sent.length;
      rpcClient.setDocumentHidden(false);
      expect(ws.sent.length).toBeGreaterThan(sentBefore);
      expect(ws.sent[ws.sent.length - 1]).toContain('dm.ping');
    } finally {
      stopReconcile();
    }
  });
});

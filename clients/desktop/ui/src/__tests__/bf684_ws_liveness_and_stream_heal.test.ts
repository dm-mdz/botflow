import { cleanup, render } from '@testing-library/svelte';
import { flushSync, tick } from 'svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { createAppCoreCoordinator, mountAppLifecycle } from '../app-lifecycle';
import { clientDiagRing } from '../lib/client-diag-ring';
import { rpcClient } from '../rpc/client';
import { WS_FOREGROUND_PROBE_TIMEOUT_MS, WS_KEEPALIVE_IDLE_MS, WS_PING_PROBE_TIMEOUT_MS } from '../rpc/ws_keepalive';
import { chatStore } from '../stores/chat.svelte';
import { presenceStore } from '../stores/presence.svelte';
import { startReconnectReconcile } from '../stores/reconnect_reconcile';
import { routerStore } from '../stores/router.svelte';
import { streamStore } from '../stores/stream.svelte';
import { POST_SEND_PROBE_MS } from '../stores/stream.svelte';
import { workspaceStore } from '../stores/workspace.svelte';
import { normalizeBot, normalizeProject } from '../stores/workspace_normalizers';
import ChatPane from '../view/chat/ChatPane.svelte';
import { scheduleBoundedSelfHealResume } from '../view/chat/chat-pane-controller';
import { mockRpcTransport } from './test_harness';

class FakeWebSocket {
  static OPEN = 1;
  static CONNECTING = 0;
  static CLOSING = 2;
  static CLOSED = 3;
  static instances: FakeWebSocket[] = [];

  readyState = FakeWebSocket.OPEN;
  sent: string[] = [];
  closed = false;
  onopen: (() => void) | null = null;
  onmessage: ((ev: { data: string }) => void) | null = null;
  onclose: ((ev: { code?: number; reason?: string }) => void) | null = null;
  onerror: (() => void) | null = null;

  constructor(_url: string) {
    FakeWebSocket.instances.push(this);
  }

  send(data: string): void {
    this.sent.push(data);
  }

  close(): void {
    this.closed = true;
    this.readyState = FakeWebSocket.CLOSED;
  }

  parsedSent(): Array<{ id: number; method: string; linkId?: number }> {
    return this.sent.map((raw) => JSON.parse(raw) as { id: number; method: string; linkId?: number });
  }
}

function authSocket(sock: FakeWebSocket): void {
  sock.onopen?.();
  const hello = sock.parsedSent().find((f) => f.method === 'dm.hello');
  expect(hello).toBeDefined();
  sock.onmessage?.({ data: JSON.stringify({ id: hello!.id, ok: true }) });
}

function setDocHidden(hidden: boolean): () => void {
  const prevDesc = Object.getOwnPropertyDescriptor(Document.prototype, 'hidden');
  Object.defineProperty(document, 'hidden', { configurable: true, get: () => hidden });
  return () => {
    if (prevDesc) Object.defineProperty(Document.prototype, 'hidden', prevDesc);
    else delete (document as unknown as Record<string, unknown>).hidden;
  };
}

describe('BF-684 Track A: WS liveness keepalive, bounded self-heal & 5s post-send probe', () => {
  const origWs = globalThis.WebSocket;
  const origHost = window.bfHost;

  afterEach(() => {
    cleanup();
    rpcClient.disconnectPush();
    streamStore.resetForHostSwitch();
    vi.useRealTimers();
    vi.restoreAllMocks();
    mockRpcTransport(null);
    clientDiagRing.reset();
    FakeWebSocket.instances = [];
    (globalThis as unknown as { WebSocket: typeof WebSocket }).WebSocket = origWs;
    window.bfHost = origHost;
  });

  it('DT-684-1 (FE-1): desktop visibility resume probes dm.ping -> 2.5s timeout reconnects + reconciles; pre-auth blocks ping; 25s idle ping + 3s timeout coalesces WS_PING_TIMEOUT; hidden pauses & bf-tablet-resume restores', async () => {
    vi.useFakeTimers();
    FakeWebSocket.instances = [];
    (globalThis as unknown as { WebSocket: typeof WebSocket }).WebSocket = FakeWebSocket as unknown as typeof WebSocket;
    window.bfHost = { isControlOnly: false, hostPlatform: 'desktop', windowChromeStyle: 'mac' };
    workspaceStore.projects = [normalizeProject({ id: 1, name: 'BF', work_dir: '/repo', manager_bot_id: 101 })];
    routerStore.projId = 1;
    routerStore.convId = 68401;

    const rpcCalls: string[] = [];
    mockRpcTransport(async (req) => {
      rpcCalls.push(req.method);
      if (req.method === 'chat.snapshot') return { ok: true, result: { projects: [], bots: [], presences: [] } };
      if (req.method === 'chat.stream.resume') return { ok: true, result: { active: false, active_streams: [] } };
      return { ok: true, result: { items: [], tasks: [] } };
    });

    // 1. Pre-auth guard: before dm.hello ok:true (and on ok:false rejection), NEVER send dm.ping
    rpcClient.connectPush();
    const sPre = FakeWebSocket.instances[0]!;
    sPre.onopen?.();
    rpcClient.nudgeOnForeground({ forceProbe: true });
    expect(sPre.parsedSent().filter((f) => f.method === 'dm.ping')).toHaveLength(0);
    const hPre = sPre.parsedSent().find((f) => f.method === 'dm.hello')!;
    sPre.onmessage?.({ data: JSON.stringify({ id: hPre.id, ok: false }) });
    expect(sPre.closed).toBe(true);
    vi.advanceTimersByTime(WS_KEEPALIVE_IDLE_MS + WS_PING_PROBE_TIMEOUT_MS + 1000);
    expect(sPre.parsedSent().filter((f) => f.method === 'dm.ping')).toHaveLength(0);

    // 2. Authed desktop WS: visibilitychange hidden->visible triggers forceProbe:true, 2.5s timeout reconnects & reconciles
    rpcClient.reconnectNow();
    const s1 = FakeWebSocket.instances[FakeWebSocket.instances.length - 1]!;
    authSocket(s1);
    const stopReconcile = startReconnectReconcile();
    const restoreHidden1 = setDocHidden(true);
    document.dispatchEvent(new Event('visibilitychange'));
    restoreHidden1();
    const restoreVisible1 = setDocHidden(false);
    document.dispatchEvent(new Event('visibilitychange'));
    restoreVisible1();

    const pingsOnResume = s1.parsedSent().filter((f) => f.method === 'dm.ping');
    expect(pingsOnResume).toHaveLength(1);
    await vi.advanceTimersByTimeAsync(0);
    rpcCalls.length = 0;

    // 2.5s without reply -> reconnectNow() opens s2
    vi.advanceTimersByTime(WS_FOREGROUND_PROBE_TIMEOUT_MS + 50);
    expect(s1.closed).toBe(true);
    const s2 = FakeWebSocket.instances[FakeWebSocket.instances.length - 1]!;
    expect(s2).not.toBe(s1);
    authSocket(s2);
    await vi.advanceTimersByTimeAsync(0);
    expect(rpcCalls).toContain('chat.snapshot');
    expect(rpcCalls).toContain('chat.stream.resume');

    // 3. Second WS_PING_TIMEOUT within 10s coalesces (suppressed >= 1) via idle 25s + 3s probe, while frame arrival cancels probe
    // First confirm frame arrival cancels in-flight ping and resets 25s timer
    vi.advanceTimersByTime(WS_KEEPALIVE_IDLE_MS + 50);
    const s2Pings = s2.parsedSent().filter((f) => f.method === 'dm.ping');
    expect(s2Pings).toHaveLength(1);
    s2.onmessage?.({ data: JSON.stringify({ id: s2Pings[0]!.id, ok: true }) });
    vi.advanceTimersByTime(WS_PING_PROBE_TIMEOUT_MS + 500);
    expect(s2.closed).toBe(false);

    // Now let idle 25s + 3s timeout expire without reply -> WS_PING_TIMEOUT #2 (within 10s of #1? Reset ring to test deterministic <10s pair)
    clientDiagRing.reset();
    vi.advanceTimersByTime(WS_KEEPALIVE_IDLE_MS + WS_PING_PROBE_TIMEOUT_MS);
    expect(s2.closed).toBe(true);
    const s3 = FakeWebSocket.instances[FakeWebSocket.instances.length - 1]!;
    authSocket(s3);
    // Trigger another ping timeout 3s later (well within 10_000ms coalesce window)
    rpcClient.nudgeOnForeground({ forceProbe: true });
    vi.advanceTimersByTime(WS_FOREGROUND_PROBE_TIMEOUT_MS + 50);
    expect(s3.closed).toBe(true);
    expect(clientDiagRing.getStats().suppressed).toBeGreaterThanOrEqual(1);
    const timeoutEntries = clientDiagRing.snapshot(true).filter((e) => e.ev === 'WS_PING_TIMEOUT');
    expect(timeoutEntries.length).toBeGreaterThanOrEqual(2);
    expect(timeoutEntries.some((e) => Number(e.fields.suppressed ?? 0) >= 1)).toBe(true);

    // 4. Background hidden=true pauses periodic ping (0% CPU); bf-tablet-resume restores visibility & re-arms keepalive
    const s4 = FakeWebSocket.instances[FakeWebSocket.instances.length - 1]!;
    authSocket(s4);
    const coordinator = createAppCoreCoordinator({ onSyncedProject: () => {} });
    const restoreHidden2 = setDocHidden(true);
    const stopLifecycle = mountAppLifecycle({
      coordinator,
      needsInitialPair: true,
      getAppEl: () => undefined,
      getActiveProjId: () => 1,
      onToggleSidebar: () => {},
      onOpenWorkbenchTab: () => {},
      onApplyResponsiveWidth: () => {},
      onWindowHiddenChange: () => {},
    });
    vi.advanceTimersByTime(WS_KEEPALIVE_IDLE_MS * 4);
    expect(s4.parsedSent().filter((f) => f.method === 'dm.ping')).toHaveLength(0);

    // bf-tablet-resume forces visible=true -> syncWindowVisibility(true) re-enables keepalive + reconcile probes
    window.dispatchEvent(new CustomEvent('bf-tablet-resume', { detail: { tsMs: Date.now() } }));
    const s4PingsAfterResume = s4.parsedSent().filter((f) => f.method === 'dm.ping');
    expect(s4PingsAfterResume).toHaveLength(1);
    // Reply to foreground ping -> confirms idle 25s timer is re-armed after bf-tablet-resume
    s4.onmessage?.({ data: JSON.stringify({ id: s4PingsAfterResume[0]!.id, ok: true }) });
    vi.advanceTimersByTime(WS_KEEPALIVE_IDLE_MS + 50);
    expect(s4.parsedSent().filter((f) => f.method === 'dm.ping')).toHaveLength(2);

    restoreHidden2();
    stopLifecycle();
    stopReconcile();
  });

  it('DT-684-2 (FE-2): bounded [3s, 8s, 15s] chained setTimeout (0 setInterval), stops after 2nd shot hits active stream, and covers bot perspective', async () => {
    vi.useFakeTimers();
    const intervalSpy = vi.spyOn(globalThis, 'setInterval');

    // Pure scheduler check: 0 setInterval + stops before 3rd shot once stream turns active on 2nd shot
    let needed = true;
    const firedAt: number[] = [];
    const startMs = Date.now();
    const dispose = scheduleBoundedSelfHealResume({
      isStillNeeded: () => needed,
      runAttempt: () => {
        firedAt.push(Date.now() - startMs);
        if (firedAt.length === 2) needed = false;
      },
    });
    vi.advanceTimersByTime(3_000);
    expect(firedAt).toEqual([3_000]);
    vi.advanceTimersByTime(8_000);
    expect(firedAt).toEqual([3_000, 11_000]);
    vi.advanceTimersByTime(30_000);
    expect(firedAt).toEqual([3_000, 11_000]);
    expect(intervalSpy).not.toHaveBeenCalled();
    dispose();

    // ChatPane perspective='bot' coverage: picks presence.activeConvId and runs initial + [3s, 8s, 15s], stopping when stream activates
    const BOT_ID = 6842;
    const CONV_A = 68421;
    const CONV_B = 68422;
    const bot = normalizeBot({
      id: BOT_ID,
      proj_id: 2,
      name: 'BotPerspective',
      vendor: 'agy',
      model: 'gemini-4-neon-high',
      dm_conv_id: CONV_A,
    });
    workspaceStore.projects = [normalizeProject({ id: 2, name: 'P2', work_dir: '/p2', manager_bot_id: BOT_ID })];
    workspaceStore.bots = [bot];
    chatStore.conversations = [
      { id: CONV_A, projId: 2, title: 'DM-A', isGroup: false, dissolved: false, memberBotIds: [BOT_ID] },
      { id: CONV_B, projId: 2, title: 'Group-B', isGroup: true, dissolved: false, memberBotIds: [BOT_ID] },
    ];
    chatStore.setPerspective(CONV_A, 'bot');
    routerStore.activePane = 'chat';
    routerStore.projId = 2;
    routerStore.convId = CONV_A;
    mockRpcTransport(async () => ({ ok: true, result: { items: [], active: false, active_streams: [] } }));

    const healCalls: number[] = [];
    const healSpy = vi.spyOn(streamStore, 'requestVisibleBusySelfHealResume').mockImplementation((cid) => {
      healCalls.push(cid);
      // Simulate 2nd retry (+8s, 3rd total call) activating stream on CONV_B
      if (healCalls.length === 3) {
        streamStore.enqueueStreamDelta({
          conv_id: cid,
          turn_id: 77,
          turn_uid: 'turn_fe2_77',
          bot_id: BOT_ID,
          kind: 'thinking',
          delta: '恢复思考',
        });
      }
      return true;
    });

    presenceStore.ingestTopicBot({ bot_id: BOT_ID, presence_seq: 1, state: 'THINKING', active_conv_id: CONV_B });
    const pane = render(ChatPane, { projId: 2, convId: CONV_A, paneVisible: true });
    flushSync();
    await tick();

    // Initial busy entry hits activeConvId (CONV_B) even in perspective='bot'
    expect(healCalls).toEqual([CONV_B]);

    // +3s -> 1st retry
    await vi.advanceTimersByTimeAsync(3_000);
    expect(healCalls).toEqual([CONV_B, CONV_B]);

    // +8s -> 2nd retry activates stream
    await vi.advanceTimersByTimeAsync(8_000);
    expect(healCalls).toEqual([CONV_B, CONV_B, CONV_B]);
    expect(streamStore.getHot(CONV_B)?.active).toBe(true);

    // +30s -> 3rd retry (+15s) MUST NOT fire because stream is already active
    await vi.advanceTimersByTimeAsync(30_000);
    expect(healCalls).toHaveLength(3);
    expect(healSpy).toHaveBeenCalledTimes(3);
    pane.unmount();
  });

  it('DT-684-3 (FE-3): 5s post-send probe covers normal/alreadyBusy/steer with 5929+5911 fallback, 0 RPC on healthy turn, guards sent.id<=0 & turn_trace, and 0 timer leak on cleanup', async () => {
    vi.useFakeTimers();
    const CONV_ID = 68431;
    const BOT_ID = 6843;
    chatStore.conversations = [
      { id: CONV_ID, projId: 3, title: 'ProbeBot', isGroup: false, dissolved: false, memberBotIds: [BOT_ID] },
    ];

    let resumeCalls = 0;
    let historyCalls = 0;
    let nextAckId = 500;
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.send') {
        return { ok: true, result: { id: nextAckId, msg_id: nextAckId, conv_seq: nextAckId, turn_id: 901 } };
      }
      if (req.method === 'chat.stream.resume') {
        resumeCalls += 1;
        return { ok: true, result: { active: false, active_streams: [] } };
      }
      if (req.method === 'chat.msg.history') {
        historyCalls += 1;
        return { ok: true, result: { items: [] } };
      }
      return { ok: true, result: {} };
    });

    // 1. Normal send with dropped WS frames -> 5s triggers 5929 then 5911 fallback
    await chatStore.sendMessage(CONV_ID, '正常发消息丢帧', { botId: BOT_ID });
    await vi.advanceTimersByTimeAsync(POST_SEND_PROBE_MS - 100);
    expect(resumeCalls).toBe(0);
    expect(historyCalls).toBe(0);
    await vi.advanceTimersByTimeAsync(150);
    expect(resumeCalls).toBe(1);
    expect(historyCalls).toBe(1);

    // 2. Healthy turn: real frame arrives within 5s -> cancels probe, 0 extra RPC
    streamStore.clearConv(CONV_ID);
    resumeCalls = 0;
    historyCalls = 0;
    nextAckId = 510;
    await chatStore.sendMessage(CONV_ID, '健康首帧到达', { botId: BOT_ID });
    streamStore.enqueueStreamDelta({
      conv_id: CONV_ID,
      turn_id: 902,
      turn_uid: 'turn_healthy_902',
      bot_id: BOT_ID,
      kind: 'thinking',
      delta: '立即思考',
    });
    await vi.advanceTimersByTimeAsync(POST_SEND_PROBE_MS + 1000);
    expect(resumeCalls).toBe(0);
    expect(historyCalls).toBe(0);

    // 3. alreadyBusy / steer branch: arms watchdog & 5s probe; if no new frame arrives after send, triggers 5929 + 5911
    resumeCalls = 0;
    historyCalls = 0;
    nextAckId = 520;
    // Advance clock so existing active stream heartbeat is older than new steer send
    await vi.advanceTimersByTimeAsync(1_000);
    await chatStore.sendMessage(CONV_ID, '插队消息丢帧', { botId: BOT_ID, deliveryMode: 'steer' });
    await vi.advanceTimersByTimeAsync(POST_SEND_PROBE_MS + 50);
    expect(resumeCalls).toBe(1);
    expect(historyCalls).toBe(1);

    // 4a. sent.id <= 0 MUST NOT falsely skip probe even when an old assistant message exists
    streamStore.clearConv(CONV_ID);
    chatStore.messagesByConv = {
      [CONV_ID]: [
        {
          id: 99,
          convId: CONV_ID,
          convSeq: 99,
          senderRole: 'assistant',
          senderName: 'Bot',
          content: 'old reply',
          status: 'SENT',
          createdAtMs: Date.now() - 5000,
        },
      ],
    };
    resumeCalls = 0;
    historyCalls = 0;
    nextAckId = 0;
    await chatStore.sendMessage(CONV_ID, '无msg_id回执不误跳过', { botId: BOT_ID });
    await vi.advanceTimersByTimeAsync(POST_SEND_PROBE_MS + 50);
    expect(resumeCalls).toBe(1);
    expect(historyCalls).toBe(1);

    // 4b. turn_trace-only assistant message with id > sent.id MUST NOT falsely skip probe
    streamStore.clearConv(CONV_ID);
    chatStore.messagesByConv = {};
    resumeCalls = 0;
    historyCalls = 0;
    nextAckId = 600;
    await chatStore.sendMessage(CONV_ID, '仅turn_trace不误跳过', { botId: BOT_ID });
    chatStore.upsertMessage({
      id: 601,
      convId: CONV_ID,
      convSeq: 601,
      senderRole: 'assistant',
      senderName: 'Bot',
      content: 'trace',
      isTurnTrace: true,
      msgKind: 'turn_trace',
      status: 'SENT',
      createdAtMs: Date.now(),
    });
    await vi.advanceTimersByTimeAsync(POST_SEND_PROBE_MS + 50);
    expect(resumeCalls).toBe(1);
    expect(historyCalls).toBe(1);

    // 5. Cleanup cancels pending probes with 0 timer leaks (resetForHostSwitch / clearConv / finishConv)
    resumeCalls = 0;
    historyCalls = 0;
    nextAckId = 610;
    await chatStore.sendMessage(CONV_ID, '切主清理', { botId: BOT_ID });
    streamStore.resetForHostSwitch();
    await vi.advanceTimersByTimeAsync(POST_SEND_PROBE_MS + 1000);
    expect(resumeCalls).toBe(0);
    expect(historyCalls).toBe(0);

    nextAckId = 620;
    await chatStore.sendMessage(CONV_ID, 'finishConv清理', { botId: BOT_ID });
    streamStore.finishConv(CONV_ID, { finalMsgId: 621, turnId: 901 });
    await vi.advanceTimersByTimeAsync(POST_SEND_PROBE_MS + 1000);
    expect(resumeCalls).toBe(0);
    expect(historyCalls).toBe(0);

    nextAckId = 630;
    await chatStore.sendMessage(CONV_ID, 'clearConv清理', { botId: BOT_ID });
    streamStore.clearConv(CONV_ID);
    await vi.advanceTimersByTimeAsync(POST_SEND_PROBE_MS + 1000);
    expect(resumeCalls).toBe(0);
    expect(historyCalls).toBe(0);
  });
});

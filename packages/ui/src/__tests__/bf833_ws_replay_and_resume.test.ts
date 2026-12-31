import { afterEach, describe, expect, it, vi } from 'vitest';
import { BF_ERRORS } from '@botflow/core/protocol';
import { attachAppMobileBridges } from '../app/app_mobile_bridges';
import { clientDiagRing } from '../lib/client_diag_ring';
import { rpcClient } from '../rpc/client';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { chatStore } from '../bindings/chat.svelte';
import { recordConvHighWaterSeq, resetConvHighWaterSeqs } from '../bindings/chat_history';
import { reconcileAll, startReconnectReconcile } from '../bindings/reconnect_reconcile';
import { routerStore } from '../bindings/router.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { todosStore } from '../bindings/todos.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeProject } from '../bindings/workspace_normalizers';
import { mockRpcTransport } from './test_harness';

class FakeWs {
  static OPEN = 1;
  static CONNECTING = 0;
  static CLOSING = 2;
  static CLOSED = 3;
  static instances: FakeWs[] = [];

  readyState = FakeWs.OPEN;
  sent: string[] = [];
  closed = false;
  onopen: (() => void) | null = null;
  onmessage: ((ev: { data: string }) => void) | null = null;
  onclose: ((ev: { code?: number }) => void) | null = null;
  onerror: (() => void) | null = null;

  constructor(_url: string) {
    FakeWs.instances.push(this);
  }
  send(data: string): void {
    this.sent.push(data);
  }
  close(): void {
    this.closed = true;
    this.readyState = FakeWs.CLOSED;
  }
  lastHello(): { id: number; method: string; params: Record<string, unknown> } {
    const frames = this.sent.map((s) => JSON.parse(s) as { id: number; method: string; params: Record<string, unknown> });
    const h = frames.find((f) => f.method === 'dm.hello');
    expect(h).toBeDefined();
    return h!;
  }
}

async function flushMicrotasks(): Promise<void> {
  for (let i = 0; i < 40; i += 1) await Promise.resolve();
}

describe('BF-833 UI Integration: dm.hello replay/cursor-0, REPLAY_GAP, stuck CONNECTING & iPad resume', () => {
  const origWs = globalThis.WebSocket;
  const origHost = window.bfHost;

  afterEach(() => {
    pushRouter.stop();
    pushRouter.resetSeqs();
    rpcClient.disconnectPush();
    resetConvHighWaterSeqs();
    clientDiagRing.reset();
    vi.useRealTimers();
    vi.restoreAllMocks();
    mockRpcTransport(null);
    FakeWs.instances = [];
    (globalThis as unknown as { WebSocket: typeof WebSocket }).WebSocket = origWs;
    window.bfHost = origHost;
    delete (window as { botflow?: unknown }).botflow;
    document.documentElement.classList.remove('bf-window-hidden', 'bf-doc-hidden');
    delete (window as unknown as Record<string, unknown>).__BF_TABLET_BOOT__;
  });

  it('holds connected state until dm.hello ack, handles same-boot cursor-0 replay, and never advances cursor past unapplied throwing frame', async () => {
    (globalThis as unknown as { WebSocket: typeof WebSocket }).WebSocket = FakeWs as unknown as typeof WebSocket;
    pushRouter.start();

    const connStates: string[] = [];
    const offConn = rpcClient.onConnState((st) => connStates.push(st));
    const receivedSeqs: number[] = [];
    let failOnSeq = 0;
    const offTopic = pushRouter.onTopic(TOPICS.TOPIC_MSG, (_payload, raw) => {
      if (raw.seq === failOnSeq) throw new Error('simulated_apply_failure');
      receivedSeqs.push(raw.seq ?? 0);
    });

    // 1. Cold hello: NO premature 'connected' on onopen before dm.hello ok:true
    rpcClient.connectPush();
    const s1 = FakeWs.instances[0]!;
    s1.onopen?.();
    expect(connStates).not.toContain('connected');
    const h1 = s1.lastHello();
    expect(h1.params.last_push_seq).toBe(0);
    expect(h1.params.boot_id).toBeUndefined();

    // Server cold ack with server_push_seq=0 (no pushes yet)
    s1.onmessage?.({
      data: JSON.stringify({ id: h1.id, ok: true, result: { boot_id: 'boot-1', server_push_seq: 0, need_snapshot: false, replayed: 0 } }),
    });
    expect(connStates.at(-1)).toBe('connected');
    expect(rpcClient.getPushCursor()).toEqual({ bootId: 'boot-1', lastPushSeq: 0 });

    // 2. Same-boot reconnect at cursor 0 with 1 pending push -> stays 0 until post-ack seq=1 is applied
    rpcClient.reconnectNow();
    const s2 = FakeWs.instances[1]!;
    s2.onopen?.();
    const h2 = s2.lastHello();
    expect(h2.params.boot_id).toBe('boot-1');
    expect(h2.params.last_push_seq).toBe(0);
    s2.onmessage?.({
      data: JSON.stringify({ id: h2.id, ok: true, result: { boot_id: 'boot-1', server_push_seq: 1, need_snapshot: false, replayed: 1 } }),
    });
    expect(rpcClient.getPushCursor()).toEqual({ bootId: 'boot-1', lastPushSeq: 0 });
    s2.onmessage?.({ data: JSON.stringify({ topic: TOPICS.TOPIC_MSG, seq: 1, payload: { id: 1 } }) });
    await flushMicrotasks();
    expect(receivedSeqs).toEqual([1]);
    expect(rpcClient.getPushCursor()).toEqual({ bootId: 'boot-1', lastPushSeq: 1 });

    // 3. Reconnect from cursor=1 with 3 replayed frames (2,3,4), handler throws on seq=3 -> cursor holds at 2!
    failOnSeq = 3;
    rpcClient.reconnectNow();
    const s3 = FakeWs.instances[2]!;
    s3.onopen?.();
    const h3 = s3.lastHello();
    expect(h3.params.last_push_seq).toBe(1);
    s3.onmessage?.({
      data: JSON.stringify({ id: h3.id, ok: true, result: { boot_id: 'boot-1', server_push_seq: 4, need_snapshot: false, replayed: 3 } }),
    });
    s3.onmessage?.({ data: JSON.stringify({ topic: TOPICS.TOPIC_MSG, seq: 2, payload: { id: 2 } }) });
    s3.onmessage?.({ data: JSON.stringify({ topic: TOPICS.TOPIC_MSG, seq: 3, payload: { id: 3 } }) });
    await flushMicrotasks();
    expect(receivedSeqs).toEqual([1, 2]);
    expect(rpcClient.getPushCursor().lastPushSeq).toBe(2);

    // Reconnect after partial apply sends last_push_seq=2 (not 4!)
    failOnSeq = 0;
    rpcClient.reconnectNow();
    const s4 = FakeWs.instances[3]!;
    s4.onopen?.();
    expect(s4.lastHello().params.last_push_seq).toBe(2);

    offTopic();
    offConn();
  });

  it('handles need_snapshot (2049 overflow) & canonical REPLAY_GAP envelope (topic:2, seq:0, -202101) with strict post-recovery cursor commit', async () => {
    (globalThis as unknown as { WebSocket: typeof WebSocket }).WebSocket = FakeWs as unknown as typeof WebSocket;
    pushRouter.start();
    workspaceStore.projects = [normalizeProject({ id: 7, name: 'P7', work_dir: '/p7', manager_bot_id: 70 })];
    routerStore.projId = 7;
    routerStore.convId = 700;
    routerStore.activePane = 'chat';

    let snapshotShouldFail = false;
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.snapshot') {
        if (snapshotShouldFail) return { ok: false, error: { code: -1, name: 'SNAP_FAIL', message: 'fail' } };
        return { ok: true, result: { projects: [{ id: 7, name: 'P7', work_dir: '/p7', manager_bot_id: 70 }], bots: [], presences: [] } };
      }
      if (req.method === 'chat.stream.resume') return { ok: true, result: { active: false, active_streams: [] } };
      return { ok: true, result: { items: [], tasks: [], convs: [] } };
    });

    const loadConvsSpy = vi.spyOn(chatStore, 'loadConversations').mockResolvedValue([]);
    const resumeSpy = vi.spyOn(streamStore, 'resumeActiveStreams').mockResolvedValue(0);
    const stopReconcile = startReconnectReconcile();

    // Seed cursor at boot-A / seq 10
    rpcClient.connectPush();
    const s1 = FakeWs.instances[0]!;
    s1.onopen?.();
    s1.onmessage?.({
      data: JSON.stringify({ id: s1.lastHello().id, ok: true, result: { boot_id: 'boot-A', server_push_seq: 10, need_snapshot: false, replayed: 0 } }),
    });
    expect(rpcClient.getPushCursor()).toEqual({ bootId: 'boot-A', lastPushSeq: 10 });

    // A. need_snapshot (2049 overflow) with FAILED snapshot recovery -> preserves lastPushSeq=10 unchanged!
    snapshotShouldFail = true;
    rpcClient.reconnectNow();
    const s2 = FakeWs.instances[1]!;
    s2.onopen?.();
    s2.onmessage?.({
      data: JSON.stringify({ id: s2.lastHello().id, ok: true, result: { boot_id: 'boot-A', server_push_seq: 2059, need_snapshot: true, replayed: 0 } }),
    });
    await flushMicrotasks();
    expect(rpcClient.getPushCursor()).toEqual({ bootId: 'boot-A', lastPushSeq: 10 });

    // B. need_snapshot (2049 overflow) with SUCCEEDING recovery -> commits 2059, calls loadConversations & bypassCooldown!
    snapshotShouldFail = false;
    loadConvsSpy.mockClear();
    resumeSpy.mockClear();
    rpcClient.reconnectNow();
    const s3 = FakeWs.instances[2]!;
    s3.onopen?.();
    s3.onmessage?.({
      data: JSON.stringify({ id: s3.lastHello().id, ok: true, result: { boot_id: 'boot-A', server_push_seq: 2059, need_snapshot: true, replayed: 0 } }),
    });
    await flushMicrotasks();
    expect(rpcClient.getPushCursor()).toEqual({ bootId: 'boot-A', lastPushSeq: 2059 });
    expect(loadConvsSpy).toHaveBeenCalledWith(7);
    expect(resumeSpy).toHaveBeenCalledWith(700, { bypassCooldown: true });

    // C. Canonical post-ack REPLAY_GAP envelope on topic:2 (TOPIC_BOT) with seq:0 -> intercepted BEFORE TOPIC_BOT handlers!
    const botTopicCalls: unknown[] = [];
    const offBot = pushRouter.onTopic(TOPICS.TOPIC_BOT, (p) => botTopicCalls.push(p));
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_BOT,
      seq: 0,
      gap: true,
      event: 'REPLAY_GAP',
      errorCode: BF_ERRORS.BF_PUSH_E_REPLAY_GAP,
      payload: {
        event: 'REPLAY_GAP',
        reason: 'post_ack_replay_gap',
        need_snapshot: true,
        server_push_seq: 3000,
      },
    });
    expect(botTopicCalls).toHaveLength(0);
    expect(rpcClient.getPushCursor().lastPushSeq).toBe(3000);

    // D. REPLAY_GAP with non-finite server_push_seq preserves previous finite cursor (3000) unchanged!
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_BOT,
      seq: 0,
      gap: true,
      event: 'REPLAY_GAP',
      errorCode: BF_ERRORS.BF_PUSH_E_REPLAY_GAP,
      payload: { event: 'REPLAY_GAP', server_push_seq: Number.NaN },
    });
    expect(rpcClient.getPushCursor().lastPushSeq).toBe(3000);

    // E. REPLAY_GAP where snapshot fails preserves previous finite cursor (3000) unchanged!
    snapshotShouldFail = true;
    await expect(
      pushRouter.handleMessage({
        topic: TOPICS.TOPIC_BOT,
        seq: 0,
        gap: true,
        event: 'REPLAY_GAP',
        errorCode: BF_ERRORS.BF_PUSH_E_REPLAY_GAP,
        payload: { event: 'REPLAY_GAP', server_push_seq: 4500 },
      }),
    ).rejects.toThrow();
    expect(rpcClient.getPushCursor().lastPushSeq).toBe(3000);

    offBot();
    stopReconcile();
  });

  it('force-recreates stuck CONNECTING WS, bridges >100-msg catchup tail, triggers inactive->resumed probe, and clears shim hidden classes even when document.hidden=true', async () => {
    vi.useFakeTimers();
    (globalThis as unknown as { WebSocket: typeof WebSocket }).WebSocket = FakeWs as unknown as typeof WebSocket;

    // 1. Stuck CONNECTING (>2500ms) force-recreates on nudgeOnForeground
    rpcClient.connectPush();
    const sStuck = FakeWs.instances[0]!;
    sStuck.readyState = FakeWs.CONNECTING;
    vi.advanceTimersByTime(2600);
    rpcClient.nudgeOnForeground({ forceProbe: true });
    expect(sStuck.closed).toBe(true);
    expect(FakeWs.instances).toHaveLength(2);

    // 2. Two-phase iPad resume bypasses 1500ms throttle once post-auth + walks bounded backward before_seq pages
    workspaceStore.projects = [normalizeProject({ id: 9, name: 'P9', work_dir: '/p9', manager_bot_id: 90 })];
    routerStore.projId = 9;
    routerStore.convId = 900;
    routerStore.activePane = 'chat';
    recordConvHighWaterSeq(900, [50]);

    const beforeSeqCalls: Array<number | undefined> = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.history') {
        const body = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: Record<string, unknown> };
        const before = body.params?.before_seq as number | undefined;
        beforeSeqCalls.push(before);
        if (!before) {
          const items = Array.from({ length: 100 }, (_, i) => ({
            id: 201 + i, conv_seq: 201 + i, sender_role: 'assistant', content: `m${201 + i}`, created_at_ms: 1000 + i,
          }));
          return { ok: true, result: { items, has_more: true } };
        }
        if (before === 201) {
          const items = Array.from({ length: 100 }, (_, i) => ({
            id: 101 + i, conv_seq: 101 + i, sender_role: 'assistant', content: `m${101 + i}`, created_at_ms: 500 + i,
          }));
          return { ok: true, result: { items, has_more: true } };
        }
        const items = Array.from({ length: 50 }, (_, i) => ({
          id: 51 + i, conv_seq: 51 + i, sender_role: 'assistant', content: `m${51 + i}`, created_at_ms: 100 + i,
        }));
        return { ok: true, result: { items, has_more: false } };
      }
      if (req.method === 'chat.snapshot') return { ok: true, result: { projects: [{ id: 9, name: 'P9', work_dir: '/p9', manager_bot_id: 90 }], bots: [], presences: [] } };
      if (req.method === 'chat.stream.resume') return { ok: true, result: { active: false, active_streams: [] } };
      return { ok: true, result: { items: [], tasks: [], convs: [] } };
    });

    const snapSpy = vi.spyOn(workspaceStore, 'loadSnapshot');
    const todosSpy = vi.spyOn(todosStore, 'refresh').mockResolvedValue();
    const tasksSpy = vi.spyOn(tasksStore, 'refresh').mockResolvedValue();
    const stopReconcile = startReconnectReconcile();

    // WS is not authed yet when bf-tablet-resume fires -> phase 1 runs now, phase 2 runs post-auth bypassing 1500ms throttle
    window.dispatchEvent(new CustomEvent('bf-tablet-resume'));
    await flushMicrotasks();
    expect(beforeSeqCalls).toEqual([undefined, 201, 101]);
    expect(snapSpy).toHaveBeenCalledTimes(1);

    const latestSock = FakeWs.instances[FakeWs.instances.length - 1]!;
    latestSock.readyState = FakeWs.OPEN;
    latestSock.onopen?.();
    latestSock.onmessage?.({
      data: JSON.stringify({ id: latestSock.lastHello().id, ok: true, result: { boot_id: 'boot-9', server_push_seq: 5, need_snapshot: false, replayed: 0 } }),
    });
    await flushMicrotasks();
    // Phase 2 post-auth reconcile executed despite <1500ms elapsed!
    expect(snapSpy).toHaveBeenCalledTimes(2);
    expect(todosSpy).toHaveBeenCalledTimes(2);
    expect(tasksSpy).toHaveBeenCalledTimes(2);
    stopReconcile();

    // 3. app_mobile_bridges inactive -> resumed triggers nudgeOnForeground({ forceProbe: true })
    const lifecycleHolder: { cb: ((s: unknown) => void) | null } = { cb: null };
    window.bfHost = {
      isControlOnly: true,
      hostPlatform: 'ipad',
      onLifecycleStateChange: (cb) => {
        lifecycleHolder.cb = cb;
        return () => { lifecycleHolder.cb = null; };
      },
    };
    const nudgeSpy = vi.spyOn(rpcClient, 'nudgeOnForeground');
    const stopMobile = attachAppMobileBridges();
    lifecycleHolder.cb?.('inactive');
    lifecycleHolder.cb?.('resumed');
    expect(nudgeSpy).toHaveBeenCalledWith({ forceProbe: true });
    stopMobile();

    // 4. bf_mobile_host_shim.js __bfTabletDidBecomeActive clears hidden classes even when document.hidden is still true
    const fsMod = await import(/* @vite-ignore */ ['node', 'fs'].join(':'));
    const pathMod = await import(/* @vite-ignore */ ['node', 'path'].join(':'));
    const cwd = (globalThis as unknown as { process: { cwd: () => string } }).process.cwd();
    const shimSrc = fsMod.readFileSync(pathMod.resolve(cwd, '../../clients/mobile_shells/bridge/bf_mobile_host_shim.js'), 'utf8');
    (window as unknown as Record<string, unknown>).__BF_TABLET_BOOT__ = {
      hostPlatform: 'ipad', apiBaseUrl: 'http://127.0.0.1:5665', wsUrl: 'ws://127.0.0.1:5665/ws', authToken: 'tok_833',
    };
    new Function(shimSrc)();
    const win = window as unknown as Record<string, () => void>;
    const prevDesc = Object.getOwnPropertyDescriptor(Document.prototype, 'hidden');
    Object.defineProperty(document, 'hidden', { configurable: true, get: () => true });
    try {
      win.__bfTabletDidEnterBackground();
      expect(document.documentElement.classList.contains('bf-window-hidden')).toBe(true);
      expect(document.documentElement.classList.contains('bf-doc-hidden')).toBe(true);
      win.__bfTabletDidBecomeActive();
      expect(document.documentElement.classList.contains('bf-window-hidden')).toBe(false);
      expect(document.documentElement.classList.contains('bf-doc-hidden')).toBe(false);
    } finally {
      if (prevDesc) Object.defineProperty(Document.prototype, 'hidden', prevDesc);
      else delete (document as unknown as Record<string, unknown>).hidden;
    }
  });

  it('QA R2 Probe B: halts apply barrier on sync throw & async reject [2, fail 3, 4], keeps same-boot cursor monotonic (10 after 11 => 11), guards stale socket completions, isolates strict reconcileAll, and deduplicates chat.snapshot to 1 call', async () => {
    (globalThis as unknown as { WebSocket: typeof WebSocket }).WebSocket = FakeWs as unknown as typeof WebSocket;
    pushRouter.start();

    // 1. Sync throw on seq=3 halts seq=4 -> cursor holds at 2 and next dm.hello sends last_push_seq=2
    rpcClient.commitRecoveredPushCursor(1, 'boot-1');
    const syncApplied: number[] = [];
    const offSync = pushRouter.onTopic(TOPICS.TOPIC_MSG, (_p, raw) => {
      if (raw.seq === 3) throw new Error('apply failed');
      syncApplied.push(raw.seq ?? 0);
    });
    for (const seq of [2, 3, 4]) {
      rpcClient.dispatchPush({ topic: TOPICS.TOPIC_MSG, seq, payload: {} });
      await Promise.resolve();
    }
    expect(syncApplied).toEqual([2]);
    expect(rpcClient.getPushCursor()).toEqual({ bootId: 'boot-1', lastPushSeq: 2 });
    expect(pushRouter.isBarrierFaulted()).toBe(true);
    rpcClient.connectPush();
    const sNext = FakeWs.instances[0]!;
    sNext.onopen?.();
    expect(sNext.lastHello().params.last_push_seq).toBe(2);
    offSync();

    // 2. Late same-boot snapshot 10 after 11 stays 11
    rpcClient.markPushApplied(11);
    rpcClient.commitRecoveredPushCursor(10);
    expect(rpcClient.getPushCursor()).toEqual({ bootId: 'boot-1', lastPushSeq: 11 });

    // 3. Async rejection on seq=3 blocks queued seq=4 and holds cursor at 12
    pushRouter.resetSeqs();
    rpcClient.commitRecoveredPushCursor(11, 'boot-1');
    const asyncApplied: number[] = [];
    const rejectGate: { reject?: (e: Error) => void } = {};
    const offAsync = pushRouter.onTopic(TOPICS.TOPIC_MSG, (_p, raw) => {
      if (raw.seq === 13) {
        return new Promise<void>((_res, rej) => { rejectGate.reject = rej; });
      }
      asyncApplied.push(raw.seq ?? 0);
    });
    rpcClient.dispatchPush({ topic: TOPICS.TOPIC_MSG, seq: 12, payload: {} });
    rpcClient.dispatchPush({ topic: TOPICS.TOPIC_MSG, seq: 13, payload: {} });
    rpcClient.dispatchPush({ topic: TOPICS.TOPIC_MSG, seq: 14, payload: {} });
    expect(asyncApplied).toEqual([12]);
    rejectGate.reject?.(new Error('async_apply_fail'));
    await flushMicrotasks();
    expect(asyncApplied).toEqual([12]);
    expect(rpcClient.getPushCursor().lastPushSeq).toBe(12);
    offAsync();

    // 4. Stale socket generation completion is ignored after reconnect
    const oldGen = rpcClient.getSocketGen();
    rpcClient.reconnectNow();
    expect(rpcClient.getSocketGen()).toBeGreaterThan(oldGen);
    rpcClient.commitRecoveredPushCursor(999, 'boot-1', { expectedSocketGen: oldGen });
    expect(rpcClient.getPushCursor().lastPushSeq).toBe(12);

    // 5. Strict reconcileAll NEVER joins an active non-strict foreground job that swallows errors
    let nonStrictCalls = 0;
    const fgGate: { resolve?: (v: { ok: boolean; error?: { code: number; name: string; message: string } }) => void } = {};
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.snapshot') {
        nonStrictCalls += 1;
        if (nonStrictCalls === 1) {
          return new Promise((resolve) => { fgGate.resolve = resolve; });
        }
        return { ok: false, error: { code: -1, name: 'STRICT_FAIL', message: 'strict snapshot failed' } };
      }
      return { ok: true, result: { items: [], tasks: [], convs: [] } };
    });
    const nonStrictPromise = reconcileAll('visibility_resume', { force: true });
    const strictPromise = reconcileAll('ws_hello_need_snapshot', { force: true, strict: true });
    fgGate.resolve?.({ ok: false, error: { code: -1, name: 'FG_SWALLOWED', message: 'fg fail' } });
    await expect(nonStrictPromise).resolves.toBeUndefined();
    await expect(strictPromise).rejects.toThrow();

    // 6. Single deduplicated chat.snapshot (1 call total!) on REPLAY_GAP with startReconnectReconcile wired
    let snapshotCount = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.snapshot') {
        snapshotCount += 1;
        return { ok: true, result: { projects: [{ id: 1, name: 'P1', work_dir: '/p1', manager_bot_id: 10 }], bots: [], presences: [] } };
      }
      return { ok: true, result: { items: [], tasks: [], convs: [] } };
    });
    const stopReconcile = startReconnectReconcile();
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_BOT,
      seq: 0,
      gap: true,
      event: 'REPLAY_GAP',
      errorCode: BF_ERRORS.BF_PUSH_E_REPLAY_GAP,
      payload: { event: 'REPLAY_GAP', server_push_seq: 55 },
    });
    expect(snapshotCount).toBe(1);
    expect(rpcClient.getPushCursor().lastPushSeq).toBe(55);
    stopReconcile();
  });

  it('QA R2.1 Dual Recovery Fence (need_snapshot overflow 4->2053 + live 2054): abort keeps cursor at 4 and blocks live pushes; success commits 2053 and drains 2054 -> 2054', async () => {
    (globalThis as unknown as { WebSocket: typeof WebSocket }).WebSocket = FakeWs as unknown as typeof WebSocket;
    pushRouter.start();
    workspaceStore.projects = [normalizeProject({ id: 7, name: 'P7', work_dir: '/p7', manager_bot_id: 70 })];
    routerStore.projId = 7;
    routerStore.convId = 700;
    routerStore.activePane = 'chat';

    type SnapResp = { ok: boolean; result?: Record<string, unknown>; error?: { code: number; name: string; message: string } };
    let snapGate: { resolve: (v: SnapResp) => void } | null = null;
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.snapshot') {
        return new Promise<SnapResp>((resolve) => { snapGate = { resolve }; });
      }
      if (req.method === 'chat.stream.resume') return { ok: true, result: { active: false, active_streams: [] } };
      return { ok: true, result: { items: [], tasks: [], convs: [] } };
    });
    vi.spyOn(chatStore, 'loadConversations').mockResolvedValue([]);
    vi.spyOn(streamStore, 'resumeActiveStreams').mockResolvedValue(0);
    const stopReconcile = startReconnectReconcile();

    const applied: number[] = [];
    const offMsg = pushRouter.onTopic(TOPICS.TOPIC_MSG, (_p, raw) => { applied.push(raw.seq ?? 0); });

    // Seed durable cursor at boot-1 / seq 4
    rpcClient.connectPush();
    const s1 = FakeWs.instances[0]!;
    s1.onopen?.();
    s1.onmessage?.({
      data: JSON.stringify({ id: s1.lastHello().id, ok: true, result: { boot_id: 'boot-1', server_push_seq: 4, need_snapshot: false, replayed: 0 } }),
    });
    expect(rpcClient.getPushCursor()).toEqual({ bootId: 'boot-1', lastPushSeq: 4 });

    // 1. FAIL/ABORT path: need_snapshot 4 -> 2053, live push 2054 arrives during recovery, snapshot fails
    rpcClient.reconnectNow();
    const s2 = FakeWs.instances[1]!;
    s2.onopen?.();
    s2.onmessage?.({
      data: JSON.stringify({ id: s2.lastHello().id, ok: true, result: { boot_id: 'boot-1', server_push_seq: 2053, need_snapshot: true, replayed: 0 } }),
    });
    expect(rpcClient.isRecoveryPending()).toBe(true);
    // Live push 2054 arrives while snapshot is still in flight -> must NOT apply or advance cursor!
    s2.onmessage?.({ data: JSON.stringify({ topic: TOPICS.TOPIC_MSG, seq: 2054, payload: { id: 2054 } }) });
    await flushMicrotasks();
    expect(applied).toEqual([]);
    expect(rpcClient.getPushCursor()).toEqual({ bootId: 'boot-1', lastPushSeq: 4 });

    // Snapshot FAILS -> fence stays latched on s2; 2054 never applies; subsequent live 2055 also blocked!
    snapGate!.resolve({ ok: false, error: { code: -1, name: 'SNAP_ABORT', message: 'aborted' } });
    await flushMicrotasks();
    expect(rpcClient.isRecoveryPending()).toBe(true);
    s2.onmessage?.({ data: JSON.stringify({ topic: TOPICS.TOPIC_MSG, seq: 2055, payload: { id: 2055 } }) });
    await flushMicrotasks();
    expect(applied).toEqual([]);
    expect(rpcClient.getPushCursor()).toEqual({ bootId: 'boot-1', lastPushSeq: 4 });

    // 2. SUCCESS path: reconnect sends last_push_seq=4, receives need_snapshot=2053, live 2052 (stale) + 2054 arrive during recovery
    snapGate = null;
    rpcClient.reconnectNow();
    const s3 = FakeWs.instances[2]!;
    s3.onopen?.();
    expect(s3.lastHello().params.last_push_seq).toBe(4);
    s3.onmessage?.({
      data: JSON.stringify({ id: s3.lastHello().id, ok: true, result: { boot_id: 'boot-1', server_push_seq: 2053, need_snapshot: true, replayed: 0 } }),
    });
    s3.onmessage?.({ data: JSON.stringify({ topic: TOPICS.TOPIC_MSG, seq: 2052, payload: { id: 2052 } }) });
    s3.onmessage?.({ data: JSON.stringify({ topic: TOPICS.TOPIC_MSG, seq: 2054, payload: { id: 2054 } }) });
    await flushMicrotasks();
    expect(applied).toEqual([]);
    expect(rpcClient.getPushCursor().lastPushSeq).toBe(4);

    // Snapshot SUCCEEDS -> commits 2053, skips stale 2052, drains 2054 -> cursor becomes 2054!
    snapGate!.resolve({ ok: true, result: { projects: [{ id: 7, name: 'P7', work_dir: '/p7', manager_bot_id: 70 }], bots: [], presences: [] } });
    await flushMicrotasks();
    expect(rpcClient.isRecoveryPending()).toBe(false);
    expect(applied).toEqual([2054]);
    expect(rpcClient.getPushCursor()).toEqual({ bootId: 'boot-1', lastPushSeq: 2054 });

    offMsg();
    stopReconcile();
  });

  it('QA R2.1 Dual Recovery Fence (post-ack REPLAY_GAP at 5 + live 6): abort keeps cursor at 5 and blocks live pushes; success commits 5 and drains 6 -> 6', async () => {
    (globalThis as unknown as { WebSocket: typeof WebSocket }).WebSocket = FakeWs as unknown as typeof WebSocket;
    pushRouter.start();
    workspaceStore.projects = [normalizeProject({ id: 7, name: 'P7', work_dir: '/p7', manager_bot_id: 70 })];
    routerStore.projId = 7;
    routerStore.convId = 700;
    routerStore.activePane = 'chat';

    type SnapResp = { ok: boolean; result?: Record<string, unknown>; error?: { code: number; name: string; message: string } };
    let snapGate: { resolve: (v: SnapResp) => void } | null = null;
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.snapshot') {
        return new Promise<SnapResp>((resolve) => { snapGate = { resolve }; });
      }
      if (req.method === 'chat.stream.resume') return { ok: true, result: { active: false, active_streams: [] } };
      return { ok: true, result: { items: [], tasks: [], convs: [] } };
    });
    vi.spyOn(chatStore, 'loadConversations').mockResolvedValue([]);
    vi.spyOn(streamStore, 'resumeActiveStreams').mockResolvedValue(0);
    const stopReconcile = startReconnectReconcile();

    const applied: number[] = [];
    const offMsg = pushRouter.onTopic(TOPICS.TOPIC_MSG, (_p, raw) => { applied.push(raw.seq ?? 0); });

    // Seed socket + cursor at boot-1 / seq 5
    rpcClient.connectPush();
    const s1 = FakeWs.instances[0]!;
    s1.onopen?.();
    s1.onmessage?.({
      data: JSON.stringify({ id: s1.lastHello().id, ok: true, result: { boot_id: 'boot-1', server_push_seq: 5, need_snapshot: false, replayed: 0 } }),
    });
    expect(rpcClient.getPushCursor()).toEqual({ bootId: 'boot-1', lastPushSeq: 5 });

    // 1. FAIL/ABORT path: post-ack REPLAY_GAP at 5 + live push 6 arrives during recovery
    const gapFailPromise = pushRouter.handleMessage({
      topic: TOPICS.TOPIC_BOT,
      seq: 0,
      gap: true,
      event: 'REPLAY_GAP',
      errorCode: BF_ERRORS.BF_PUSH_E_REPLAY_GAP,
      payload: { event: 'REPLAY_GAP', server_push_seq: 5 },
    });
    expect(rpcClient.isRecoveryPending()).toBe(true);
    s1.onmessage?.({ data: JSON.stringify({ topic: TOPICS.TOPIC_MSG, seq: 6, payload: { id: 6 } }) });
    await flushMicrotasks();
    expect(applied).toEqual([]);
    expect(rpcClient.getPushCursor()).toEqual({ bootId: 'boot-1', lastPushSeq: 5 });

    // Snapshot FAILS -> 6 is discarded, subsequent live 7 also blocked, cursor stays 5!
    snapGate!.resolve({ ok: false, error: { code: -1, name: 'GAP_ABORT', message: 'gap failed' } });
    await expect(gapFailPromise).rejects.toThrow();
    expect(rpcClient.isRecoveryPending()).toBe(true);
    s1.onmessage?.({ data: JSON.stringify({ topic: TOPICS.TOPIC_MSG, seq: 7, payload: { id: 7 } }) });
    await flushMicrotasks();
    expect(applied).toEqual([]);
    expect(rpcClient.getPushCursor()).toEqual({ bootId: 'boot-1', lastPushSeq: 5 });

    // 2. SUCCESS path on fresh socket gen: REPLAY_GAP at 5 + live 5 (stale) + live 6 arrive during recovery
    snapGate = null;
    rpcClient.reconnectNow();
    const s2 = FakeWs.instances[1]!;
    s2.onopen?.();
    s2.onmessage?.({
      data: JSON.stringify({ id: s2.lastHello().id, ok: true, result: { boot_id: 'boot-1', server_push_seq: 5, need_snapshot: false, replayed: 0 } }),
    });
    const gapOkPromise = pushRouter.handleMessage({
      topic: TOPICS.TOPIC_BOT,
      seq: 0,
      gap: true,
      event: 'REPLAY_GAP',
      errorCode: BF_ERRORS.BF_PUSH_E_REPLAY_GAP,
      payload: { event: 'REPLAY_GAP', server_push_seq: 5 },
    });
    s2.onmessage?.({ data: JSON.stringify({ topic: TOPICS.TOPIC_MSG, seq: 5, payload: { id: 5 } }) });
    s2.onmessage?.({ data: JSON.stringify({ topic: TOPICS.TOPIC_MSG, seq: 6, payload: { id: 6 } }) });
    await flushMicrotasks();
    expect(applied).toEqual([]);
    expect(rpcClient.getPushCursor().lastPushSeq).toBe(5);

    snapGate!.resolve({ ok: true, result: { projects: [{ id: 7, name: 'P7', work_dir: '/p7', manager_bot_id: 70 }], bots: [], presences: [] } });
    await gapOkPromise;
    await flushMicrotasks();
    expect(rpcClient.isRecoveryPending()).toBe(false);
    expect(applied).toEqual([6]);
    expect(rpcClient.getPushCursor()).toEqual({ bootId: 'boot-1', lastPushSeq: 6 });

    offMsg();
    stopReconcile();
  });

  it('QA R2.2 BF-833 Recovery Buffer >128 Overflow Fence: 128 control drains 0 extra snapshot; 129 overflow triggers resync on need_snapshot & REPLAY_GAP; abort pins cursor; 4th consecutive overflow latches without loop', async () => {
    (globalThis as unknown as { WebSocket: typeof WebSocket }).WebSocket = FakeWs as unknown as typeof WebSocket;
    pushRouter.start();
    workspaceStore.projects = [normalizeProject({ id: 7, name: 'P7', work_dir: '/p7', manager_bot_id: 70 })];
    routerStore.projId = 7;
    routerStore.convId = 700;
    routerStore.activePane = 'chat';

    type SnapResp = { ok: boolean; result?: Record<string, unknown>; error?: { code: number; name: string; message: string } };
    const snapGates: Array<(v: SnapResp) => void> = [];
    const okSnap = (serverPushSeq?: number): SnapResp => ({
      ok: true,
      result: {
        projects: [{ id: 7, name: 'P7', work_dir: '/p7', manager_bot_id: 70 }],
        bots: [],
        presences: [],
        ...(serverPushSeq !== undefined ? { server_push_seq: serverPushSeq } : {}),
      },
    });
    const failSnap = (name: string): SnapResp => ({ ok: false, error: { code: -1, name, message: name } });
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.snapshot') {
        return new Promise<SnapResp>((resolve) => { snapGates.push(resolve); });
      }
      if (req.method === 'chat.stream.resume') return { ok: true, result: { active: false, active_streams: [] } };
      return { ok: true, result: { items: [], tasks: [], convs: [] } };
    });
    vi.spyOn(chatStore, 'loadConversations').mockResolvedValue([]);
    vi.spyOn(streamStore, 'resumeActiveStreams').mockResolvedValue(0);
    const stopReconcile = startReconnectReconcile();

    const applied: number[] = [];
    const offMsg = pushRouter.onTopic(TOPICS.TOPIC_MSG, (_p, raw) => { applied.push(raw.seq ?? 0); });

    // (a) 128-push control during need_snapshot: drains 128/128 cleanly with 0 extra snapshot
    rpcClient.connectPush();
    const s0 = FakeWs.instances[0]!;
    s0.onopen?.();
    s0.onmessage?.({ data: JSON.stringify({ id: s0.lastHello().id, ok: true, result: { boot_id: 'boot-1', server_push_seq: 4, need_snapshot: false, replayed: 0 } }) });

    rpcClient.reconnectNow();
    const sCtrl = FakeWs.instances[1]!;
    sCtrl.onopen?.();
    sCtrl.onmessage?.({ data: JSON.stringify({ id: sCtrl.lastHello().id, ok: true, result: { boot_id: 'boot-1', server_push_seq: 2053, need_snapshot: true, replayed: 0 } }) });
    for (let seq = 2054; seq <= 2181; seq += 1) {
      sCtrl.onmessage?.({ data: JSON.stringify({ topic: TOPICS.TOPIC_MSG, seq, payload: { id: seq } }) });
    }
    expect(snapGates).toHaveLength(1);
    snapGates.shift()!(okSnap());
    await flushMicrotasks();
    expect(snapGates).toHaveLength(0);
    expect(applied).toHaveLength(128);
    expect(applied[0]).toBe(2054);
    expect(applied[127]).toBe(2181);
    expect(rpcClient.getPushCursor()).toEqual({ bootId: 'boot-1', lastPushSeq: 2181 });

    // (b1) 129-push overflow during need_snapshot (hello(4)->server=2053, live 2054..2182): follow-up resync succeeds & seq 2183 applies cleanly
    applied.length = 0;
    rpcClient.disconnectPush();
    pushRouter.resetSeqs();
    rpcClient.connectPush();
    const sSeed1 = FakeWs.instances[FakeWs.instances.length - 1]!;
    sSeed1.onopen?.();
    sSeed1.onmessage?.({ data: JSON.stringify({ id: sSeed1.lastHello().id, ok: true, result: { boot_id: 'boot-1', server_push_seq: 4, need_snapshot: false, replayed: 0 } }) });

    rpcClient.reconnectNow();
    const sRingOk = FakeWs.instances[FakeWs.instances.length - 1]!;
    sRingOk.onopen?.();
    expect(sRingOk.lastHello().params.last_push_seq).toBe(4);
    sRingOk.onmessage?.({ data: JSON.stringify({ id: sRingOk.lastHello().id, ok: true, result: { boot_id: 'boot-1', server_push_seq: 2053, need_snapshot: true, replayed: 0 } }) });
    for (let seq = 2054; seq <= 2182; seq += 1) {
      sRingOk.onmessage?.({ data: JSON.stringify({ topic: TOPICS.TOPIC_MSG, seq, payload: { id: seq } }) });
    }
    expect(snapGates).toHaveLength(1);
    snapGates.shift()!(okSnap());
    await flushMicrotasks();
    // Follow-up recoverFromReplayGap('replay_gap') must be triggered immediately while barrier stays faulted
    expect(snapGates).toHaveLength(1);
    expect(pushRouter.isBarrierFaulted()).toBe(true);
    expect(rpcClient.isRecoveryPending()).toBe(true);
    expect(applied).toEqual([]);
    // Live push 2183 arrives during follow-up snapshot -> buffered & drained once follow-up commits 2182
    sRingOk.onmessage?.({ data: JSON.stringify({ topic: TOPICS.TOPIC_MSG, seq: 2183, payload: { id: 2183 } }) });
    snapGates.shift()!(okSnap(2182));
    await flushMicrotasks();
    expect(pushRouter.isBarrierFaulted()).toBe(false);
    expect(rpcClient.isRecoveryPending()).toBe(false);
    expect(applied).toEqual([2183]);
    expect(rpcClient.getPushCursor()).toEqual({ bootId: 'boot-1', lastPushSeq: 2183 });

    // (b2) 129-push overflow during post-ack REPLAY_GAP (baseline 4, live 5..133): follow-up resync succeeds & seq 134 applies cleanly
    applied.length = 0;
    rpcClient.disconnectPush();
    pushRouter.resetSeqs();
    rpcClient.connectPush();
    const sBurstOk = FakeWs.instances[FakeWs.instances.length - 1]!;
    sBurstOk.onopen?.();
    sBurstOk.onmessage?.({ data: JSON.stringify({ id: sBurstOk.lastHello().id, ok: true, result: { boot_id: 'boot-1', server_push_seq: 4, need_snapshot: false, replayed: 0 } }) });
    const gap1 = pushRouter.handleMessage({
      topic: TOPICS.TOPIC_BOT, seq: 0, gap: true, event: 'REPLAY_GAP',
      errorCode: BF_ERRORS.BF_PUSH_E_REPLAY_GAP, payload: { event: 'REPLAY_GAP', server_push_seq: 4 },
    });
    for (let seq = 5; seq <= 133; seq += 1) {
      sBurstOk.onmessage?.({ data: JSON.stringify({ topic: TOPICS.TOPIC_MSG, seq, payload: { id: seq } }) });
    }
    expect(snapGates).toHaveLength(1);
    snapGates.shift()!(okSnap(4));
    await gap1;
    await flushMicrotasks();
    expect(snapGates).toHaveLength(1);
    expect(pushRouter.isBarrierFaulted()).toBe(true);
    expect(rpcClient.isRecoveryPending()).toBe(true);
    sBurstOk.onmessage?.({ data: JSON.stringify({ topic: TOPICS.TOPIC_MSG, seq: 134, payload: { id: 134 } }) });
    snapGates.shift()!(okSnap(133));
    await flushMicrotasks();
    expect(pushRouter.isBarrierFaulted()).toBe(false);
    expect(rpcClient.isRecoveryPending()).toBe(false);
    expect(applied).toEqual([134]);
    expect(rpcClient.getPushCursor()).toEqual({ bootId: 'boot-1', lastPushSeq: 134 });

    // (c1) 129-push overflow on need_snapshot where follow-up chat.snapshot aborts -> cursor pinned at 2053, seq 2183 blocked, next dm.hello=2053
    applied.length = 0;
    rpcClient.disconnectPush();
    pushRouter.resetSeqs();
    rpcClient.connectPush();
    const sSeed2 = FakeWs.instances[FakeWs.instances.length - 1]!;
    sSeed2.onopen?.();
    sSeed2.onmessage?.({ data: JSON.stringify({ id: sSeed2.lastHello().id, ok: true, result: { boot_id: 'boot-1', server_push_seq: 4, need_snapshot: false, replayed: 0 } }) });

    rpcClient.reconnectNow();
    const sRingFail = FakeWs.instances[FakeWs.instances.length - 1]!;
    sRingFail.onopen?.();
    sRingFail.onmessage?.({ data: JSON.stringify({ id: sRingFail.lastHello().id, ok: true, result: { boot_id: 'boot-1', server_push_seq: 2053, need_snapshot: true, replayed: 0 } }) });
    for (let seq = 2054; seq <= 2182; seq += 1) {
      sRingFail.onmessage?.({ data: JSON.stringify({ topic: TOPICS.TOPIC_MSG, seq, payload: { id: seq } }) });
    }
    snapGates.shift()!(okSnap());
    await flushMicrotasks();
    expect(snapGates).toHaveLength(1);
    snapGates.shift()!(failSnap('FOLLOWUP_RING_ABORT'));
    await flushMicrotasks();
    expect(pushRouter.isBarrierFaulted()).toBe(true);
    expect(rpcClient.isRecoveryPending()).toBe(true);
    sRingFail.onmessage?.({ data: JSON.stringify({ topic: TOPICS.TOPIC_MSG, seq: 2183, payload: { id: 2183 } }) });
    await flushMicrotasks();
    expect(applied).toEqual([]);
    expect(rpcClient.getPushCursor()).toEqual({ bootId: 'boot-1', lastPushSeq: 2053 });
    rpcClient.reconnectNow();
    const sAfterRingFail = FakeWs.instances[FakeWs.instances.length - 1]!;
    sAfterRingFail.onopen?.();
    expect(sAfterRingFail.lastHello().params.last_push_seq).toBe(2053);

    // (c2) 129-push overflow on post-ack REPLAY_GAP where follow-up chat.snapshot aborts -> cursor pinned at 4, seq 134 blocked, next dm.hello=4
    applied.length = 0;
    rpcClient.disconnectPush();
    pushRouter.resetSeqs();
    rpcClient.connectPush();
    const sBurstFail = FakeWs.instances[FakeWs.instances.length - 1]!;
    sBurstFail.onopen?.();
    sBurstFail.onmessage?.({ data: JSON.stringify({ id: sBurstFail.lastHello().id, ok: true, result: { boot_id: 'boot-1', server_push_seq: 4, need_snapshot: false, replayed: 0 } }) });
    const gapFail = pushRouter.handleMessage({
      topic: TOPICS.TOPIC_BOT, seq: 0, gap: true, event: 'REPLAY_GAP',
      errorCode: BF_ERRORS.BF_PUSH_E_REPLAY_GAP, payload: { event: 'REPLAY_GAP', server_push_seq: 4 },
    });
    for (let seq = 5; seq <= 133; seq += 1) {
      sBurstFail.onmessage?.({ data: JSON.stringify({ topic: TOPICS.TOPIC_MSG, seq, payload: { id: seq } }) });
    }
    snapGates.shift()!(okSnap(4));
    await gapFail;
    await flushMicrotasks();
    expect(snapGates).toHaveLength(1);
    snapGates.shift()!(failSnap('FOLLOWUP_GAP_ABORT'));
    await flushMicrotasks();
    expect(pushRouter.isBarrierFaulted()).toBe(true);
    expect(rpcClient.isRecoveryPending()).toBe(true);
    sBurstFail.onmessage?.({ data: JSON.stringify({ topic: TOPICS.TOPIC_MSG, seq: 134, payload: { id: 134 } }) });
    await flushMicrotasks();
    expect(applied).toEqual([]);
    expect(rpcClient.getPushCursor()).toEqual({ bootId: 'boot-1', lastPushSeq: 4 });
    rpcClient.reconnectNow();
    const sAfterBurstFail = FakeWs.instances[FakeWs.instances.length - 1]!;
    sAfterBurstFail.onopen?.();
    expect(sAfterBurstFail.lastHello().params.last_push_seq).toBe(4);

    // (d) >MAX_OVERFLOW_RESYNCS (4th consecutive overflow) latches without infinite loop and keeps cursor pinned
    applied.length = 0;
    rpcClient.disconnectPush();
    pushRouter.resetSeqs();
    rpcClient.connectPush();
    const sLatch = FakeWs.instances[FakeWs.instances.length - 1]!;
    sLatch.onopen?.();
    sLatch.onmessage?.({ data: JSON.stringify({ id: sLatch.lastHello().id, ok: true, result: { boot_id: 'boot-1', server_push_seq: 10, need_snapshot: false, replayed: 0 } }) });
    const gapLatch = pushRouter.handleMessage({
      topic: TOPICS.TOPIC_BOT, seq: 0, gap: true, event: 'REPLAY_GAP',
      errorCode: BF_ERRORS.BF_PUSH_E_REPLAY_GAP, payload: { event: 'REPLAY_GAP', server_push_seq: 10 },
    });
    // 4 consecutive 129-push overflows (initial + 3 resyncs = 4 total snapshots, 4th overflow latches!)
    let nextPush = 11;
    for (let round = 0; round < 4; round += 1) {
      for (let i = 0; i < 129; i += 1) {
        sLatch.onmessage?.({ data: JSON.stringify({ topic: TOPICS.TOPIC_MSG, seq: nextPush++, payload: { id: nextPush } }) });
      }
      expect(snapGates).toHaveLength(1);
      snapGates.shift()!(okSnap(10));
      if (round === 0) await gapLatch;
      await flushMicrotasks();
    }
    // 4th consecutive overflow MUST latch with 0 further chat.snapshot calls!
    expect(snapGates).toHaveLength(0);
    expect(pushRouter.isBarrierFaulted()).toBe(true);
    expect(rpcClient.isRecoveryPending()).toBe(true);
    sLatch.onmessage?.({ data: JSON.stringify({ topic: TOPICS.TOPIC_MSG, seq: nextPush++, payload: { id: nextPush } }) });
    await flushMicrotasks();
    expect(applied).toEqual([]);
    expect(rpcClient.getPushCursor()).toEqual({ bootId: 'boot-1', lastPushSeq: 10 });

    offMsg();
    stopReconcile();
  });
});

// @vitest-environment jsdom
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { VOICE_ERR_EMPTY } from '@botflow/core/state/voice';
import { clientDiagRing } from '../lib/client_diag_ring';
import { VoiceSessionController } from '../bindings/actions/voice_rpc_actions';
import { rpcClient } from '../rpc/client';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { streamStore } from '../bindings/stream.svelte';
import { mockRpcTransport } from './test_harness';

class FakeWebSocket {
  static CONNECTING = 0;
  static OPEN = 1;
  static CLOSING = 2;
  static CLOSED = 3;
  static instances: FakeWebSocket[] = [];

  readyState = FakeWebSocket.CONNECTING;
  onopen: (() => void) | null = null;
  onmessage: ((ev: { data: string }) => void) | null = null;
  onclose: ((ev: { code: number }) => void) | null = null;
  onerror: (() => void) | null = null;
  sent: string[] = [];

  constructor(_url: string) {
    FakeWebSocket.instances.push(this);
  }

  send(data: string): void {
    this.sent.push(data);
  }

  close(): void {
    this.readyState = FakeWebSocket.CLOSED;
  }

  triggerOpen(): void {
    this.readyState = FakeWebSocket.OPEN;
    this.onopen?.();
  }

  triggerMessage(obj: Record<string, unknown>): void {
    this.onmessage?.({ data: JSON.stringify(obj) });
  }

  triggerClose(code = 1006): void {
    this.readyState = FakeWebSocket.CLOSED;
    this.onclose?.({ code });
  }
}

describe('Wave-3 W3-FE-B (BF-681): Desktop & iPad clientDiagRing 3-Tier Pruning', () => {
  const origWebSocket = globalThis.WebSocket;

  beforeEach(() => {
    clientDiagRing.reset();
    pushRouter.resetSeqs();
    FakeWebSocket.instances = [];
    rpcClient.disconnectPush();
    streamStore.resetForHostSwitch();
    vi.restoreAllMocks();
  });

  afterEach(() => {
    vi.useRealTimers();
    rpcClient.disconnectPush();
    mockRpcTransport(null);
    globalThis.WebSocket = origWebSocket;
  });

  it('prunes all 6 Tier-2 happy-path INFO events (SEG_CUT, TRANSCRIBE_OK, WS_OPEN, WS_RECONNECT_SCHED, RESUME_HIT, RESUME_MISS)', async () => {
    mockRpcTransport(async (req) => {
      if (req.method === 'voice.session.start') {
        return { ok: true, result: { ok: true, session_id: 6811, mode: 'desktop_mic', state: 'rec', effective_device: 'Mic' } };
      }
      if (req.method === 'voice.session.stop') {
        return { ok: true, result: { ok: true, session_id: 6811, state: 'asr' } };
      }
      if (req.method === 'chat.stream.resume') {
        const body = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: { conv_id?: number } };
        if (body.params?.conv_id === 101) {
          return {
            ok: true,
            result: {
              active: true,
              active_streams: [{ conv_id: 101, turn_id: 11, bot_id: 5, active: true, phase: 'thinking' }],
            },
          };
        }
        return { ok: true, result: { active: false, active_streams: [] } };
      }
      return { ok: true, result: {} };
    });

    // 1-2) S6 voice session happy path (rec -> asr -> idle final_text): SEG_CUT & TRANSCRIBE_OK pruned
    const delivered: string[] = [];
    const ctrl = new VoiceSessionController({
      onDeliver: (_cid, text) => delivered.push(text),
    });
    await ctrl.start({ convId: 101 });
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      seq: 1,
      payload: { session_id: 6811, conv_id: 101, state: 'rec', level: 45, speech_active: true, seg_seq: 0, warn_code: 0, err_code: 0 },
    });
    await ctrl.stop();
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      seq: 2,
      payload: { session_id: 6811, conv_id: 101, state: 'idle', level: 0, speech_active: false, seg_seq: 1, final_text: 'hello', warn_code: 0, err_code: 0 },
    });
    expect(delivered).toEqual(['hello']);

    // 3) stream_visibility RESUME_HIT & RESUME_MISS pruned
    expect(await streamStore.resumeActiveStreams(101)).toBeGreaterThanOrEqual(1);
    expect(await streamStore.resumeActiveStreams(102)).toBe(0);

    // 4) rpc/client WS_OPEN & WS_RECONNECT_SCHED pruned (while WS_HELLO_OK survives)
    (globalThis as unknown as { WebSocket: unknown }).WebSocket = FakeWebSocket;
    rpcClient.connectPush();
    const ws = FakeWebSocket.instances[0]!;
    ws.triggerOpen();
    const helloFrame = JSON.parse(ws.sent[0]!) as { id: number };
    ws.triggerMessage({ id: helloFrame.id, ok: true });
    ws.triggerClose(1006);

    const report = clientDiagRing.formatTextReport({ client: 'desktop', conn: 'connected' });
    expect(report).not.toContain('SEG_CUT');
    expect(report).not.toContain('TRANSCRIBE_OK');
    expect(report).not.toContain('WS_OPEN');
    expect(report).not.toContain('WS_RECONNECT_SCHED');
    expect(report).not.toContain('RESUME_HIT');
    expect(report).not.toContain('RESUME_MISS');
    // Milestone WS_HELLO_OK & Tier-1 WS_CLOSE remain preserved
    expect(report).toContain('%%01CLI_WS/6/WS_HELLO_OK(l):');
    expect(report).toContain('%%01CLI_WS/4/WS_CLOSE(l):');
  });

  it('coalesces repeated WS_CLOSE within 60s window: first hit emits immediately, retries increment totalSuppressed>0 and flush suppressed=N', () => {
    vi.useFakeTimers();
    const t0 = 1_700_100_000_000;
    vi.setSystemTime(t0);
    (globalThis as unknown as { WebSocket: unknown }).WebSocket = FakeWebSocket;

    // Repeated reconnect close loop within 60s (reconnectNow resets reconnectAttempt=0 cleanly)
    rpcClient.reconnectNow();
    const ws1 = FakeWebSocket.instances[0]!;
    ws1.triggerClose(1006);
    // First WS_CLOSE emits immediately
    expect(clientDiagRing.snapshot(false).filter((e) => e.ev === 'WS_CLOSE')).toHaveLength(1);
    expect(clientDiagRing.getStats().suppressed).toBe(0);

    // Trigger 4 more disconnects inside the 60s window using upper bounds for BF-833 ±20% jittered backoff
    // ([500, 1500, 4000, 10000] * 1.2 -> [650, 1900, 5000, 12500] = 20.05s < 60s) so all 4 retries fire deterministically
    for (const stepMs of [650, 1_900, 5_000, 12_500]) {
      vi.advanceTimersByTime(stepMs);
      const latest = FakeWebSocket.instances[FakeWebSocket.instances.length - 1]!;
      latest.triggerClose(1006);
    }

    const stats = clientDiagRing.getStats();
    expect(stats.suppressed).toBe(4);
    expect(stats.count).toBe(1);

    const report = clientDiagRing.formatTextReport({ client: 'desktop', conn: 'reconnecting', nowMs: t0 + 30_000 });
    expect(report).toContain('%%01CLI_WS/4/WS_CLOSE(l):');
    expect(report).toContain('suppressed=4');

    // After 60s window expires, next WS_CLOSE emits a new slot immediately
    vi.advanceTimersByTime(61_000);
    clientDiagRing.record('CLI_WS', 4, 'WS_CLOSE', { code: 1006, attempt: 9 }, { coalesceKey: 'ws_close', nowMs: Date.now() });
    const afterWindow = clientDiagRing.snapshot(false).filter((e) => e.ev === 'WS_CLOSE');
    expect(afterWindow.length).toBeGreaterThanOrEqual(2);
  });

  it('preserves all Tier-1 fault anchors (TRANSCRIBE_FAIL, PROXY_FAILOVER, RESUME_FAIL, WS_AUTH_REJECT, WS_HELLO_TIMEOUT, SEG_DROP)', async () => {
    vi.useFakeTimers();
    let nextSid = 6820;
    mockRpcTransport(async (req) => {
      if (req.method === 'voice.session.start') {
        nextSid += 1;
        return { ok: true, result: { ok: true, session_id: nextSid, mode: 'desktop_mic', state: 'rec', effective_device: 'Mic' } };
      }
      if (req.method === 'chat.stream.resume') {
        return { ok: false, error: { code: -1, name: 'RESUME_ERR', message: 'boom' } };
      }
      return { ok: true, result: {} };
    });

    // TRANSCRIBE_FAIL, PROXY_FAILOVER, and SEG_DROP via S6 TOPIC_VOICE push channel
    const ctrl = new VoiceSessionController({});
    await ctrl.start({ convId: 303 });
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      seq: 1,
      payload: {
        session_id: nextSid,
        conv_id: 303,
        state: 'idle',
        level: 0,
        speech_active: false,
        seg_seq: 1,
        final_text: 'ok',
        warn_code: 0,
        err_code: 0,
        executed_on_device_id: 'dev_win',
        failover_used: true,
        failover_from_device_id: 'dev_mac',
      },
    });
    await ctrl.start({ convId: 303 });
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      seq: 2,
      payload: {
        session_id: nextSid,
        conv_id: 303,
        state: 'error',
        level: 0,
        speech_active: false,
        seg_seq: 2,
        warn_code: 0,
        err_code: -206001,
        err_msg: 'asr_failed',
      },
    });
    await ctrl.start({ convId: 303 });
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      seq: 3,
      payload: {
        session_id: nextSid,
        conv_id: 303,
        state: 'idle',
        level: 0,
        speech_active: false,
        seg_seq: 3,
        warn_code: 'EMPTY_SILENT',
        err_code: VOICE_ERR_EMPTY,
      },
    });
    await streamStore.resumeActiveStreams(303);

    // WS_AUTH_REJECT & WS_HELLO_TIMEOUT
    (globalThis as unknown as { WebSocket: unknown }).WebSocket = FakeWebSocket;
    rpcClient.connectPush();
    const ws1 = FakeWebSocket.instances[0]!;
    ws1.triggerOpen();
    const hello1 = JSON.parse(ws1.sent[0]!) as { id: number };
    ws1.triggerMessage({ id: hello1.id, ok: false });

    rpcClient.reconnectNow();
    const ws2 = FakeWebSocket.instances[FakeWebSocket.instances.length - 1]!;
    ws2.triggerOpen();
    vi.advanceTimersByTime(15_000);

    const report = clientDiagRing.formatTextReport({ client: 'desktop', conn: 'reconnecting' });
    expect(report).toContain('%%01CLI_ASR/3/TRANSCRIBE_FAIL(l):');
    expect(report).toContain('%%01CLI_ASR/4/PROXY_FAILOVER(l):');
    expect(report).toContain('%%01CLI_ASR/4/SEG_DROP(l):');
    expect(report).toContain('%%01CLI_STRM/3/RESUME_FAIL(l):');
    expect(report).toContain('%%01CLI_WS/4/WS_AUTH_REJECT(l):');
    expect(report).toContain('%%01CLI_WS/4/WS_HELLO_TIMEOUT(l):');
  });
});

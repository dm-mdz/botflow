import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import {
  ALLOWED_DIAG_KEYS,
  clientDiagRing,
  DIAG_RING_CAPACITY,
  formatDiagEntry,
} from '../lib/client_diag_ring';
import { copyTextToClipboard } from '../lib/clipboard';
import { reportActiveWorkStall, startFrameJankObserver } from '../lib/frame_jank_observer';
import { subscribeVoiceStatePush } from '../bindings/actions/voice_rpc_actions';
import { rpcClient } from '../rpc/client';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { streamStore } from '../bindings/stream.svelte';
import ClientDiagCard from '../components/settings/settings/ClientDiagCard.svelte';
import PrefsSettingsPane from '../components/settings/settings/PrefsSettingsPane.svelte';
import { mockRpcTransport } from './test_harness';

describe('BF-658: Desktop & iPad 200-Entry RAM Diagnostic Ring, Anchors & Export Card', () => {
  beforeEach(() => {
    clientDiagRing.reset();
    vi.restoreAllMocks();
  });

  afterEach(() => {
    vi.useRealTimers();
    delete (window as unknown as { bfHost?: unknown }).bfHost;
  });

  it('FE-DIAG-T1: 200-entry ring overwrites FIFO preserving ascending order with ZERO browser storage writes', () => {
    const lsSpy = vi.spyOn(Storage.prototype, 'setItem');
    for (let i = 1; i <= 250; i += 1) {
      clientDiagRing.record('CLI_WS', 6, 'WS_OPEN', { attempt: i }, { nowMs: 1_700_000_000_000 + i });
    }
    const entries = clientDiagRing.snapshot();
    const stats = clientDiagRing.getStats();

    expect(entries).toHaveLength(DIAG_RING_CAPACITY);
    expect(entries[0]!.fields.attempt).toBe(51);
    expect(entries[199]!.fields.attempt).toBe(250);
    expect(stats.recorded).toBe(250);
    expect(stats.evicted).toBe(50);
    expect(lsSpy).toHaveBeenCalledTimes(0);
  });

  it('FE-DIAG-T2: 5s anti-storm coalescing compresses 50 FRAME_SLOW spikes to 1 slot + lazy summary without washing out prior WS_CLOSE/REPLAY_GAP', () => {
    const base = 1_700_000_100_000;
    clientDiagRing.record('CLI_WS', 4, 'WS_CLOSE', { code: 1006, attempt: 1 }, { nowMs: base });
    clientDiagRing.record('CLI_PUSH', 4, 'REPLAY_GAP', { topic: 1, seq: 99, rc: -206001 }, { nowMs: base + 10 });

    for (let i = 0; i < 50; i += 1) {
      reportActiveWorkStall('stream_flush', 52 + i * 2.6, base + 100 + i * 50);
    }
    // Before flush, only 3 slots consumed (WS_CLOSE, REPLAY_GAP, first FRAME_SLOW)
    expect(clientDiagRing.getStats().count).toBe(3);
    expect(clientDiagRing.getStats().suppressed).toBe(49);

    const report = clientDiagRing.formatTextReport({ client: 'ipad', conn: 'connected', nowMs: base + 6000 });
    expect(report).toContain('%%01CLI_WS/4/WS_CLOSE(l): code=1006 attempt=1');
    expect(report).toContain('%%01CLI_PUSH/4/REPLAY_GAP(l): topic=1 seq=99 rc=-206001');
    expect(report).toContain('suppressed=49');
    expect(report).toContain('max_ms=179');
  });

  it('FE-DIAG-T3: strict 38-key allowlist + regex redaction leaks ZERO secrets, tokens, user content, base64 audio, or query URLs', () => {
    expect(ALLOWED_DIAG_KEYS.size).toBe(38);
    expect(ALLOWED_DIAG_KEYS.has('max_build_ms')).toBe(true);
    expect(ALLOWED_DIAG_KEYS.has('max_raster_ms')).toBe(true);

    const fakeBearerSecret = ['sk', '1234567890abcdef'].join('-');
    clientDiagRing.record('CLI_WS', 3, 'RPC_FAIL', {
      method: 'chat.send',
      rc: -1,
      reason: `Bearer ${fakeBearerSecret}`,
      err_name: 'https://core.local/rpc?token=supersecret',
      src: 'QUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFB',
      // Forbidden keys MUST be silently dropped
      token: 'secret_tok',
      auth: 'Bearer hidden',
      api_key: 'sk-should-drop',
      text: 'private user chat content',
      audio_b64: 'AAAA',
      content: 'confidential prompt',
    });

    const report = clientDiagRing.formatTextReport({ client: 'desktop', conn: 'connected' });
    expect(report).toContain('reason=[REDACTED]');
    expect(report).toContain('err_name=[REDACTED]');
    expect(report).toContain('src=[REDACTED]');
    expect(report).not.toContain(fakeBearerSecret);
    expect(report).not.toContain('supersecret');
    expect(report).not.toContain('secret_tok');
    expect(report).not.toContain('private user chat content');
    expect(report).not.toContain('confidential prompt');
    expect(report).not.toContain('audio_b64');
  });

  it('FE-DIAG-T4: all 6 anchor modules record %%01 lines on fault/transition while normal <50ms work & 60s idle record ZERO entries', async () => {
    // Normal <50ms work records 0 entries
    for (let i = 0; i < 1000; i += 1) {
      reportActiveWorkStall('stream_flush', 12);
      reportActiveWorkStall('push_dispatch', 8);
    }
    expect(clientDiagRing.getStats().count).toBe(0);

    // 1) pushRouter REPLAY_GAP + SNAPSHOT_RECOVER
    let resumeAttempt = 0;
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.snapshot') return { ok: true, result: { projects: [] } };
      if (req.method === 'chat.stream.resume') {
        resumeAttempt += 1;
        if (resumeAttempt === 1) {
          return { ok: true, result: { active: false, active_streams: [] } };
        }
        return { ok: false, error: { code: -1, name: 'RESUME_ERR', message: 'stream resume failed' } };
      }
      if (req.method === 'voice.asr.transcribe') {
        return {
          ok: true,
          result: {
            ok: true,
            text: 'SECRET_VOICE_TRANSCRIPT_MUST_NOT_LOG',
            latency_ms: 420,
            executed_on_device_id: 'dev_win',
            failover_used: true,
            failover_from_device_id: 'dev_mac',
          },
        };
      }
      if (req.method === 'sec.todo.list') {
        return { ok: false, error: { code: -100008, name: 'DM_PERM', message: 'raw secret detail' } };
      }
      return { ok: true, result: {} };
    });

    await pushRouter.handleMessage({ topic: TOPICS.TOPIC_MSG, gap: true, seq: 15, payload: {} });

    // 2) streamStore resumeActiveStreams: happy-path miss pruned (BF-681), failure records Tier-1 RESUME_FAIL
    await streamStore.resumeActiveStreams(77);
    await streamStore.resumeActiveStreams(78);

    // 3) rpcClient RPC_FAIL (never leaks raw error message)
    await expect(rpcClient.call('sec.todo.list', {})).rejects.toThrow();

    // 4) BF-867 voice state push PROXY_FAILOVER (zero transcript leak)
    let seenFinal = '';
    const offVoice = subscribeVoiceStatePush((p) => {
      seenFinal = p.final_text;
    });
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_VOICE,
      payload: {
        session_id: 1,
        conv_id: 77,
        state: 'idle',
        level: 0,
        speech_active: false,
        seg_seq: 1,
        final_text: 'SECRET_VOICE_TRANSCRIPT_MUST_NOT_LOG',
        warn_code: 0,
        err_code: 0,
        executed_on_device_id: 'dev_win',
        failover_used: true,
        failover_from_device_id: 'dev_mac',
      },
    });
    offVoice();
    expect(seenFinal).toBe('SECRET_VOICE_TRANSCRIPT_MUST_NOT_LOG');

    // 5) PerformanceObserver('longtask') injection -> CLI_JANK/4/FRAME_SLOW
    const obsRef: { cb: ((list: { getEntries: () => Array<{ duration: number }> }) => void) | null } = { cb: null };
    const OrigPO = globalThis.PerformanceObserver;
    class FakePO {
      static supportedEntryTypes = ['longtask'];
      constructor(cb: (list: { getEntries: () => Array<{ duration: number }> }) => void) {
        obsRef.cb = cb;
      }
      observe(): void {}
      disconnect(): void {}
    }
    (globalThis as unknown as { PerformanceObserver: unknown }).PerformanceObserver = FakePO;
    const stopObs = startFrameJankObserver();
    obsRef.cb?.({ getEntries: () => [{ duration: 18 }, { duration: 76 }] });
    stopObs();
    (globalThis as unknown as { PerformanceObserver: unknown }).PerformanceObserver = OrigPO;

    const report = clientDiagRing.formatTextReport({ client: 'desktop', conn: 'connected' });
    expect(report).toContain('%%01CLI_PUSH/4/REPLAY_GAP(l):');
    expect(report).toContain('%%01CLI_PUSH/6/SNAPSHOT_RECOVER(l):');
    expect(report).toContain('%%01CLI_STRM/3/RESUME_FAIL(l):');
    expect(report).not.toContain('RESUME_MISS');
    expect(report).not.toContain('RESUME_HIT');
    expect(report).toContain('%%01CLI_WS/3/RPC_FAIL(l):');
    expect(report).not.toContain('TRANSCRIBE_OK');
    expect(report).toContain('%%01CLI_ASR/4/PROXY_FAILOVER(l):');
    expect(report).toContain('%%01CLI_JANK/4/FRAME_SLOW(l): src=longtask ms=76');
    expect(report).not.toContain('SECRET_VOICE_TRANSCRIPT_MUST_NOT_LOG');
    expect(report).not.toContain('raw secret detail');

    // 60s idle fake timers produce 0 new entries (zero background polling)
    const countBeforeIdle = clientDiagRing.getStats().count;
    vi.useFakeTimers();
    vi.advanceTimersByTime(60_000);
    expect(clientDiagRing.getStats().count).toBe(countBeforeIdle);
  });

  it('FE-DIAG-T5: clipboard.ts iOS fallback, ClientDiagCard Desktop Blob vs iPad clipboard export, manual copy box on false, and PrefsSettingsPane mount', async () => {
    // 1) clipboard.ts calls setSelectionRange(0, text.length) when navigator.clipboard unavailable
    const origClip = Object.getOwnPropertyDescriptor(navigator, 'clipboard');
    Object.defineProperty(navigator, 'clipboard', { value: undefined, configurable: true });
    const execSpy = vi.fn(() => true);
    (document as unknown as { execCommand: (cmd: string) => boolean }).execCommand = execSpy;
    const selRangeSpy = vi.spyOn(HTMLTextAreaElement.prototype, 'setSelectionRange');
    const copiedOk = await copyTextToClipboard('diag-line');
    expect(copiedOk).toBe(true);
    expect(selRangeSpy).toHaveBeenCalledWith(0, 'diag-line'.length);
    if (origClip) Object.defineProperty(navigator, 'clipboard', origClip);

    // 2) ClientDiagCard default collapsed, shows manual textarea when copy returns false
    clientDiagRing.record('CLI_WS', 6, 'WS_OPEN', { is_reconnect: 0, attempt: 0, control_only: 0 });
    Object.defineProperty(navigator, 'clipboard', { value: undefined, configurable: true });
    (document as unknown as { execCommand: (cmd: string) => boolean }).execCommand = vi.fn(() => false);

    const view = render(ClientDiagCard);
    const details = view.container.querySelector('details') as HTMLDetailsElement;
    expect(details.open).toBe(false);
    await fireEvent.click(screen.getByTestId('diag-copy-btn'));
    await waitFor(() => {
      const manualBox = screen.getByTestId('diag-manual-copy-box') as HTMLTextAreaElement;
      expect(manualBox.value).toContain('%%01CLI_WS/6/WS_OPEN(l):');
    });

    // 3) Desktop export uses Blob + deferred 1000ms URL.revokeObjectURL
    vi.useFakeTimers();
    const origCreateUrl = URL.createObjectURL;
    const origRevokeUrl = URL.revokeObjectURL;
    const createUrlSpy = vi.fn(() => 'blob:mock-diag');
    const revokeUrlSpy = vi.fn();
    Object.defineProperty(URL, 'createObjectURL', { value: createUrlSpy, configurable: true, writable: true });
    Object.defineProperty(URL, 'revokeObjectURL', { value: revokeUrlSpy, configurable: true, writable: true });
    const anchorClickSpy = vi.spyOn(HTMLAnchorElement.prototype, 'click').mockImplementation(() => {});
    await fireEvent.click(screen.getByTestId('diag-export-btn'));
    expect(createUrlSpy).toHaveBeenCalledTimes(1);
    expect(anchorClickSpy).toHaveBeenCalledTimes(1);
    expect(revokeUrlSpy).not.toHaveBeenCalled();
    vi.advanceTimersByTime(1000);
    expect(revokeUrlSpy).toHaveBeenCalledWith('blob:mock-diag');
    vi.useRealTimers();

    // 4) iPad (isControlOnly=true) export routes to clipboard without <a download> / Blob
    (window as unknown as { bfHost?: unknown }).bfHost = { isControlOnly: true, hostPlatform: 'ipad' };
    createUrlSpy.mockClear();
    anchorClickSpy.mockClear();
    (document as unknown as { execCommand: (cmd: string) => boolean }).execCommand = vi.fn(() => true);
    await fireEvent.click(screen.getByTestId('diag-export-btn'));
    expect(createUrlSpy).not.toHaveBeenCalled();
    expect(anchorClickSpy).not.toHaveBeenCalled();

    Object.defineProperty(URL, 'createObjectURL', { value: origCreateUrl, configurable: true, writable: true });
    Object.defineProperty(URL, 'revokeObjectURL', { value: origRevokeUrl, configurable: true, writable: true });

    // 5) Clear resets ring to 0/200
    await fireEvent.click(screen.getByTestId('diag-clear-btn'));
    expect(clientDiagRing.getStats().count).toBe(0);
    expect(screen.getByTestId('diag-count-hint').textContent).toContain('0/200');
    view.unmount();

    // 6) PrefsSettingsPane mounts ClientDiagCard cleanly
    delete (window as unknown as { bfHost?: unknown }).bfHost;
    const prefsView = render(PrefsSettingsPane);
    expect(screen.getByTestId('client-diag-card')).toBeTruthy();
    expect(formatDiagEntry({ tsMs: 0, mod: 'CLI_WS', lvl: 6, ev: 'WS_OPEN', fields: {} })).toContain('%%01CLI_WS/6/WS_OPEN(l):');
    prefsView.unmount();

    if (origClip) Object.defineProperty(navigator, 'clipboard', origClip);
  });

  it('FE-DIAG-T5b: clicking <summary> first expand immediately renders %%01 entries (fixes Svelte 5 ontoggle-before-bind:open race, #32765)', async () => {
    clientDiagRing.record('CLI_WS', 6, 'WS_OPEN', { is_reconnect: 0, attempt: 0, control_only: 0 });
    clientDiagRing.record('CLI_PUSH', 4, 'REPLAY_GAP', { topic: 1, seq: 42, rc: -206001 });

    const view = render(ClientDiagCard);
    const details = view.container.querySelector('details') as HTMLDetailsElement;
    const summary = view.container.querySelector('summary') as HTMLElement;
    expect(details.open).toBe(false);
    expect(screen.getByTestId('diag-count-hint').textContent).toContain('2/200');

    // Simulate real browser first-expand: <summary> click flips details.open=true and fires toggle before Svelte bind:open syncs.
    await fireEvent.click(summary);
    if (!details.open) details.open = true;
    await fireEvent(details, new Event('toggle'));

    await waitFor(() => {
      expect(details.open).toBe(true);
      const preview = screen.getByTestId('diag-preview');
      expect(preview.textContent).toContain('%%01CLI_WS/6/WS_OPEN(l):');
      expect(preview.textContent).toContain('%%01CLI_PUSH/4/REPLAY_GAP(l):');
    });
    expect(screen.queryByText('暂无诊断记录')).toBeNull();
    view.unmount();
  });
});

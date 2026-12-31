import { EventEmitter } from 'node:events';
import { describe, expect, it, vi } from 'vitest';
import { MacOsAsrHost } from '../common/macos-asr-host.js';
import { IPC_CHANNELS, registerIpcHandlers } from '../common/ipc-bridge.js';
import { createPreloadApi } from '../common/preload.js';
import type { CoreChildLike } from '../common/core-supervisor.js';

function makeFakeHelperChild() {
  const stdout = new EventEmitter() as EventEmitter & { resume: () => void };
  const stderr = new EventEmitter() as EventEmitter & { resume: () => void };
  stdout.resume = vi.fn();
  stderr.resume = vi.fn();
  const written: string[] = [];
  let killed = false;
  const emitter = new EventEmitter();
  const proc = Object.assign(emitter, {
    pid: 42424,
    stdout: stdout as unknown as CoreChildLike['stdout'],
    stderr: stderr as unknown as CoreChildLike['stderr'],
    stdin: {
      write: (s: string) => {
        written.push(s);
        return true;
      },
    } as unknown as CoreChildLike['stdin'],
    kill: vi.fn(() => {
      killed = true;
      queueMicrotask(() => emitter.emit('exit', 0, null));
      return true;
    }),
  }) as unknown as CoreChildLike;
  return {
    child: proc,
    written,
    emitStdout: (obj: Record<string, unknown>) => stdout.emit('data', `${JSON.stringify(obj)}\n`),
    isKilled: () => killed,
  };
}

describe('T4-ISS-14 MacOsAsrHost + Desktop IPC/Preload Seam', () => {
  it('returns UNSUPPORTED_PLATFORM on win32 and linux with zero child spawn', async () => {
    const spawnSpy = vi.fn();
    for (const plat of ['win32', 'linux'] as const) {
      const host = new MacOsAsrHost({ resourcesDir: '/nonexistent', platform: plat, spawnFn: spawnSpy });
      const probe = await host.probe();
      expect(probe).toEqual({
        supported: false,
        engine: 'none',
        platform: plat === 'win32' ? 'win' : 'linux',
        supportsStreamingPartial: false,
        supportsOffline: false,
        reason: 'UNSUPPORTED_PLATFORM',
      });
      const started = await host.start({ locale: 'zh-CN' });
      expect(started).toEqual({ ok: false, code: 'UNAVAILABLE', error: 'UNSUPPORTED_PLATFORM' });
      expect(await host.stop()).toEqual({ ok: true });
      expect(await host.cancel()).toEqual({ ok: true });
    }
    expect(spawnSpy).not.toHaveBeenCalled();
  });

  it('returns HELPER_MISSING on darwin when bundled binary is absent', async () => {
    const host = new MacOsAsrHost({ resourcesDir: '/nonexistent_botflow_res_dir', platform: 'darwin' });
    const probe = await host.probe();
    expect(probe.supported).toBe(false);
    expect(probe.platform).toBe('macos');
    expect(probe.reason).toBe('HELPER_MISSING');
    const started = await host.start({ locale: 'zh-CN' });
    expect(started).toEqual({ ok: false, code: 'UNAVAILABLE', error: 'HELPER_MISSING' });
  });

  it('lazy-spawns helper on darwin for probe/start, streams partial+final+level NDJSON, and reaps on stop', async () => {
    const events: Record<string, unknown>[] = [];
    const probeProc = makeFakeHelperChild();
    const runProc = makeFakeHelperChild();
    const spawnQueue = [probeProc.child, runProc.child];
    const spawnFn = vi.fn(() => spawnQueue.shift()!);

    const host = new MacOsAsrHost({
      resourcesDir: '/app/Resources',
      platform: 'darwin',
      spawnFn,
      onEvent: (ev) => events.push(ev),
    });

    const probePromise = host.probe();
    probeProc.emitStdout({
      type: 'probe',
      ok: true,
      supported: true,
      engine: 'apple_speech_analyzer',
      supportsStreamingPartial: true,
      supportsOffline: true,
    });
    const probeRes = await probePromise;
    expect(probeRes).toMatchObject({
      supported: true,
      engine: 'apple_speech_analyzer',
      platform: 'macos',
      supportsStreamingPartial: true,
      supportsOffline: true,
    });
    expect(probeProc.isKilled()).toBe(true);

    const startPromise = host.start({ sessionId: 'sess_1', locale: 'zh-CN', preferOffline: true });
    runProc.emitStdout({ type: 'start', ok: true, sessionId: 'sess_1', engine: 'apple_speech_analyzer' });
    const startRes = await startPromise;
    expect(startRes).toEqual({ ok: true, sessionId: 'sess_1', engine: 'apple_speech_analyzer' });
    expect(JSON.parse(runProc.written[0]!)).toMatchObject({ cmd: 'start', sessionId: 'sess_1', locale: 'zh-CN', preferOffline: true });

    runProc.emitStdout({ type: 'event', sessionId: 'sess_1', kind: 'level', seq: 1, level: 0.42, speechActive: true });
    runProc.emitStdout({ type: 'event', sessionId: 'sess_1', kind: 'partial', seq: 2, utteranceId: 'u1', text: '今天天气' });
    runProc.emitStdout({ type: 'event', sessionId: 'sess_1', kind: 'final', seq: 3, utteranceId: 'u1', text: '今天天气真不错。' });
    expect(events).toHaveLength(3);
    expect(events[1]).toMatchObject({ kind: 'partial', text: '今天天气' });
    expect(events[2]).toMatchObject({ kind: 'final', text: '今天天气真不错。' });

    expect(await host.stop('sess_1')).toEqual({ ok: true });
    expect(JSON.parse(runProc.written[1]!)).toMatchObject({ cmd: 'stop', sessionId: 'sess_1' });
    expect(runProc.isKilled()).toBe(true);
    expect(spawnFn).toHaveBeenCalledTimes(2);
  });

  it('enforces main-window checkMain gate on bf:asr:* IPC channels and wires preload onAsrEvent', async () => {
    const ipcMap = new Map<string, (ev: unknown, ...a: unknown[]) => unknown>();
    const mainSender = { id: 1 };
    const guestSender = { id: 2 };
    registerIpcHandlers(
      { handle: (ch, fn) => { ipcMap.set(ch, fn); } },
      {
        openFileDialog: async () => [],
        openDirDialog: async () => null,
        openPathSafe: async () => ({ ok: true }),
        getStorageDirInfo: async () => ({ currentDir: '/tmp', defaultDir: '/tmp', isCustom: false }),
        setStorageDirPref: async () => ({ ok: true, needsRestart: false }),
        setZoomFactor: async () => {},
        setMinimizeToTray: async () => {},
        browserViewCaptureAndHide: async () => null,
        browserViewShowAndSyncBounds: async () => {},
        browserViewNavigate: async () => ({ ok: true }),
        browserViewAutofill: async () => ({ filled: 0 }),
        browserViewDestroy: async () => {},
        pluginList: async () => [],
        pluginEnable: async () => ({ ok: true }),
        pluginLaunch: async () => ({}),
        pluginStop: async () => {},
        windowChromeAction: async () => {},
        getWindowChromeStyle: () => 'mac',
        isMainSender: (s) => s === mainSender,
        asrProbe: async () => ({ supported: true, engine: 'apple_sf_speech', platform: 'macos', supportsStreamingPartial: true, supportsOffline: true }),
        asrStart: async () => ({ ok: true, sessionId: 's2', engine: 'apple_sf_speech' }),
        asrStop: async () => ({ ok: true }),
        asrCancel: async () => ({ ok: true }),
      },
    );

    expect(await ipcMap.get(IPC_CHANNELS.asrProbe)?.({ sender: guestSender })).toMatchObject({ ok: false, code: 'DM_PERM' });
    expect(await ipcMap.get(IPC_CHANNELS.asrStart)?.({ sender: guestSender }, {})).toMatchObject({ ok: false, code: 'DM_PERM' });
    expect(await ipcMap.get(IPC_CHANNELS.asrProbe)?.({ sender: mainSender })).toMatchObject({ supported: true, engine: 'apple_sf_speech' });

    const listeners = new Map<string, Array<(_e: unknown, ...a: unknown[]) => void>>();
    const preload = createPreloadApi(
      {
        invoke: async (ch, ...a) => ipcMap.get(ch)?.({ sender: mainSender }, ...a),
        on: (ch, fn) => { listeners.set(ch, [...(listeners.get(ch) ?? []), fn]); },
        removeListener: (ch, fn) => { listeners.set(ch, (listeners.get(ch) ?? []).filter((f) => f !== fn)); },
      },
      { windowChromeStyle: 'mac', apiBaseUrl: 'http://127.0.0.1:41689', wsUrl: 'ws://127.0.0.1:41689/ws', authToken: 't', isMainWindow: true },
    );

    const got: Record<string, unknown>[] = [];
    const unsub = preload.onAsrEvent((ev) => got.push(ev));
    for (const fn of listeners.get('bf:asr:event') ?? []) fn({}, { sessionId: 's2', kind: 'partial', seq: 1, text: '你好' });
    expect(got).toEqual([{ sessionId: 's2', kind: 'partial', seq: 1, text: '你好' }]);
    unsub();
    expect(listeners.get('bf:asr:event')).toHaveLength(0);
  });
});

import { EventEmitter } from 'node:events';
import { describe, expect, it, vi } from 'vitest';
import {
  CORE_EXIT_ACCOUNT_SWITCH,
  CORE_VAULT_KEK_ENV,
  CRASH_BREAKER_LIMIT,
  CoreSupervisor,
  type CoreChildLike,
  type CoreRuntimeState,
} from '../common/core-supervisor.js';

interface SpawnRec {
  args: string[];
  envSnapshot: NodeJS.ProcessEnv;
  liveEnvRef: NodeJS.ProcessEnv;
  ev: EventEmitter;
}

function makeSpawnHarness() {
  const spawns: SpawnRec[] = [];
  const spawnFn = (_cmd: string, args: string[], opts: { env: NodeJS.ProcessEnv }): CoreChildLike => {
    const ev = new EventEmitter();
    spawns.push({ args: [...args], envSnapshot: { ...opts.env }, liveEnvRef: opts.env, ev });
    return {
      pid: 7000 + spawns.length,
      stdin: { write: vi.fn(), end: vi.fn() },
      kill: () => { queueMicrotask(() => ev.emit('exit', 0, 'SIGTERM')); return true; },
      on: (e, cb) => ev.on(e, cb),
      once: (e, cb) => ev.once(e, cb),
    };
  };
  return { spawns, spawnFn };
}

describe('BF-836 Slice 3-Shell: CoreSupervisor --vault-kek-env & exit 42 account-switch bypass', () => {
  it('passes 32-byte OS safeStorage Root KEK (64-char hex) strictly via --vault-kek-env env var (0 argv/env leak)', async () => {
    const kekHex = Buffer.alloc(32, 0x5a).toString('hex');
    const { spawns, spawnFn } = makeSpawnHarness();
    const sup = new CoreSupervisor({
      coreBinaryPath: '/bin/botflow-core',
      resourcesDir: '/res',
      dataDir: '/tmp/bf-kek-test',
      port: 41688,
      logPath: '/tmp/bf-kek-test/core.log',
      skipManifestCheck: true,
      spawnFn,
      getVaultKek: () => kekHex,
    });

    expect(sup.start().ok).toBe(true);
    expect(spawns).toHaveLength(1);
    const first = spawns[0]!;
    // Passed via --vault-kek-env flag & env var, NEVER in argv
    expect(first.args).toContain('--vault-kek-env');
    expect(first.args).toContain(CORE_VAULT_KEK_ENV);
    expect(first.args.join(' ')).not.toContain(kekHex);
    expect(first.envSnapshot[CORE_VAULT_KEK_ENV]).toBe(kekHex);
    expect(first.envSnapshot.BOTFLOW_SUPERVISED).toBe('1');
    // Transient spawn env object scrubbed immediately after spawn returns
    expect(first.liveEnvRef[CORE_VAULT_KEK_ENV]).toBeUndefined();
    await sup.stop();
  });

  it('treats exit code 42 as intentional account switch: runs onBeforeAccountRestart, rotates token & bypasses CRASH_BREAKER_LIMIT', async () => {
    const { spawns, spawnFn } = makeSpawnHarness();
    const states: CoreRuntimeState[] = [];
    const beforeRestart = vi.fn(async () => undefined);
    const onErrorDialog = vi.fn();

    const sup = new CoreSupervisor({
      coreBinaryPath: '/bin/botflow-core',
      resourcesDir: '/res',
      dataDir: '/tmp/bf-exit42-test',
      port: 41688,
      logPath: '/tmp/bf-exit42-test/core.log',
      skipManifestCheck: true,
      backoffDelaysMs: [1, 1, 1],
      spawnFn,
      onStateChange: (s) => states.push(s),
      onBeforeAccountRestart: beforeRestart,
      onErrorDialog,
    });

    sup.start();
    const initialToken = sup.authToken;
    expect(CORE_EXIT_ACCOUNT_SWITCH).toBe(42);

    // 7 consecutive exit-42 account switches (> CRASH_BREAKER_LIMIT=5) must NEVER trip circuit breaker
    for (let i = 0; i < CRASH_BREAKER_LIMIT + 2; i += 1) {
      spawns[spawns.length - 1]!.ev.emit('exit', CORE_EXIT_ACCOUNT_SWITCH, null);
      await new Promise((r) => setTimeout(r, 10));
    }

    expect(sup.isCircuitTripped).toBe(false);
    expect(onErrorDialog).not.toHaveBeenCalled();
    expect(beforeRestart).toHaveBeenCalledTimes(CRASH_BREAKER_LIMIT + 2);
    expect(spawns).toHaveLength(1 + CRASH_BREAKER_LIMIT + 2);
    expect(spawns.every((s) => s.envSnapshot.BOTFLOW_SUPERVISED === '1')).toBe(true);
    expect(sup.authToken).not.toBe(initialToken);
    expect(states).toContain('restarting');
    expect(states.at(-1)).toBe('running');
    await sup.stop();
  });

  it('still trips crash circuit breaker after CRASH_BREAKER_LIMIT real non-42 crashes', async () => {
    const { spawns, spawnFn } = makeSpawnHarness();
    const onErrorDialog = vi.fn();
    let now = 1_700_000_000_000;

    const sup = new CoreSupervisor({
      coreBinaryPath: '/bin/botflow-core',
      resourcesDir: '/res',
      dataDir: '/tmp/bf-crash-test',
      port: 41688,
      logPath: '/tmp/bf-crash-test/core.log',
      skipManifestCheck: true,
      backoffDelaysMs: [5, 5, 5],
      nowFn: () => now,
      spawnFn,
      onErrorDialog,
    });

    sup.start();
    for (let i = 0; i < CRASH_BREAKER_LIMIT; i += 1) {
      now += 100;
      spawns[spawns.length - 1]!.ev.emit('exit', 1, null);
      if (i < CRASH_BREAKER_LIMIT - 1) await new Promise((r) => setTimeout(r, 15));
    }

    expect(sup.isCircuitTripped).toBe(true);
    expect(onErrorDialog).toHaveBeenCalledTimes(1);
    await sup.stop();
  });
});

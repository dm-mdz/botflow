import { EventEmitter } from 'node:events';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { CORE_VAULT_KEK_ENV, CoreSupervisor, type CoreChildLike } from '../common/core-supervisor.js';
import { launchElectronRuntime, type ElectronModuleLike } from '../common/electron-entry.js';
import type { BrowserWindowLike } from '../common/index.js';
import {
  normalizeVaultKekHex,
  resolveOrCreateVaultKekHex,
  VAULT_KEK_FILE_NAME,
  VAULT_KEK_HEX_RE,
  type SafeStorageLike,
} from '../common/vault-kek.js';

const tmpDirs: string[] = [];
const mkTmp = (prefix: string): string => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), prefix));
  tmpDirs.push(dir);
  return dir;
};
afterEach(() => {
  while (tmpDirs.length) fs.rmSync(tmpDirs.pop()!, { recursive: true, force: true });
});

function makeMockSafeStorage(available = true): SafeStorageLike {
  const tag = Buffer.from('BF_ENC_V1:');
  return {
    isEncryptionAvailable: () => available,
    encryptString: (plain: string) => Buffer.concat([tag, Buffer.from(plain, 'utf8').map((b) => b ^ 0x5a)]),
    decryptString: (buf: Buffer) => {
      if (buf.byteLength <= tag.byteLength || !buf.subarray(0, tag.byteLength).equals(tag)) {
        throw new Error('corrupt ciphertext');
      }
      return Buffer.from(buf.subarray(tag.byteLength).map((b) => b ^ 0x5a)).toString('utf8');
    },
  };
}

function makeFakeWindow(): BrowserWindowLike {
  const ev = new EventEmitter();
  return {
    webContents: {
      send: vi.fn(), setZoomFactor: vi.fn(), getZoomFactor: () => 1,
      getURL: () => 'file:///ui/index.html', loadURL: vi.fn(), capturePage: vi.fn(), executeJavaScript: vi.fn(),
    },
    contentView: { addChildView: vi.fn(), removeChildView: vi.fn() },
    show: vi.fn(), hide: vi.fn(), focus: vi.fn(), restore: vi.fn(), minimize: vi.fn(),
    maximize: vi.fn(), unmaximize: vi.fn(), isMaximized: () => false, isMinimized: () => false,
    close: vi.fn(), destroy: vi.fn(), on: (e, fn) => { ev.on(e, fn); },
  };
}

function makeFakeChild(): { child: CoreChildLike; ev: EventEmitter } {
  const ev = new EventEmitter();
  const child: CoreChildLike = {
    pid: 8810,
    stdin: { write: vi.fn(), end: vi.fn() },
    kill: () => { queueMicrotask(() => ev.emit('exit', 0, 'SIGTERM')); return true; },
    on: (e, cb) => ev.on(e, cb),
    once: (e, cb) => ev.once(e, cb),
  };
  return { child, ev };
}

describe('BF-881: Electron safeStorage Vault KEK seam (64-char hex matching src/main_hooks.c:181)', () => {
  it('creates, encrypts (0 plaintext on disk), and reloads the exact 64-char hex KEK across restarts', () => {
    const userDataDir = mkTmp('bf881-ud-');
    const safeStorage = makeMockSafeStorage(true);

    const first = resolveOrCreateVaultKekHex({ userDataDir, safeStorage });
    expect(first).toBeTruthy();
    expect(first).toMatch(VAULT_KEK_HEX_RE);
    expect(first).toBe(first!.toLowerCase());

    const encPath = path.join(userDataDir, VAULT_KEK_FILE_NAME);
    expect(fs.existsSync(encPath)).toBe(true);
    const onDisk = fs.readFileSync(encPath);
    expect(onDisk.toString('utf8')).not.toContain(first!);

    // Second call reloads identical persisted KEK
    const second = resolveOrCreateVaultKekHex({ userDataDir, safeStorage });
    expect(second).toBe(first);
  });

  it('normalizes valid 64-char hex and rejects malformed / non-64-hex values safely', () => {
    const upper = 'AB'.repeat(32);
    expect(normalizeVaultKekHex(`  ${upper}  `)).toBe(upper.toLowerCase());
    expect(normalizeVaultKekHex('')).toBeNull();
    expect(normalizeVaultKekHex(null)).toBeNull();
    expect(normalizeVaultKekHex(undefined)).toBeNull();
    expect(normalizeVaultKekHex('abcd')).toBeNull();
    expect(normalizeVaultKekHex('g'.repeat(64))).toBeNull();
    expect(normalizeVaultKekHex(Buffer.alloc(32, 0x5a).toString('base64'))).toBeNull();

    // Corrupted or non-hex vault-kek.enc fails closed (returns null, does not overwrite)
    const userDataDir = mkTmp('bf881-bad-');
    const safeStorage = makeMockSafeStorage(true);
    const encPath = path.join(userDataDir, VAULT_KEK_FILE_NAME);
    fs.writeFileSync(encPath, safeStorage.encryptString('not-a-64-hex-key'));
    expect(resolveOrCreateVaultKekHex({ userDataDir, safeStorage })).toBeNull();
  });

  it('returns null safely when safeStorage is missing or unavailable (0 plaintext file written)', () => {
    const udMissing = mkTmp('bf881-missing-');
    expect(resolveOrCreateVaultKekHex({ userDataDir: udMissing, safeStorage: undefined })).toBeNull();
    expect(fs.existsSync(path.join(udMissing, VAULT_KEK_FILE_NAME))).toBe(false);

    const udUnavail = mkTmp('bf881-unavail-');
    expect(resolveOrCreateVaultKekHex({ userDataDir: udUnavail, safeStorage: makeMockSafeStorage(false) })).toBeNull();
    expect(fs.existsSync(path.join(udUnavail, VAULT_KEK_FILE_NAME))).toBe(false);
  });

  it('CoreSupervisor ignores malformed non-64-hex KEK and passes valid 64-hex via --vault-kek-env BOTFLOW_VAULT_KEK with env scrubbing', async () => {
    expect(CORE_VAULT_KEK_ENV).toBe('BOTFLOW_VAULT_KEK');
    const spawns: Array<{ args: string[]; envSnap: NodeJS.ProcessEnv; liveEnv: NodeJS.ProcessEnv }> = [];
    const spawnFn = (_c: string, args: string[], o: { env: NodeJS.ProcessEnv }): CoreChildLike => {
      spawns.push({ args: [...args], envSnap: { ...o.env }, liveEnv: o.env });
      return makeFakeChild().child;
    };

    // Malformed (base64 / short) -> safely omitted (never passes --vault-kek-env)
    const badSup = new CoreSupervisor({
      coreBinaryPath: '/bin/botflow-core', resourcesDir: '/res', dataDir: '/tmp/bf881-bad',
      port: 41688, logPath: '/tmp/bf881-bad/core.log', skipManifestCheck: true, spawnFn,
      getVaultKek: () => 'not-64-hex-base64==',
    });
    expect(badSup.start().ok).toBe(true);
    expect(spawns[0]!.args).not.toContain('--vault-kek-env');
    expect(spawns[0]!.envSnap[CORE_VAULT_KEK_ENV]).toBeUndefined();
    await badSup.stop();

    // Valid uppercase 64-hex -> normalized lowercase, passed via env only, 0 argv leak, env cleaned in finally
    const validUpper = '0123456789ABCDEF'.repeat(4);
    const okSup = new CoreSupervisor({
      coreBinaryPath: '/bin/botflow-core', resourcesDir: '/res', dataDir: '/tmp/bf881-ok',
      port: 41688, logPath: '/tmp/bf881-ok/core.log', skipManifestCheck: true, spawnFn,
      getVaultKek: () => `  ${validUpper}  `,
    });
    expect(okSup.start().ok).toBe(true);
    const rec = spawns[1]!;
    expect(rec.args).toContain('--vault-kek-env');
    expect(rec.args).toContain('BOTFLOW_VAULT_KEK');
    expect(rec.args.join(' ')).not.toContain(validUpper.toLowerCase());
    expect(rec.args.join(' ')).not.toContain(validUpper);
    expect(rec.envSnap.BOTFLOW_VAULT_KEK).toBe(validUpper.toLowerCase());
    expect(rec.liveEnv.BOTFLOW_VAULT_KEK).toBeUndefined();
    await okSup.stop();
  });

  it('launchElectronRuntime wires electron.safeStorage into bootstrapShell -> CoreSupervisor with persisted KEK across boot', async () => {
    const resDir = mkTmp('bf881-res-');
    const entryDir = path.join(resDir, 'app', 'shell', 'common');
    const userDataDir = mkTmp('bf881-el-ud-');
    fs.mkdirSync(path.join(resDir, 'bin'), { recursive: true });
    fs.mkdirSync(path.join(resDir, 'ui'), { recursive: true });
    fs.mkdirSync(entryDir, { recursive: true });
    fs.writeFileSync(path.join(resDir, 'bin', 'botflow-core'), 'bin');
    fs.writeFileSync(path.join(resDir, 'bin', 'botflow-core.exe'), 'MZ');
    fs.writeFileSync(path.join(resDir, 'ui', 'index.html'), '<h1>ok</h1>');
    fs.writeFileSync(path.join(entryDir, 'preload-entry.cjs'), '');

    const safeStorage = makeMockSafeStorage(true);
    const seen: Array<{ args: string[]; kek?: string; liveEnv: NodeJS.ProcessEnv }> = [];
    const runOnce = async (): Promise<void> => {
      class FakeWin { constructor() { return makeFakeWindow() as unknown as FakeWin; } }
      const fakeEl: ElectronModuleLike = {
        app: {
          isPackaged: false, whenReady: async () => {}, requestSingleInstanceLock: () => true,
          on: vi.fn(), quit: vi.fn(), getPath: () => userDataDir, setPath: vi.fn(),
        },
        BrowserWindow: FakeWin as unknown as ElectronModuleLike['BrowserWindow'],
        ipcMain: { handle: vi.fn(), on: vi.fn() },
        Menu: { buildFromTemplate: (t) => t, setApplicationMenu: vi.fn() },
        Tray: vi.fn() as unknown as ElectronModuleLike['Tray'],
        dialog: { showErrorBox: vi.fn(), showOpenDialog: async () => ({ canceled: true, filePaths: [] }) },
        shell: { openExternal: async () => {}, openPath: async () => '' },
        safeStorage,
      };
      const running = await launchElectronRuntime(fakeEl, {
        resourcesDir: resDir,
        entryDir,
        argv: ['--port', '42188'],
        env: { BOTFLOW_DATA_DIR: mkTmp('bf881-dd-') },
        skipManifestCheck: true,
        spawnCoreFn: (_c, args, o) => {
          seen.push({ args: [...args], kek: o.env.BOTFLOW_VAULT_KEK, liveEnv: o.env });
          return makeFakeChild().child;
        },
      });
      await running!.shutdown();
    };

    await runOnce();
    await runOnce();

    expect(seen).toHaveLength(2);
    expect(seen[0]!.args).toContain('--vault-kek-env');
    expect(seen[0]!.args).toContain('BOTFLOW_VAULT_KEK');
    expect(seen[0]!.kek).toMatch(VAULT_KEK_HEX_RE);
    expect(seen[0]!.args.join(' ')).not.toContain(seen[0]!.kek!);
    expect(seen[0]!.liveEnv.BOTFLOW_VAULT_KEK).toBeUndefined();
    expect(seen[1]!.kek).toBe(seen[0]!.kek);
    expect(seen[1]!.liveEnv.BOTFLOW_VAULT_KEK).toBeUndefined();
  });
});

import { EventEmitter } from 'node:events';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { pathToFileURL } from 'node:url';
import { afterEach, describe, expect, it, vi } from 'vitest';
import {
  parseMacFilenamesPlist,
  parseMacFileUrl,
  parseWinDropFiles,
  parseWinFileNameW,
  readClipboardFilePaths,
} from '../common/clipboard-files.js';
import type { CoreChildLike } from '../common/core-supervisor.js';
import { launchElectronRuntime, type ElectronModuleLike } from '../common/electron-entry.js';
import type { BrowserWindowLike } from '../common/index.js';
import { IPC_CHANNELS } from '../common/ipc-bridge.js';
import { createPluginProtocolHandler, LOCKED_PLUGIN_CSP, PluginHost } from '../common/plugin-host.js';
import { discoverAndLoadPlugins } from '../common/plugin-loader.js';
import { createPreloadApi } from '../common/preload.js';

const tmpDirs: string[] = [];
const mkTmp = (prefix: string) => {
  const d = fs.mkdtempSync(path.join(os.tmpdir(), prefix));
  tmpDirs.push(d);
  return d;
};
afterEach(() => {
  while (tmpDirs.length) fs.rmSync(tmpDirs.pop()!, { recursive: true, force: true });
});

function buildDropFilesUtf16(paths: string[]): Buffer {
  const hdr = Buffer.alloc(20, 0);
  hdr.writeUInt32LE(20, 0); // pFiles
  hdr.writeUInt32LE(1, 16); // fWide = true
  const body = Buffer.from(`${paths.join('\0')}\0\0`, 'utf16le');
  return Buffer.concat([hdr, body]);
}

function makeFakeWin(): BrowserWindowLike {
  const em = new EventEmitter();
  return {
    webContents: {
      send: vi.fn(), setZoomFactor: vi.fn(), getZoomFactor: () => 1, getURL: () => 'file:///ui/index.html',
      loadURL: vi.fn(), capturePage: vi.fn(), executeJavaScript: vi.fn(),
    },
    show: vi.fn(), hide: vi.fn(), focus: vi.fn(), restore: vi.fn(), minimize: vi.fn(),
    maximize: vi.fn(), unmaximize: vi.fn(), isMaximized: () => false, isMinimized: () => false,
    close: vi.fn(), destroy: vi.fn(), on: (e, fn) => { em.on(e, fn); },
  };
}

function makeFakeChild(): CoreChildLike {
  const em = new EventEmitter();
  return {
    pid: 7788, stdin: { write: vi.fn(), end: vi.fn() },
    kill: () => { queueMicrotask(() => em.emit('exit', 0, 'SIGTERM')); return true; },
    on: (ev, cb) => em.on(ev, cb), once: (ev, cb) => em.once(ev, cb),
  };
}

describe('BF-276: Native clipboard file path parsing (macOS & Windows) + sync/async IPC', () => {
  it('parses macOS public.file-url with Chinese characters', () => {
    const dir = mkTmp('bf-clip-mac-');
    const filePath = path.join(dir, '会议纪要 2026.md');
    fs.writeFileSync(filePath, 'ok');
    const fileUrl = pathToFileURL(filePath).href;

    expect(parseMacFileUrl(fileUrl)).toBe(filePath);
    const paths = readClipboardFilePaths(
      { read: (fmt) => (fmt === 'public.file-url' ? fileUrl : ''), readBuffer: () => Buffer.alloc(0) },
      { platform: 'darwin' },
    );
    expect(paths).toEqual([filePath]);
  });

  it('parses macOS NSFilenamesPboardType multi-file plist with XML entities, deduplicates, and filters unsafe/missing paths', () => {
    const f1 = '/tmp/bf-clip-plist/设计 & 评审 <v1>.png';
    const f2 = `/tmp/bf-clip-plist/角色'设定"表.pdf`;
    const validSet = new Set([f1, f2]);
    const xml = `<?xml version="1.0" encoding="UTF-8"?>
<plist version="1.0"><array>
  <string>${f1.replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;')}</string>
  <string>${f2.replace(/'/g, '&apos;').replace(/"/g, '&quot;')}</string>
  <string>${f1.replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;')}</string>
  <string>/nonexistent/missing.txt</string>
  <string>../etc/passwd</string>
</array></plist>`;
    const buf = Buffer.from(xml, 'utf8');
    expect(parseMacFilenamesPlist(buf)).toHaveLength(5);
    const resolved = readClipboardFilePaths(
      { readBuffer: (fmt) => (fmt === 'NSFilenamesPboardType' ? buf : Buffer.alloc(0)), read: () => '' },
      { platform: 'darwin', existsSync: (p) => validSet.has(p) },
    );
    expect(resolved).toEqual([f1, f2]);
  });

  it('parses Windows CF_HDROP UTF-16LE multi-file buffer and FileNameW single path', () => {
    const w1 = ['C:', 'Users', 'demo', '项目文件', '截图.png'].join('\\');
    const w2 = ['D:', 'Work', 'notes.txt'].join('\\');
    const dropBuf = buildDropFilesUtf16([w1, w2]);
    expect(parseWinDropFiles(dropBuf)).toEqual([w1, w2]);
    const validSet = new Set([w1, w2]);
    const fromDrop = readClipboardFilePaths(
      { readBuffer: (fmt) => (fmt === 'CF_HDROP' ? dropBuf : Buffer.alloc(0)) },
      { platform: 'win32', existsSync: (p) => validSet.has(p) },
    );
    expect(fromDrop).toEqual([w1, w2]);

    const wBuf = Buffer.from(`${w1}\0`, 'utf16le');
    expect(parseWinFileNameW(wBuf)).toBe(w1);
    const fromFileNameW = readClipboardFilePaths(
      { readBuffer: (fmt) => (fmt === 'FileNameW' ? wBuf : Buffer.alloc(0)) },
      { platform: 'win32', existsSync: (p) => validSet.has(p) },
    );
    expect(fromFileNameW).toEqual([w1]);
  });

  it('returns [] when clipboard has no files or is unavailable', () => {
    expect(readClipboardFilePaths(null, { platform: 'darwin' })).toEqual([]);
    expect(readClipboardFilePaths({ read: () => 'plain text', readBuffer: () => Buffer.alloc(0) }, { platform: 'darwin' })).toEqual([]);
    expect(readClipboardFilePaths({ readBuffer: () => Buffer.alloc(0) }, { platform: 'win32' })).toEqual([]);
  });

  it('wires both async IPC and sync IPC in launchElectronRuntime + preload API', async () => {
    const dir = mkTmp('bf-clip-rt-');
    const filePath = path.join(dir, 'clip-attach.txt');
    fs.writeFileSync(filePath, 'hello');
    const resDir = mkTmp('bf-clip-res-');
    const dataDir = mkTmp('bf-clip-data-');
    const entryDir = path.join(resDir, 'app', 'shell', 'common');
    fs.mkdirSync(path.join(resDir, 'bin'), { recursive: true });
    fs.mkdirSync(path.join(resDir, 'ui'), { recursive: true });
    fs.mkdirSync(entryDir, { recursive: true });
    fs.writeFileSync(path.join(resDir, 'bin', 'botflow-core.exe'), 'MZ');
    fs.writeFileSync(path.join(resDir, 'ui', 'index.html'), '<h1>ui</h1>');
    fs.writeFileSync(path.join(entryDir, 'preload-entry.cjs'), '');

    const ipcHandlers = new Map<string, (e: unknown, ...a: unknown[]) => unknown>();
    const syncHandlers = new Map<string, (e: { sender?: unknown; returnValue?: unknown }) => void>();
    const win = makeFakeWin();
    class FakeWin { constructor() { return win as unknown as FakeWin; } }

    const fileUrl = pathToFileURL(filePath).href;
    const fakeEl: ElectronModuleLike = {
      app: {
        isPackaged: false, whenReady: async () => {}, requestSingleInstanceLock: () => true,
        on: vi.fn(), quit: vi.fn(), getPath: () => mkTmp('bf-clip-ud-'), setPath: vi.fn(),
      },
      BrowserWindow: FakeWin as unknown as ElectronModuleLike['BrowserWindow'],
      ipcMain: {
        handle: (ch, fn) => { ipcHandlers.set(ch, fn); },
        on: (ch, fn) => { syncHandlers.set(ch, fn); },
      },
      Menu: { buildFromTemplate: (t) => t, setApplicationMenu: vi.fn() },
      Tray: vi.fn() as unknown as ElectronModuleLike['Tray'],
      dialog: { showErrorBox: vi.fn(), showOpenDialog: async () => ({ canceled: true, filePaths: [] }) },
      shell: { openExternal: async () => {}, openPath: async () => '' },
      clipboard: {
        read: (fmt) => (fmt === 'public.file-url' || fmt === 'text/uri-list' ? fileUrl : ''),
        readBuffer: (fmt) =>
          fmt === 'CF_HDROP'
            ? buildDropFilesUtf16([filePath])
            : fmt === 'text/uri-list'
              ? Buffer.from(`${fileUrl}\n`, 'utf8')
              : fmt === 'x-special/gnome-copied-files'
                ? Buffer.from(`copy\n${fileUrl}\n`, 'utf8')
                : Buffer.alloc(0),
      },
      nativeTheme: { themeSource: 'dark' },
    };

    const running = await launchElectronRuntime(fakeEl, {
      resourcesDir: resDir, entryDir, argv: ['--port', '42190'],
      env: { BOTFLOW_DATA_DIR: dataDir }, skipManifestCheck: true, spawnCoreFn: () => makeFakeChild(),
    });
    expect(running).not.toBeNull();

    const api = createPreloadApi(
      {
        invoke: async (ch, ...a) => ipcHandlers.get(ch)?.({}, ...a),
        sendSync: (ch) => {
          const ev: { sender?: unknown; returnValue?: unknown } = { sender: win.webContents };
          syncHandlers.get(ch)?.(ev);
          return ev.returnValue;
        },
      },
      running!.mainHostMeta,
    );
    expect(api.readClipboardFilePathsSync()).toEqual([filePath]);
    expect(await api.readClipboardFilePaths()).toEqual([filePath]);

    // Explicitly verify Linux runtime path (text/uri-list & x-special/gnome-copied-files) on any host OS
    expect(readClipboardFilePaths(fakeEl.clipboard, { platform: 'linux' })).toEqual([filePath]);
    expect(
      readClipboardFilePaths(
        { readBuffer: (fmt) => (fmt === 'x-special/gnome-copied-files' ? Buffer.from(`copy\n${fileUrl}\n`, 'utf8') : Buffer.alloc(0)) },
        { platform: 'linux' },
      ),
    ).toEqual([filePath]);
    const origPlatformDesc = Object.getOwnPropertyDescriptor(process, 'platform');
    try {
      Object.defineProperty(process, 'platform', { value: 'linux', configurable: true });
      expect(api.readClipboardFilePathsSync()).toEqual([filePath]);
      expect(await api.readClipboardFilePaths()).toEqual([filePath]);
    } finally {
      if (origPlatformDesc) Object.defineProperty(process, 'platform', origPlatformDesc);
    }

    // Unauthorized sender gets empty array on sync IPC
    const alienEv: { sender?: unknown; returnValue?: unknown } = { sender: {} };
    syncHandlers.get('bf:read-clipboard-file-paths-sync')?.(alienEv);
    expect(alienEv.returnValue).toEqual([]);

    await api.setWindowTheme('light');
    expect(fakeEl.nativeTheme?.themeSource).toBe('light');
    await running!.shutdown();
  });
});

describe('BF-358 + BF-564: Pure C11 dao serve manifests (5 built-in dao plugins) + stdin-eof lifecycle + 200/401 health reuse + ENOENT error', () => {
  it('discovers all 5 minimal dao manifests with zero redundant HTML/Node files and excludes workspace-notes', () => {
    const repoPluginsDir = path.resolve(import.meta.dirname, '../../plugins');
    const resDir = mkTmp('bf-dao-res-');
    const dataDir = mkTmp('bf-dao-data-');
    fs.cpSync(repoPluginsDir, path.join(resDir, 'plugins'), { recursive: true });

    const host = new PluginHost({ reservedPorts: [41688, 41689] });
    const count = discoverAndLoadPlugins(host, { resourcesDir: resDir, dataDir });
    expect(count).toBe(5);

    const list = host.listPlugins();
    const ids = list.map((p) => p.id).sort();
    expect(ids).toEqual(['dao-botflow', 'dao-code-flow', 'dao-novel-flow', 'dao-ops-flow', 'dao-video-flow']);
    expect(ids).not.toContain('workspace-notes');

    for (const id of ids) {
      const files = fs.readdirSync(path.join(repoPluginsDir, id));
      expect(files).toEqual(['manifest.json']);
      const entry = list.find((p) => p.id === id)!;
      expect(entry).toMatchObject({
        id,
        mode: 'loopback',
        entry: 'http://127.0.0.1:8765',
        origin: 'http://127.0.0.1:8765',
        entryUrl: 'http://127.0.0.1:8765',
        healthPath: '/',
        portMode: 'dynamic',
        permissions: ['context:read'],
        hasCommand: true,
        loopbackPort: 8765,
        trusted: true,
        enabled: true,
      });
      expect(JSON.stringify(entry)).not.toContain(resDir);
      expect(JSON.stringify(entry)).not.toContain('--exit-on-stdin-eof');
    }
  });

  it('reuses healthy (200 or 401) loopback service without spawning, launches dynamic port with piped stdin & stdin.end() shutdown, and formats ENOENT cleanly', async () => {
    const repoPluginsDir = path.resolve(import.meta.dirname, '../../plugins');
    const resDir = mkTmp('bf-dao-live-res-');
    const dataDir = mkTmp('bf-dao-live-data-');
    fs.cpSync(repoPluginsDir, path.join(resDir, 'plugins'), { recursive: true });

    // Case 1: Service already online returning 401 Unauthorized on protected /api/health -> reuse without spawning
    const origFetch = globalThis.fetch;
    const fetchCalls: string[] = [];
    globalThis.fetch = vi.fn(async (u: unknown) => {
      fetchCalls.push(String(u));
      return { ok: false, status: 401 } as Response;
    }) as unknown as typeof fetch;
    try {
      const spawnReuse = vi.fn();
      const reuseHost = new PluginHost({ spawnFn: spawnReuse, daoHomeDir: mkTmp('bf-dao-home-'), tokenWaitMs: 0 });
      const pDir = mkTmp('bf-dao-401-');
      reuseHost.registerManifest({
        schemaVersion: 1, id: 'dao-401', name: 'Dao401', version: '1.0.0', rootDir: pDir,
        mode: 'loopback', entry: 'http://127.0.0.1:18080', healthPath: '/api/health', portMode: 'dynamic',
        trusted: true, runtime: { command: 'dao', args: ['serve', '--port', '${PORT}'] },
      });
      const reused = await reuseHost.ensureLoopback('dao-401');
      expect(fetchCalls).toEqual(['http://127.0.0.1:18080/api/health']);
      expect(spawnReuse).not.toHaveBeenCalled();
      expect(reused).toEqual({
        reused: true, port: 18080, origin: 'http://127.0.0.1:18080', entryUrl: 'http://127.0.0.1:18080',
      });
    } finally {
      globalThis.fetch = origFetch;
    }

    // Case 2: Offline -> dynamic free port (skipping reservedPorts), piped stdin, ready poll, stdin.end() before SIGTERM on shutdown
    const spawnedCalls: Array<{ cmd: string; args: string[]; env: NodeJS.ProcessEnv; cwd: string; stdio?: unknown }> = [];
    const lifecycleLog: string[] = [];
    const emitter = new EventEmitter();
    const fakeChild: CoreChildLike = {
      pid: 7788,
      stdin: { write: vi.fn(), end: vi.fn(() => { lifecycleLog.push('stdin.end'); }) },
      kill: (sig?: NodeJS.Signals) => {
        lifecycleLog.push(`kill:${sig ?? 'SIGTERM'}`);
        queueMicrotask(() => emitter.emit('exit', 0, sig ?? 'SIGTERM'));
        return true;
      },
      on: (ev, cb) => emitter.on(ev, cb),
      once: (ev, cb) => emitter.once(ev, cb),
    };
    const portCandidates = [41689, 49812];
    let readyPolls = 0;
    const dynHost = new PluginHost({
      reservedPorts: [41688, 41689],
      readyTimeoutMs: 500,
      readyIntervalMs: 10,
      daoHomeDir: mkTmp('bf-dao-home-'),
      tokenWaitMs: 0,
      healthCheckFn: async (url) => {
        if (url.includes(':8765')) return false;
        readyPolls += 1;
        return readyPolls >= 2;
      },
      allocPortFn: async () => portCandidates.shift() ?? 49813,
      spawnFn: (cmd, args, opts) => {
        spawnedCalls.push({ cmd, args: [...args], env: { ...opts.env }, cwd: opts.cwd, stdio: opts.stdio });
        return fakeChild;
      },
    });
    expect(discoverAndLoadPlugins(dynHost, { resourcesDir: resDir, dataDir })).toBe(5);
    const started = await dynHost.ensureLoopback('dao-code-flow');
    expect(started).toEqual({
      pid: 7788, port: 49812, reused: false, origin: 'http://127.0.0.1:49812', entryUrl: 'http://127.0.0.1:49812',
    });
    expect(readyPolls).toBe(2);
    expect(spawnedCalls).toHaveLength(1);
    expect(path.basename(spawnedCalls[0]!.cmd)).toMatch(process.platform === 'win32' ? /^dao(\.exe)?$/ : /^dao$/);
    expect(spawnedCalls[0]!.stdio).toEqual(['pipe', 'ignore', 'ignore']);
    expect(spawnedCalls[0]!.args).toEqual(['--flow', 'code-flow', 'serve', '--port', '49812', '--exit-on-stdin-eof']);
    expect(spawnedCalls[0]!.env.BOTFLOW_PLUGIN_PORT).toBe('49812');
    expect(spawnedCalls[0]!.env.BOTFLOW_PLUGIN_AUTH_TOKEN).toMatch(/^[0-9a-f]{64}$/);
    expect(spawnedCalls[0]!.args.join(' ')).not.toContain(spawnedCalls[0]!.env.BOTFLOW_PLUGIN_AUTH_TOKEN!);
    expect(dynHost.listPlugins().find((p) => p.id === 'dao-code-flow')).toMatchObject({
      origin: 'http://127.0.0.1:49812', entryUrl: 'http://127.0.0.1:49812', loopbackPort: 49812,
    });
    await dynHost.shutdownAll(50);
    expect(lifecycleLog[0]).toBe('stdin.end');
    expect(lifecycleLog).toContain('kill:SIGTERM');
    expect(dynHost.listPlugins().find((p) => p.id === 'dao-code-flow')?.entryUrl).toBe('http://127.0.0.1:8765');

    // Case 3: Missing dao binary (async ENOENT error event) -> clean Chinese message, zero absolute path leakage
    const enoentEmitter = new EventEmitter();
    const enoentChild: CoreChildLike = {
      pid: undefined,
      stdin: { write: vi.fn(), end: vi.fn() },
      kill: () => true,
      on: (ev, cb) => enoentEmitter.on(ev, cb),
      once: (ev, cb) => enoentEmitter.once(ev, cb),
    };
    const enoentHost = new PluginHost({
      readyTimeoutMs: 500,
      readyIntervalMs: 10,
      daoHomeDir: mkTmp('bf-dao-home-'),
      tokenWaitMs: 0,
      healthCheckFn: async () => false,
      allocPortFn: async () => 49820,
      spawnFn: () => {
        queueMicrotask(() => enoentEmitter.emit('error', Object.assign(new Error(`spawn ${resDir}/dao ENOENT`), { code: 'ENOENT' })));
        return enoentChild;
      },
    });
    expect(discoverAndLoadPlugins(enoentHost, { resourcesDir: resDir, dataDir })).toBe(5);
    let enoentMsg = '';
    try { await enoentHost.ensureLoopback('dao-video-flow'); } catch (e) { enoentMsg = e instanceof Error ? e.message : String(e); }
    expect(enoentMsg).toContain('未检测到本机插件命令（dao）');
    expect(enoentMsg).not.toContain(resDir);

    // Case 4: Legacy loopbackCommand / loopbackArgs / loopbackPort remains 100% compatible
    const legacyDir = mkTmp('bf-legacy-lb-');
    fs.writeFileSync(path.join(legacyDir, 'index.html'), '<h1>legacy</h1>');
    const legacySpawn = vi.fn(() => makeFakeChild());
    const legacyHost = new PluginHost({
      spawnFn: legacySpawn,
      readyTimeoutMs: 30,
      readyIntervalMs: 10,
      healthCheckFn: async () => false,
    });
    legacyHost.registerManifest({
      id: 'legacy.lb', name: 'Legacy', version: '1.0.0', rootDir: legacyDir, entry: 'index.html',
      trusted: true, loopbackCommand: 'node', loopbackArgs: ['legacy.js', '--port', '${PORT}'], loopbackPort: 49500,
    });
    expect(legacyHost.listPlugins()[0]).toMatchObject({
      id: 'legacy.lb', mode: 'loopback', hasCommand: true,
      origin: 'http://127.0.0.1:49500', entryUrl: 'http://127.0.0.1:49500/index.html',
    });
    const legRes = await legacyHost.ensureLoopback('legacy.lb');
    expect(legRes).toMatchObject({ port: 49500, reused: false, origin: 'http://127.0.0.1:49500', entryUrl: 'http://127.0.0.1:49500/index.html' });
    expect(legacySpawn).toHaveBeenCalledTimes(1);
    await legacyHost.shutdownAll(50);
  });
});

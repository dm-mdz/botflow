import { EventEmitter } from 'node:events';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { afterEach, describe, expect, it, vi } from 'vitest';
import type { CoreChildLike } from '../common/core-supervisor.js';
import { launchElectronRuntime, type ElectronModuleLike } from '../common/electron-entry.js';
import type { BrowserWindowLike } from '../common/index.js';
import { PluginHost } from '../common/plugin-host.js';
import { discoverAndLoadPlugins } from '../common/plugin-loader.js';

const tmpDirs: string[] = [];
const mkTmp = (prefix: string) => {
  const d = fs.mkdtempSync(path.join(os.tmpdir(), prefix));
  tmpDirs.push(d);
  return d;
};
afterEach(() => {
  while (tmpDirs.length) fs.rmSync(tmpDirs.pop()!, { recursive: true, force: true });
});

function makeStubbornChild(pid: number, autoExitOnTerm = false): { child: CoreChildLike; signals: string[]; emitExit: () => void } {
  const emitter = new EventEmitter();
  const signals: string[] = [];
  const child: CoreChildLike = {
    pid,
    stdin: { write: vi.fn(), end: vi.fn() },
    kill: (sig?: NodeJS.Signals) => {
      signals.push(sig ?? 'SIGTERM');
      if (autoExitOnTerm && sig === 'SIGTERM') queueMicrotask(() => emitter.emit('exit', 0, 'SIGTERM'));
      return true;
    },
    on: (ev, cb) => emitter.on(ev, cb),
    once: (ev, cb) => emitter.once(ev, cb),
  };
  return { child, signals, emitExit: () => { emitter.emit('exit', 0, null); } };
}

function makeFakeWindow(): BrowserWindowLike {
  const emitter = new EventEmitter();
  return {
    webContents: {
      send: vi.fn(), setZoomFactor: vi.fn(), getZoomFactor: () => 1,
      getURL: () => 'file:///ui/index.html', loadURL: vi.fn(), capturePage: vi.fn(), executeJavaScript: vi.fn(),
    },
    contentView: { addChildView: vi.fn(), removeChildView: vi.fn() },
    show: vi.fn(), hide: vi.fn(), focus: vi.fn(), restore: vi.fn(),
    minimize: vi.fn(), maximize: vi.fn(), unmaximize: vi.fn(),
    isMaximized: () => false, isMinimized: () => false, close: vi.fn(), destroy: vi.fn(),
    on: (e, fn) => { emitter.on(e, fn); },
  };
}

describe('P3 Wave 5 (BF-270): PluginHost edge hardening (project epoch, disable SIGTERM/SIGKILL, URL/origin, core port conflict)', () => {
  it('clears stale project binding on empty/invalid dir and guards launchLoopback against disable/epoch races', () => {
    const plugDir = mkTmp('bf-edge-plug-');
    const projA = mkTmp('bf-edge-projA-');
    const regularFile = path.join(projA, 'note.txt');
    fs.writeFileSync(path.join(plugDir, 'index.html'), '<h1>ok</h1>');
    fs.writeFileSync(regularFile, 'hi');

    const spawned: Array<{ child: CoreChildLike; signals: string[]; emitExit: () => void }> = [];
    let raceAction: (() => void) | null = null;
    const host = new PluginHost({
      spawnFn: () => {
        const rec = makeStubbornChild(9100 + spawned.length, true);
        spawned.push(rec);
        raceAction?.();
        return rec.child;
      },
    });
    host.registerManifest({
      id: 'race.plug', name: 'Race', version: '1.0.0', rootDir: plugDir, entry: 'index.html',
      trusted: true, loopbackCommand: 'node', loopbackArgs: ['srv.js'], loopbackPort: 49210,
    });

    const b1 = host.setActiveProject(projA);
    expect(b1).toEqual({ projectDir: path.resolve(projA), epoch: 1 });
    // Invalid / nonexistent / file / null explicitly clears old binding instead of keeping stale dir
    expect(host.setActiveProject(path.join(projA, 'does-not-exist'))).toEqual({ projectDir: null, epoch: 2 });
    expect(host.setActiveProject(projA).projectDir).toBe(path.resolve(projA));
    expect(host.setActiveProject(regularFile)).toEqual({ projectDir: null, epoch: 4 });
    expect(host.setActiveProject(projA).projectDir).toBe(path.resolve(projA));
    expect(host.setActiveProject('')).toEqual({ projectDir: null, epoch: 6 });
    expect(host.setActiveProject(null)).toEqual({ projectDir: null, epoch: 7 });

    // Race 1: project switches during spawn -> child killed immediately, no stale proc retained
    raceAction = () => { host.setActiveProject(projA); };
    expect(() => host.launchLoopback('race.plug')).toThrow(/superseded/i);
    expect(spawned[0]!.signals).toContain('SIGTERM');

    // Race 2: plugin disabled during spawn -> child killed immediately, no stale proc retained
    raceAction = () => { host.setEnabled('race.plug', false); };
    expect(() => host.launchLoopback('race.plug')).toThrow(/superseded/i);
    expect(spawned[1]!.signals).toContain('SIGTERM');

    // Re-enable and launch cleanly -> invokes spawnFn fresh (proves zero stale ref)
    raceAction = null;
    expect(host.setEnabled('race.plug', true).ok).toBe(true);
    const live = host.launchLoopback('race.plug');
    expect(live).toEqual({ pid: 9102, port: 49210 });
    // Exiting child clears proc ref so next launch spawns anew
    spawned[2]!.emitExit();
    expect(host.launchLoopback('race.plug').pid).toBe(9103);
  });

  it('revokes access immediately on disable, escalates SIGTERM->SIGKILL, and never leaks absolute paths', async () => {
    const plugDir = mkTmp('bf-edge-rev-');
    fs.writeFileSync(path.join(plugDir, 'index.html'), '<h1>ok</h1>');
    const secretCmd = path.join(plugDir, 'bin', 'secret-loopback');
    const stubborn = makeStubbornChild(9201, false);
    const spawnFn = vi.fn(() => stubborn.child);

    const host = new PluginHost({ spawnFn });
    host.registerManifest({
      id: 'rev.plug', name: 'Rev', version: '1.0.0', rootDir: plugDir, entry: 'index.html',
      trusted: true, loopbackCommand: secretCmd, loopbackPort: 49211,
    });

    // listPlugins() must omit rootDir and loopbackCommand
    const listed = host.listPlugins();
    expect(listed).toHaveLength(1);
    expect(JSON.stringify(listed)).not.toContain(plugDir);
    expect(JSON.stringify(listed)).not.toContain(secretCmd);

    expect(host.resolveProtocolRequest('bfplugin://rev.plug/index.html').statusCode).toBe(200);
    expect(host.launchLoopback('rev.plug')).toEqual({ pid: 9201, port: 49211 });

    // Disable immediately -> bfplugin:// is 403 synchronously, SIGTERM sent now, SIGKILL after timeout
    expect(host.setEnabled('rev.plug', false, 20)).toEqual({ ok: true });
    expect(host.resolveProtocolRequest('bfplugin://rev.plug/index.html').statusCode).toBe(403);
    expect(stubborn.signals).toEqual(['SIGTERM']);
    await new Promise((r) => setTimeout(r, 45));
    expect(stubborn.signals).toEqual(['SIGTERM', 'SIGKILL']);

    // Sanitized error messages: unknown path-like pluginId and spawn failure never leak paths
    const missingRes = host.setEnabled(secretCmd, false);
    expect(missingRes.ok).toBe(false);
    expect(missingRes.error).not.toContain(plugDir);
    expect(missingRes.error).not.toContain(secretCmd);

    const failHost = new PluginHost({
      spawnFn: () => { throw new Error(`ENOENT spawn ${secretCmd} in ${plugDir}`); },
    });
    failHost.registerManifest({
      id: 'fail.plug', name: 'Fail', version: '1.0.0', rootDir: plugDir, entry: 'index.html',
      trusted: true, loopbackCommand: secretCmd, loopbackPort: 49212,
    });
    let thrownMsg = '';
    try { failHost.launchLoopback('fail.plug'); } catch (e) { thrownMsg = e instanceof Error ? e.message : String(e); }
    expect(thrownMsg).toContain('fail.plug');
    expect(thrownMsg).not.toContain(plugDir);
    expect(thrownMsg).not.toContain(secretCmd);
  });

  it('rejects raw #fragment, control chars, protocol-mismatched origin; allows ..foo while blocking ../', () => {
    const plugDir = mkTmp('bf-edge-url-');
    fs.mkdirSync(path.join(plugDir, '..foo'), { recursive: true });
    fs.mkdirSync(path.join(plugDir, 'sub'), { recursive: true });
    fs.writeFileSync(path.join(plugDir, 'index.html'), '<h1>ok</h1>');
    fs.writeFileSync(path.join(plugDir, '..foo', 'bar.js'), 'console.log(1);');
    fs.writeFileSync(path.join(plugDir, '..hidden.css'), 'body{}');

    const host = new PluginHost();
    host.registerManifest({
      id: 'url.plug', name: 'Url', version: '1.0.0', rootDir: plugDir, entry: 'index.html',
      trusted: true, allowedOrigins: ['http://127.0.0.1:41689'],
    });

    // Strict origin protocol + host matching
    expect(host.resolveProtocolRequest('bfplugin://url.plug/index.html', 'http://127.0.0.1:41689').statusCode).toBe(200);
    expect(host.resolveProtocolRequest('bfplugin://url.plug/index.html', 'https://127.0.0.1:41689').statusCode).toBe(403);
    expect(host.resolveProtocolRequest('bfplugin://url.plug/index.html', 'http://127.0.0.1:41691').statusCode).toBe(403);
    expect(host.resolveProtocolRequest('bfplugin://url.plug/index.html', 'http://127.0.0.1:41689/sub').statusCode).toBe(403);

    // Raw #fragment (including trailing empty #) -> 400
    expect(host.resolveProtocolRequest('bfplugin://url.plug/index.html#sec', 'http://127.0.0.1:41689').statusCode).toBe(400);
    expect(host.resolveProtocolRequest('bfplugin://url.plug/index.html#', 'http://127.0.0.1:41689').statusCode).toBe(400);

    // Control characters / null bytes (raw & percent-encoded) -> 400
    expect(host.resolveProtocolRequest('bfplugin://url.plug/index.html\x00', 'http://127.0.0.1:41689').statusCode).toBe(400);
    expect(host.resolveProtocolRequest('bfplugin://url.plug/index.html%00.js', 'http://127.0.0.1:41689').statusCode).toBe(400);
    expect(host.resolveProtocolRequest('bfplugin://url.plug/index.html%0a', 'http://127.0.0.1:41689').statusCode).toBe(400);

    // Legitimate leading double-dot dir/file names (..foo) -> 200; real traversal (../, %2e%2e) -> 403
    expect(host.resolveProtocolRequest('bfplugin://url.plug/..foo/bar.js', 'http://127.0.0.1:41689').statusCode).toBe(200);
    expect(host.resolveProtocolRequest('bfplugin://url.plug/..hidden.css', 'http://127.0.0.1:41689').statusCode).toBe(200);
    expect(host.resolveProtocolRequest('bfplugin://url.plug/../secret.txt', 'http://127.0.0.1:41689').statusCode).toBe(403);
    expect(host.resolveProtocolRequest('bfplugin://url.plug/%2e%2e/secret.txt', 'http://127.0.0.1:41689').statusCode).toBe(403);
    expect(host.resolveProtocolRequest('bfplugin://url.plug/sub/..?a=1', 'http://127.0.0.1:41689').statusCode).toBe(403);
  });

  it('rejects plugin loopbackPort colliding with reserved Core ports in registerManifest, launchLoopback, and bootstrap', async () => {
    const plugDir = mkTmp('bf-edge-port-');
    fs.writeFileSync(path.join(plugDir, 'index.html'), '<h1>ok</h1>');
    const spawnFn = vi.fn(() => makeStubbornChild(9301, true).child);

    // 1. Direct registerManifest conflict
    const host = new PluginHost({ spawnFn, reservedPorts: [42188, 42189] });
    expect(() => host.registerManifest({
      id: 'port.conflict', name: 'Conflict', version: '1.0.0', rootDir: plugDir, entry: 'index.html',
      trusted: true, loopbackCommand: 'node', loopbackPort: 42188,
    })).toThrow(/conflicts with core/i);

    // 2. Late reserved port -> launchLoopback rejects without spawning and without leaking paths
    host.registerManifest({
      id: 'port.late', name: 'Late', version: '1.0.0', rootDir: plugDir, entry: 'index.html',
      trusted: true, loopbackCommand: path.join(plugDir, 'srv'), loopbackPort: 49300,
    });
    host.addReservedPorts([49300]);
    let errMsg = '';
    try { host.launchLoopback('port.late'); } catch (e) { errMsg = e instanceof Error ? e.message : String(e); }
    expect(errMsg).toMatch(/conflicts with core/i);
    expect(errMsg).not.toContain(plugDir);
    expect(spawnFn).not.toHaveBeenCalled();

    // 3. discoverAndLoadPlugins skips conflicting plugin gracefully; launchElectronRuntime wires Core ports
    const resDir = mkTmp('bf-edge-rt-res-');
    const dataDir = mkTmp('bf-edge-rt-data-');
    const entryDir = path.join(resDir, 'app', 'shell', 'common');
    const badPlug = path.join(resDir, 'plugins', 'bad-port');
    const okPlug = path.join(resDir, 'plugins', 'ok-plug');
    fs.mkdirSync(path.join(resDir, 'bin'), { recursive: true });
    fs.mkdirSync(path.join(resDir, 'ui'), { recursive: true });
    fs.mkdirSync(entryDir, { recursive: true });
    fs.mkdirSync(badPlug, { recursive: true });
    fs.mkdirSync(okPlug, { recursive: true });
    fs.writeFileSync(path.join(resDir, 'bin', 'botflow-core.exe'), 'MZ');
    fs.writeFileSync(path.join(resDir, 'ui', 'index.html'), '<h1>ui</h1>');
    fs.writeFileSync(path.join(entryDir, 'preload-entry.cjs'), '');
    fs.writeFileSync(path.join(badPlug, 'index.html'), '<h1>bad</h1>');
    fs.writeFileSync(path.join(badPlug, 'manifest.json'), JSON.stringify({
      id: 'bad-port', name: 'BadPort', version: '1.0.0', entry: 'index.html', trusted: true, loopbackCommand: 'node', loopbackPort: 42190,
    }));
    fs.writeFileSync(path.join(okPlug, 'index.html'), '<h1>ok</h1>');
    fs.writeFileSync(path.join(okPlug, 'manifest.json'), JSON.stringify({
      id: 'ok-plug', name: 'OkPlug', version: '1.0.0', entry: 'index.html', trusted: true,
    }));

    const standaloneHost = new PluginHost({ reservedPorts: [42190] });
    expect(discoverAndLoadPlugins(standaloneHost, { resourcesDir: resDir, dataDir })).toBe(1);
    expect(standaloneHost.listPlugins().map((p) => p.id)).toEqual(['ok-plug']);

    class FakeWin { constructor() { return makeFakeWindow() as unknown as FakeWin; } }
    const fakeEl: ElectronModuleLike = {
      app: {
        isPackaged: false, whenReady: async () => {}, requestSingleInstanceLock: () => true,
        on: vi.fn(), quit: vi.fn(), getPath: () => mkTmp('bf-edge-ud-'), setPath: vi.fn(),
      },
      BrowserWindow: FakeWin as unknown as ElectronModuleLike['BrowserWindow'],
      ipcMain: { handle: vi.fn(), on: vi.fn() },
      Menu: { buildFromTemplate: (t) => t, setApplicationMenu: vi.fn() },
      Tray: vi.fn() as unknown as ElectronModuleLike['Tray'],
      dialog: { showErrorBox: vi.fn(), showOpenDialog: async () => ({ canceled: true, filePaths: [] }) },
      shell: { openExternal: async () => {}, openPath: async () => '' },
      protocol: { registerSchemesAsPrivileged: vi.fn(), handle: vi.fn() },
    };
    const running = await launchElectronRuntime(fakeEl, {
      resourcesDir: resDir, entryDir, argv: ['--port', '42190'],
      env: { BOTFLOW_DATA_DIR: dataDir }, skipManifestCheck: true,
      spawnCoreFn: () => makeStubbornChild(9302, true).child,
    });
    expect(running).not.toBeNull();
    expect(running!.plugins.listPlugins().map((p) => p.id)).toEqual(['ok-plug']);
    await running!.shutdown();
  });
});

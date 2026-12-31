import { execFileSync, spawnSync } from 'node:child_process';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { EventEmitter } from 'node:events';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { verifyReleaseManifest } from '../common/core-supervisor.js';
import type { AppLike, BoundsRect, BrowserWindowLike, PlatformAdapter, TrayLike } from '../common/index.js';
import { bootstrapShell } from '../common/main.js';
import { resolveLinuxTrayIconPath } from '../plat/linux/tray_linux.js';
import { linuxPlatformAdapter, revealLinuxWindow, type X11EwmhRunner } from '../plat/linux/window_linux.js';
import { macPlatformAdapter } from '../plat/mac/window_mac.js';

function resolvePythonBin(): string {
  const candidates: string[] = [];
  if (process.platform === 'win32') {
    const sysRoot = process.env.SYSTEMDRIVE
      ? `${process.env.SYSTEMDRIVE}${path.sep}`
      : path.parse(process.env.SystemRoot || process.cwd()).root;
    const msysRoot = process.env.MSYS2_ROOT || path.join(sysRoot, 'msys64');
    candidates.push(
      path.join(msysRoot, 'ucrt64', 'bin', 'python.exe'),
      path.join(msysRoot, 'usr', 'bin', 'python3.exe'),
    );
    for (const tool of ['python3', 'python']) {
      const whereRes = spawnSync('where', [tool], { encoding: 'utf8', stdio: 'pipe' });
      if (!whereRes.error && whereRes.status === 0 && whereRes.stdout) {
        for (const line of whereRes.stdout.split(/\r?\n/)) {
          const p = line.trim();
          if (p && !/\\WindowsApps\\/i.test(p)) candidates.push(p);
        }
      }
    }
    candidates.push('python', 'python3');
  } else {
    candidates.push('python3', 'python');
  }
  for (const cand of candidates) {
    if (path.isAbsolute(cand) && !fs.existsSync(cand)) continue;
    const probe = spawnSync(cand, ['--version'], { stdio: 'pipe' });
    if (!probe.error && probe.status === 0) return cand;
  }
  throw new Error('No working python3/python executable found');
}

describe('S5b Desktop Fixes (DEF-S5B-LWD-01..04): Manifest 3-OS, GNOME XWayland, Tray Icon Fallback & COPYFILE_DISABLE', () => {
  const tmpRoots: string[] = [];

  function mkTmp(prefix: string): string {
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), prefix));
    tmpRoots.push(dir);
    return dir;
  }

  afterEach(() => {
    vi.useRealTimers();
    while (tmpRoots.length > 0) {
      fs.rmSync(tmpRoots.pop()!, { recursive: true, force: true });
    }
  });

  it('DEF-S5B-LWD-01: verifyReleaseManifest passes on macOS (.app/Contents/Resources), Linux (<AppDir>/resources), and Windows (<InstallDir>/resources)', () => {
    // 1) macOS: BotFlow.app/Contents/Resources with bundleRoot = parent of BotFlow.app
    const macRoot = mkTmp('bf-lwd-mac-');
    const macRes = path.join(macRoot, 'BotFlow.app', 'Contents', 'Resources');
    const macHelpers = path.join(macRoot, 'BotFlow.app', 'Contents', 'Helpers');
    fs.mkdirSync(path.join(macRes, 'bin'), { recursive: true });
    fs.mkdirSync(macHelpers, { recursive: true });
    fs.writeFileSync(path.join(macRes, 'bin', 'botflow-core'), 'core');
    fs.writeFileSync(path.join(macHelpers, 'cua-driver'), 'cua');
    fs.writeFileSync(
      path.join(macRes, 'release-manifest.json'),
      JSON.stringify({
        files: {
          'BotFlow.app/Contents/Resources/bin/botflow-core': 'a',
          'BotFlow.app/Contents/Helpers/cua-driver': 'b',
        },
      }),
    );
    expect(verifyReleaseManifest(macRes, 'release-manifest.json', 'darwin')).toEqual({
      ok: true,
      missing: [],
      manifestPath: path.join(macRes, 'release-manifest.json'),
    });

    // 2) Linux: <AppDir>/resources with bundleRoot = <AppDir>
    const lnxRoot = mkTmp('bf-lwd-lnx-');
    const lnxRes = path.join(lnxRoot, 'resources');
    fs.mkdirSync(path.join(lnxRes, 'bin'), { recursive: true });
    fs.mkdirSync(path.join(lnxRes, 'app', 'ui'), { recursive: true });
    fs.writeFileSync(path.join(lnxRes, 'bin', 'botflow-core'), 'elf-core');
    fs.writeFileSync(path.join(lnxRes, 'app', 'ui', 'index.html'), '<html/>');
    fs.writeFileSync(path.join(lnxRoot, 'AppRun'), '#!/bin/sh');
    fs.writeFileSync(
      path.join(lnxRes, 'release-manifest.json'),
      JSON.stringify({
        files: {
          'resources/bin/botflow-core': 'a',
          'resources/app/ui/index.html': 'b',
          'AppRun': 'c',
        },
      }),
    );
    expect(verifyReleaseManifest(lnxRes, 'release-manifest.json', 'linux')).toEqual({
      ok: true,
      missing: [],
      manifestPath: path.join(lnxRes, 'release-manifest.json'),
    });

    // 3) Windows: <InstallDir>/resources with bundleRoot = <InstallDir>
    const winRoot = mkTmp('bf-lwd-win-');
    const winRes = path.join(winRoot, 'resources');
    fs.mkdirSync(path.join(winRes, 'bin'), { recursive: true });
    fs.writeFileSync(path.join(winRes, 'bin', 'botflow-core.exe'), 'pe-core');
    fs.writeFileSync(path.join(winRoot, 'BotFlow.exe'), 'pe-electron');
    fs.writeFileSync(
      path.join(winRes, 'release-manifest.json'),
      JSON.stringify({
        files: {
          'resources/bin/botflow-core.exe': 'a',
          'BotFlow.exe': 'b',
        },
      }),
    );
    expect(verifyReleaseManifest(winRes, 'release-manifest.json', 'win32')).toEqual({
      ok: true,
      missing: [],
      manifestPath: path.join(winRes, 'release-manifest.json'),
    });

    // Missing entry still fails closed
    fs.writeFileSync(
      path.join(winRes, 'release-manifest.json'),
      JSON.stringify({ files: { 'resources/bin/missing.exe': 'x' } }),
    );
    const bad = verifyReleaseManifest(winRes, 'release-manifest.json', 'win32');
    expect(bad.ok).toBe(false);
    expect(bad.missing).toEqual(['resources/bin/missing.exe']);
  });

  it('DEF-S5B-LWD-02: GNOME XWayland minimize->openMain uses EWMH Step-1 (0 hide when direct restore succeeds) and 160ms hide->restore->show + 40ms bounds restore when unfocused Iconic sticks', () => {
    vi.useFakeTimers();
    const origEnv = { ...process.env };
    const origArgv = [...process.argv];
    try {
      process.env.XDG_SESSION_TYPE = 'x11';
      delete process.env.WAYLAND_DISPLAY;
      delete process.env.BOTFLOW_OZONE_PLATFORM;
      process.env.DISPLAY = ':0';
      process.argv = ['electron'];

      const handleBuf = Buffer.alloc(8);
      handleBuf.writeUInt32LE(0x1000004, 0);

      // Case A: Step-1 direct restore succeeds -> hide() MUST NOT be called even after 160ms
      let directMin = true;
      const directHide = vi.fn();
      const directWin: BrowserWindowLike = {
        webContents: {
          send: vi.fn(), setZoomFactor: vi.fn(), getZoomFactor: () => 1, getURL: () => '',
          loadURL: vi.fn(), capturePage: vi.fn(async () => ({ toDataURL: () => '' })), executeJavaScript: vi.fn(async () => undefined),
        },
        show: vi.fn(), hide: directHide, focus: vi.fn(),
        restore: vi.fn(() => { directMin = false; }),
        moveTop: vi.fn(), setSkipTaskbar: vi.fn(), minimize: vi.fn(), maximize: vi.fn(), unmaximize: vi.fn(),
        isMaximized: () => false, isMinimized: () => directMin, isVisible: () => !directMin, isDestroyed: () => false,
        getBounds: () => ({ x: 100, y: 175, width: 1280, height: 820 }),
        getNativeWindowHandle: () => handleBuf,
        close: vi.fn(), destroy: vi.fn(), on: vi.fn(),
      };
      const cmds: Array<{ cmd: string; args: readonly string[] }> = [];
      const runner: X11EwmhRunner = (cmd, args, onErr) => {
        cmds.push({ cmd, args });
        if (cmd === 'wmctrl') onErr?.(Object.assign(new Error('ENOENT'), { code: 'ENOENT' }));
        else onErr?.(null);
      };
      revealLinuxWindow(directWin, true, runner);
      expect(directHide).not.toHaveBeenCalled();
      expect(cmds).toEqual([
        { cmd: 'wmctrl', args: ['-i', '-r', '0x1000004', '-b', 'remove,hidden'] },
        { cmd: 'xdotool', args: ['windowmap', '16777220', 'windowactivate', '16777220'] },
      ]);
      vi.advanceTimersByTime(200);
      expect(directHide).not.toHaveBeenCalled();

      // Case B: Headless GNOME 50.1 unfocused Iconic sticks through Step-1 -> 160ms hide->origRestore->show + restoreBounds (sync + 40ms settle) restores exact Y=146 (0 drift!)
      let bounds: BoundsRect = { x: 80, y: 146, width: 1280, height: 820 };
      let minimized = false;
      let visible = true;
      let withdrewOnce = false;
      const calls: string[] = [];
      const listeners = new Map<string, Array<(...args: unknown[]) => void>>();
      const emit = (ev: string) => { for (const fn of listeners.get(ev) ?? []) fn(); };

      const stuckWin: BrowserWindowLike & { setBounds: (b: BoundsRect) => void } = {
        webContents: {
          send: vi.fn(), setZoomFactor: vi.fn(), getZoomFactor: () => 1, getURL: () => '',
          loadURL: vi.fn(), capturePage: vi.fn(async () => ({ toDataURL: () => '' })), executeJavaScript: vi.fn(async () => undefined),
        },
        hide: vi.fn(() => { calls.push('hide'); withdrewOnce = true; visible = false; emit('hide'); }),
        restore: vi.fn(() => {
          calls.push('origRestore');
          if (withdrewOnce) minimized = false; // Mutter only un-minimizes after XWithdrawWindow
        }),
        show: vi.fn(() => {
          calls.push('show');
          if (!minimized) {
            visible = true;
            bounds = { ...bounds, y: bounds.y - 37 }; // Simulate GNOME 50.1 -37px SSD shift on remap
            emit('show');
          }
        }),
        moveTop: vi.fn(() => { calls.push('moveTop'); }),
        focus: vi.fn(() => { calls.push('focus'); }),
        setSkipTaskbar: vi.fn(),
        minimize: vi.fn(() => { minimized = true; visible = false; emit('minimize'); }),
        maximize: vi.fn(), unmaximize: vi.fn(),
        isMaximized: () => false, isMinimized: () => minimized, isVisible: () => visible, isDestroyed: () => false,
        getBounds: () => ({ ...bounds }),
        setBounds: vi.fn((next: BoundsRect) => { calls.push(`setBounds:${next.y}`); bounds = { ...next }; }),
        getNativeWindowHandle: () => handleBuf,
        close: vi.fn(), destroy: vi.fn(),
        on: (ev, fn) => { const list = listeners.get(ev) ?? []; list.push(fn); listeners.set(ev, list); },
      };

      linuxPlatformAdapter.attachWindowEvents(stuckWin);
      stuckWin.minimize();
      calls.length = 0;

      // Step-1 runs at 0ms: no hide(), but unfocused Iconic stays minimized
      revealLinuxWindow(stuckWin, true, runner);
      expect(calls).not.toContain('hide');
      expect(minimized).toBe(true);

      // At 160ms fallback: hide() -> origRestore() -> show() -> restoreBounds() immediately fixes -37px drift!
      calls.length = 0;
      vi.advanceTimersByTime(160);
      expect(calls.slice(0, 4)).toEqual(['hide', 'origRestore', 'show', 'setBounds:146']);
      expect(minimized).toBe(false);
      expect(visible).toBe(true);
      expect(bounds).toEqual({ x: 80, y: 146, width: 1280, height: 820 });

      // Simulate Mutter async -37px decoration shift at +20ms -> +40ms settle timer fixes it cleanly!
      vi.advanceTimersByTime(20);
      bounds = { ...bounds, y: bounds.y - 37 };
      emit('move');
      expect(bounds.y).toBe(109);
      vi.advanceTimersByTime(20);
      expect(bounds).toEqual({ x: 80, y: 146, width: 1280, height: 820 });
    } finally {
      process.env = { ...origEnv };
      process.argv = [...origArgv];
    }
  });

  it('DEF-S5B-LWD-03: resolveLinuxTrayIconPath prefers icons/botflow-256.png, falls back to icons/app-icon.png, and activates TrayManager via bootstrapShell', async () => {
    const resDir = mkTmp('bf-lwd-tray-');
    const iconsDir = path.join(resDir, 'icons');
    fs.mkdirSync(iconsDir, { recursive: true });
    const fallbackPng = path.join(iconsDir, 'app-icon.png');
    fs.writeFileSync(fallbackPng, 'png-bytes');

    expect(resolveLinuxTrayIconPath(resDir)).toBe(fallbackPng);

    // bootstrapShell uses adapter.resolveTrayIconPath so tray activates with app-icon.png fallback
    let seenIconPath = '';
    const app: AppLike = { requestSingleInstanceLock: () => true, getPath: () => resDir, quit: vi.fn(), on: vi.fn() };
    const tray: TrayLike = { setToolTip: vi.fn(), setContextMenu: vi.fn(), on: vi.fn(), destroy: vi.fn() };
    const win: BrowserWindowLike = {
      webContents: {
        send: vi.fn(), setZoomFactor: vi.fn(), getZoomFactor: () => 1, getURL: () => '',
        loadURL: vi.fn(), capturePage: vi.fn(async () => ({ toDataURL: () => '' })), executeJavaScript: vi.fn(async () => undefined),
      },
      show: vi.fn(), hide: vi.fn(), focus: vi.fn(), restore: vi.fn(), minimize: vi.fn(),
      maximize: vi.fn(), unmaximize: vi.fn(), isMaximized: () => false, isMinimized: () => false,
      isVisible: () => true, isDestroyed: () => false, close: vi.fn(), destroy: vi.fn(), on: vi.fn(),
    };
    const adapter: PlatformAdapter = {
      ...linuxPlatformAdapter,
      supportsTray: () => true,
      prelaunchCheck: () => ({ ok: true, warnings: [], errors: [] }),
      resolveCoreBinaryPath: () => path.join(resDir, 'botflow-core'),
    };
    const shell = bootstrapShell({
      app,
      ipcMain: { handle: vi.fn() },
      createWindow: () => win,
      createView: vi.fn() as never,
      createTray: (p) => { seenIconPath = p; return fs.existsSync(p) ? tray : null; },
      buildMenu: (t) => t,
      showErrorBox: vi.fn(),
      openFileDialog: async () => [],
      openDirDialog: async () => null,
      openExternalPath: async () => {},
      resourcesDir: resDir,
      preloadPath: path.join(resDir, 'preload.cjs'),
      uiEntryUrl: 'file:///ui/index.html',
      argv: ['--isolated', '--data-dir', path.join(resDir, 'data')],
      adapter,
      skipManifestCheck: true,
      disableBrowserBridge: true,
      spawnCoreFn: () => {
        const ee = new EventEmitter();
        return Object.assign(ee, {
          pid: 99993,
          stdin: { write: vi.fn(), end: vi.fn() },
          stdout: new EventEmitter(),
          stderr: new EventEmitter(),
          kill: vi.fn(() => { ee.emit('exit', 0, null); return true; }),
        }) as never;
      },
    });
    expect(shell).not.toBeNull();
    expect(seenIconPath).toBe(fallbackPng);
    expect(shell!.tray.isTrayActive).toBe(true);
    await shell!.shutdown();

    // When botflow-256.png exists, it takes priority over app-icon.png
    const primaryPng = path.join(iconsDir, 'botflow-256.png');
    fs.writeFileSync(primaryPng, 'png-256');
    expect(resolveLinuxTrayIconPath(resDir)).toBe(primaryPng);
  });

  it('DEF-S5B-LWD-04: build_linux.sh enforces COPYFILE_DISABLE=1 and stage_desktop_payload.py excludes host templates & AppleDouble', () => {
    const repoRoot = path.resolve(process.cwd(), '../../..');
    const buildLinux = fs.readFileSync(path.join(repoRoot, 'packaging/linux/build_linux.sh'), 'utf8');
    expect(buildLinux).toContain('export COPYFILE_DISABLE=1');
    const stagePy = fs.readFileSync(path.join(repoRoot, 'packaging/common/stage_desktop_payload.py'), 'utf8');
    expect(stagePy).toContain('botflow-core.service');
    expect(stagePy).toContain('installer.nsi');
    expect(stagePy).toContain('GNU_FORMAT');
    expect(stagePy).toContain('botflow-256.png');
  });

  it('DEF-S5B-LWD-05: stage_desktop_payload.py emits executable AppRun + botflow alias, 0 AppleDouble, and verifyReleaseManifest passes', () => {
    const repoRoot = path.resolve(process.cwd(), '../../..');
    const tmp = mkTmp('bf-lwd-05-');
    const coreDir = path.join(tmp, 'core');
    const uiDir = path.join(tmp, 'ui');
    const shellDir = path.join(tmp, 'shell', 'common');
    const outDir = path.join(tmp, 'out');
    fs.mkdirSync(coreDir, { recursive: true });
    fs.mkdirSync(uiDir, { recursive: true });
    fs.mkdirSync(shellDir, { recursive: true });
    fs.writeFileSync(path.join(coreDir, 'botflow-core'), 'elf-core');
    fs.writeFileSync(path.join(coreDir, 'botflow-cli'), 'elf-cli');
    const afarBin = path.join(tmp, 'afar-host');
    fs.writeFileSync(afarBin, 'elf-afar');
    fs.writeFileSync(path.join(uiDir, 'index.html'), '<html></html>');
    fs.writeFileSync(path.join(shellDir, 'electron-entry.js'), 'export {};');

    const pythonBin = resolvePythonBin();
    execFileSync(pythonBin, [
      path.join(repoRoot, 'packaging/common/stage_desktop_payload.py'),
      '--platform', 'linux-x64',
      '--repo-root', repoRoot,
      '--core-dir', coreDir,
      '--afar-host', afarBin,
      '--ui-dist', uiDir,
      '--shell-dist', path.join(tmp, 'shell'),
      '--out-dir', outDir,
      '--version', '3.0.0',
    ]);

    const payloadDir = path.join(outDir, 'BotFlow-3.0.0-linux-x64-payload');
    const apprunPath = path.join(payloadDir, 'AppRun');
    const aliasPath = path.join(payloadDir, 'botflow');
    expect(fs.existsSync(apprunPath)).toBe(true);
    expect(fs.existsSync(aliasPath)).toBe(true);
    if (process.platform !== 'win32') {
      expect((fs.statSync(apprunPath).mode & 0o111) !== 0).toBe(true);
      expect((fs.statSync(aliasPath).mode & 0o111) !== 0).toBe(true);
    }

    const apprunText = fs.readFileSync(apprunPath, 'utf8');
    expect(apprunText).toContain('--no-sandbox');
    expect(apprunText).toContain('chrome-sandbox');
    expect(apprunText).toContain('XDG_STATUS_NOTIFIER=1');
    expect(apprunText).toContain('${HERE}/BotFlow');
    expect(fs.readFileSync(aliasPath, 'utf8')).toContain('exec "${HERE}/AppRun" "$@"');

    const check = verifyReleaseManifest(path.join(payloadDir, 'resources'), 'release-manifest.json', 'linux');
    expect(check.ok).toBe(true);
    expect(check.missing).toEqual([]);

    const tarPath = path.join(outDir, 'BotFlow-3.0.0-linux-x64-payload.tar.gz');
    const tarInspect = JSON.parse(
      execFileSync(
        pythonBin,
        [
          '-c',
          'import json, sys, tarfile\nwith tarfile.open(sys.argv[1], "r:gz") as tf:\n  print(json.dumps([{"name": m.name, "mode": m.mode} for m in tf.getmembers()]))',
          tarPath,
        ],
        { encoding: 'utf8' },
      ),
    ) as Array<{ name: string; mode: number }>;
    const tarByName = new Map(tarInspect.map((m) => [m.name, m.mode]));
    expect(tarByName.has('BotFlow-3.0.0-linux-x64-payload/AppRun')).toBe(true);
    expect(tarByName.has('BotFlow-3.0.0-linux-x64-payload/botflow')).toBe(true);
    if (process.platform !== 'win32') {
      expect(((tarByName.get('BotFlow-3.0.0-linux-x64-payload/AppRun') ?? 0) & 0o111) !== 0).toBe(true);
      expect(((tarByName.get('BotFlow-3.0.0-linux-x64-payload/botflow') ?? 0) & 0o111) !== 0).toBe(true);
    } else {
      const stageSrc = fs.readFileSync(path.join(repoRoot, 'packaging/common/stage_desktop_payload.py'), 'utf8');
      expect(stageSrc).toContain('0o755');
    }
    expect(tarInspect.some((m) => m.name.includes('/._') || m.name.startsWith('._'))).toBe(false);
  });

  it('DEF-S5B-LWD-06: Linux GNOME XWayland hide -> revealLinuxWindow restores exact bounds with 0 -37px Y drift (sync + 40ms async settle)', () => {
    vi.useFakeTimers();
    const origEnv = { ...process.env };
    const origArgv = [...process.argv];
    try {
      process.env.XDG_SESSION_TYPE = 'x11';
      delete process.env.WAYLAND_DISPLAY;
      delete process.env.BOTFLOW_OZONE_PLATFORM;
      process.env.DISPLAY = ':0';
      process.argv = ['electron'];

      let visible = true;
      let bounds: BoundsRect = { x: 100, y: 175, width: 1280, height: 820 };
      const listeners = new Map<string, Array<(...args: unknown[]) => void>>();
      const emit = (ev: string) => { for (const fn of listeners.get(ev) ?? []) fn(); };

      const setBounds = vi.fn((next: BoundsRect) => { bounds = { ...next }; });
      const win: BrowserWindowLike & { setBounds: (b: BoundsRect) => void } = {
        webContents: {
          send: vi.fn(), setZoomFactor: vi.fn(), getZoomFactor: () => 1, getURL: () => '',
          loadURL: vi.fn(), capturePage: vi.fn(async () => ({ toDataURL: () => '' })), executeJavaScript: vi.fn(async () => undefined),
        },
        show: vi.fn(() => {
          visible = true;
          // Simulate GNOME Mutter synchronous -37px SSD titlebar offset on X11 show()
          bounds = { ...bounds, y: bounds.y - 37 };
          emit('show');
        }),
        hide: vi.fn(() => { visible = false; emit('hide'); }),
        focus: vi.fn(), restore: vi.fn(), moveTop: vi.fn(), setSkipTaskbar: vi.fn(),
        minimize: vi.fn(), maximize: vi.fn(), unmaximize: vi.fn(),
        isMaximized: () => false, isMinimized: () => false, isVisible: () => visible, isDestroyed: () => false,
        getBounds: () => ({ ...bounds }),
        setBounds,
        close: vi.fn(() => emit('close')),
        destroy: vi.fn(),
        on: (ev, fn) => { const list = listeners.get(ev) ?? []; list.push(fn); listeners.set(ev, list); },
      };

      linuxPlatformAdapter.attachWindowEvents(win);

      // User moves window to (120, 175) then hides it
      bounds = { x: 120, y: 175, width: 1280, height: 820 };
      emit('move');
      win.hide();
      expect(visible).toBe(false);

      // Reveal hidden window -> sync -37px shift is immediately corrected back to y=175
      revealLinuxWindow(win, true);
      expect(bounds).toEqual({ x: 120, y: 175, width: 1280, height: 820 });

      // Simulate Mutter asynchronous -37px decoration shift at +20ms (even if it emits 'move')
      vi.advanceTimersByTime(20);
      bounds = { ...bounds, y: bounds.y - 37 };
      emit('move');
      expect(bounds.y).toBe(138);

      // At +40ms settle check, exact saved bounds are restored cleanly (0 drift!)
      vi.advanceTimersByTime(20);
      expect(bounds).toEqual({ x: 120, y: 175, width: 1280, height: 820 });

      // After settle completes, subsequent user hide cancels any timer safely
      win.hide();
      revealLinuxWindow(win, true);
      win.hide();
      bounds = { x: 120, y: 138, width: 1280, height: 820 };
      vi.advanceTimersByTime(50);
      expect(bounds.y).toBe(138); // did not mutate while hidden
    } finally {
      process.env = { ...origEnv };
      process.argv = [...origArgv];
    }
  });

  it('DEF-S5B-LWD-07: macOS build_mac.sh embeds 22x22 & 44x44 icons/trayTemplate*.png matching macPlatformAdapter.trayIconRelPath', () => {
    const repoRoot = path.resolve(process.cwd(), '../../..');
    expect(macPlatformAdapter.trayIconRelPath).toBe('icons/trayTemplate.png');
    const buildMac = fs.readFileSync(path.join(repoRoot, 'packaging/mac/build_mac.sh'), 'utf8');
    expect(buildMac).toContain('icons/trayTemplate.png');
    expect(buildMac).toContain('icons/trayTemplate@2x.png');

    // Verify verifyReleaseManifest passes when macOS release-manifest.json includes icons/trayTemplate.png
    const macRoot = mkTmp('bf-lwd-07-');
    const macRes = path.join(macRoot, 'BotFlow.app', 'Contents', 'Resources');
    fs.mkdirSync(path.join(macRes, 'icons'), { recursive: true });
    fs.writeFileSync(path.join(macRes, 'icons', 'trayTemplate.png'), 'png22');
    fs.writeFileSync(path.join(macRes, 'icons', 'trayTemplate@2x.png'), 'png44');
    fs.writeFileSync(
      path.join(macRes, 'release-manifest.json'),
      JSON.stringify({
        files: {
          'BotFlow.app/Contents/Resources/icons/trayTemplate.png': 'a',
          'BotFlow.app/Contents/Resources/icons/trayTemplate@2x.png': 'b',
        },
      }),
    );
    expect(verifyReleaseManifest(macRes, 'release-manifest.json', 'darwin')).toEqual({
      ok: true,
      missing: [],
      manifestPath: path.join(macRes, 'release-manifest.json'),
    });
  });
});

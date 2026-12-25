import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { describe, expect, it, vi } from 'vitest';
import {
  IPC_CHANNELS,
  isValidVoiceGlobalAccelerator,
  registerIpcHandlers,
  type IpcMainLike,
  type ShellBridgeHandlers,
} from '../common/ipc-bridge.js';
import { bootstrapShell } from '../common/main.js';
import { createPreloadApi, exposeBfHost, type IpcRendererLike } from '../common/preload.js';
import type { AppLike, BrowserWindowLike, PlatformAdapter } from '../common/index.js';

describe('BF-628 Electron global voice shortcut IPC (wired on window.bfHost)', () => {
  it('validates strict accelerator whitelist and rejects malformed inputs in registerIpcHandlers', async () => {
    expect(isValidVoiceGlobalAccelerator('Alt+A')).toBe(true);
    expect(isValidVoiceGlobalAccelerator('Control+Shift+V')).toBe(true);
    expect(isValidVoiceGlobalAccelerator('F8')).toBe(true);
    expect(isValidVoiceGlobalAccelerator('Alt+A\nEvil')).toBe(false);
    expect(isValidVoiceGlobalAccelerator('javascript:alert(1)')).toBe(false);
    expect(isValidVoiceGlobalAccelerator('')).toBe(false);

    const registered = new Map<string, (...a: unknown[]) => unknown>();
    const ipcMain: IpcMainLike = {
      handle(ch, fn) {
        registered.set(ch, fn);
      },
    };
    const setVoiceSpy = vi.fn(async () => ({ ok: true }));
    registerIpcHandlers(ipcMain, {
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
      setVoiceGlobalShortcut: setVoiceSpy,
    } as ShellBridgeHandlers);

    const handler = registered.get(IPC_CHANNELS.setVoiceGlobalShortcut)!;
    expect(handler).toBeTypeOf('function');
    expect(await handler({}, 'bad;cmd')).toEqual({
      ok: false,
      code: 'INVALID_ACCELERATOR',
      error: 'Invalid voice shortcut accelerator',
    });
    expect(setVoiceSpy).not.toHaveBeenCalled();

    expect(await handler({}, 'Alt+A')).toEqual({ ok: true });
    expect(setVoiceSpy).toHaveBeenCalledWith('Alt+A');
    expect(await handler({}, null)).toEqual({ ok: true });
    expect(setVoiceSpy).toHaveBeenCalledWith(null);
  });

  it('exposes setVoiceGlobalShortcut and onVoiceHotkeyTriggered on window.bfHost (preload)', async () => {
    const listeners = new Map<string, Set<(_e: unknown, ...a: unknown[]) => void>>();
    const invoked: Array<{ ch: string; args: unknown[] }> = [];
    const ipc: IpcRendererLike = {
      async invoke(ch, ...args) {
        invoked.push({ ch, args });
        return { ok: true };
      },
      on(ch, fn) {
        let s = listeners.get(ch);
        if (!s) {
          s = new Set();
          listeners.set(ch, s);
        }
        s.add(fn);
      },
      removeListener(ch, fn) {
        listeners.get(ch)?.delete(fn);
      },
    };
    const exposed: Record<string, unknown> = {};
    const api = exposeBfHost(
      { exposeInMainWorld: (k, v) => { exposed[k] = v; } },
      ipc,
      {
        windowChromeStyle: 'mac',
        apiBaseUrl: 'http://127.0.0.1:41689',
        wsUrl: 'ws://127.0.0.1:41689/ws',
        authToken: 'tok',
        isMainWindow: true,
      },
    );
    expect(Object.keys(exposed)).toEqual(['bfHost']);
    expect(await api.setVoiceGlobalShortcut('Alt+A')).toEqual({ ok: true });
    expect(invoked).toContainEqual({ ch: 'bf:setVoiceGlobalShortcut', args: ['Alt+A'] });

    const triggered = vi.fn();
    const unsub = api.onVoiceHotkeyTriggered(triggered);
    for (const fn of listeners.get('bf:voiceHotkeyTriggered') ?? []) fn({}, undefined);
    expect(triggered).toHaveBeenCalledTimes(1);
    unsub();
    for (const fn of listeners.get('bf:voiceHotkeyTriggered') ?? []) fn({}, undefined);
    expect(triggered).toHaveBeenCalledTimes(1);

    const api2 = createPreloadApi(ipc, {
      windowChromeStyle: 'win',
      apiBaseUrl: 'http://127.0.0.1:41689',
      wsUrl: 'ws://127.0.0.1:41689/ws',
      authToken: 'tok',
      isMainWindow: true,
    });
    expect(typeof api2.setVoiceGlobalShortcut).toBe('function');
  });

  it('registers, triggers reveal+IPC, reports GLOBAL_SHORTCUT_CONFLICT, and cleans up on will-quit/shutdown in bootstrapShell', async () => {
    const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'bf-voice-hk-'));
    try {
      const appListeners = new Map<string, Array<(...a: unknown[]) => void>>();
      const app: AppLike = {
        requestSingleInstanceLock: () => true,
        getPath: () => tmpDir,
        quit: vi.fn(),
        on(ev, fn) {
          const list = appListeners.get(ev) ?? [];
          list.push(fn);
          appListeners.set(ev, list);
        },
      };
      const ipcHandlers = new Map<string, (...a: unknown[]) => unknown>();
      const sent: Array<{ ch: string; args: unknown[] }> = [];
      const win: BrowserWindowLike = {
        webContents: {
          send: (ch, ...args) => { sent.push({ ch, args }); },
          setZoomFactor: vi.fn(),
          getZoomFactor: () => 1,
          getURL: () => '',
          loadURL: vi.fn(),
          capturePage: vi.fn(async () => ({})),
          executeJavaScript: vi.fn(async () => undefined),
        },
        show: vi.fn(),
        focus: vi.fn(),
        hide: vi.fn(),
        minimize: vi.fn(),
        maximize: vi.fn(),
        unmaximize: vi.fn(),
        isMaximized: () => false,
        isMinimized: () => false,
        restore: vi.fn(),
        close: vi.fn(),
        destroy: vi.fn(),
        on: vi.fn(),
      };
      const shortcutCbs = new Map<string, () => void>();
      const unregisterSpy = vi.fn((accel: string) => { shortcutCbs.delete(accel); });
      const unregisterAllSpy = vi.fn(() => { shortcutCbs.clear(); });
      let rejectNext = false;
      const globalShortcut = {
        register: vi.fn((accel: string, cb: () => void) => {
          if (rejectNext) return false;
          shortcutCbs.set(accel, cb);
          return true;
        }),
        unregister: unregisterSpy,
        unregisterAll: unregisterAllSpy,
      };
      const adapter: PlatformAdapter = {
        chromeStyle: 'mac',
        coreBinaryName: 'botflow-core',
        trayIconRelPath: 'tray.png',
        supportsTray: () => false,
        prelaunchCheck: () => ({ ok: true, warnings: [], errors: [] }),
        resolveCoreBinaryPath: () => path.join(tmpDir, 'botflow-core'),
        buildWindowOptions: () => ({
          width: 1200,
          height: 800,
          webPreferences: {
            preload: '/tmp/p.cjs',
            contextIsolation: true,
            nodeIntegration: false,
            sandbox: true,
            webSecurity: true,
            allowRunningInsecureContent: false,
            backgroundThrottling: true,
          },
        }),
        attachWindowEvents: () => {},
      };
      const running = bootstrapShell({
        app,
        ipcMain: { handle: (ch, fn) => { ipcHandlers.set(ch, fn); } },
        globalShortcut,
        createWindow: () => win,
        createView: () => ({ webContents: win.webContents, setBounds() {}, setVisible() {} }),
        createTray: () => ({ setToolTip() {}, setContextMenu() {}, on() {}, destroy() {} }),
        buildMenu: () => null,
        showErrorBox: vi.fn(),
        openFileDialog: async () => [],
        openDirDialog: async () => null,
        openExternalPath: async () => {},
        resourcesDir: tmpDir,
        preloadPath: '/tmp/p.cjs',
        uiEntryUrl: 'file:///tmp/index.html',
        adapter,
        skipManifestCheck: true,
        disableBrowserBridge: true,
        spawnCoreFn: () => ({
          pid: 99999,
          killed: false,
          stdout: { on: () => {} },
          stderr: { on: () => {} },
          on: () => {},
          once: () => {},
          kill: () => true,
        }),
      });
      expect(running).toBeTruthy();

      const setFn = ipcHandlers.get(IPC_CHANNELS.setVoiceGlobalShortcut)!;
      expect(await setFn({}, 'Alt+A')).toEqual({ ok: true });
      shortcutCbs.get('Alt+A')?.();
      expect(win.show).toHaveBeenCalled();
      expect(win.focus).toHaveBeenCalled();
      expect(sent).toContainEqual({ ch: 'bf:voiceHotkeyTriggered', args: [] });

      // Conflict returns GLOBAL_SHORTCUT_CONFLICT and unregisters previous
      rejectNext = true;
      expect(await setFn({}, 'Alt+V')).toEqual({ ok: false, code: 'GLOBAL_SHORTCUT_CONFLICT' });
      expect(unregisterSpy).toHaveBeenCalledWith('Alt+A');

      // will-quit + shutdown clean up global shortcuts
      for (const fn of appListeners.get('will-quit') ?? []) fn();
      expect(unregisterAllSpy).toHaveBeenCalled();
      await running!.shutdown();
    } finally {
      fs.rmSync(tmpDir, { recursive: true, force: true });
    }
  });
});

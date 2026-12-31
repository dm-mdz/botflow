import { afterEach, describe, expect, it, vi } from 'vitest';
import type { BrowserWindowLike, MenuItemSpec, TrayLike } from '../common/index.js';
import { restoreLinuxTrayWindow, TrayManager } from '../common/tray-manager.js';
import { detectLinuxSession, linuxPlatformAdapter, revealLinuxWindow, type X11EwmhRunner } from '../plat/linux/window_linux.js';

function createLinuxMockWindow(opts?: { minimized?: boolean; visible?: boolean; destroyed?: boolean; xid?: number; y?: number }) {
  const order: string[] = [];
  let minimized = opts?.minimized ?? true;
  let visible = opts?.visible ?? false;
  let destroyed = opts?.destroyed ?? false;
  let bounds = { x: 100, y: opts?.y ?? 175, width: 1280, height: 820 };
  const listeners = new Map<string, Array<(...args: unknown[]) => void>>();
  const handleBuf = Buffer.alloc(8);
  handleBuf.writeUInt32LE(opts?.xid ?? 0x1000004, 0);

  const win: BrowserWindowLike = {
    webContents: {
      send: vi.fn(),
      setZoomFactor: vi.fn(),
      getZoomFactor: () => 1,
      getURL: () => 'http://127.0.0.1:41689/',
      loadURL: vi.fn(async () => undefined),
      capturePage: vi.fn(async () => ({ toDataURL: () => '' })),
      executeJavaScript: vi.fn(async () => undefined),
    },
    hide: vi.fn(() => {
      order.push('hide');
      if (minimized) bounds = { ...bounds, y: bounds.y - 37 }; // GNOME Mutter XWayland -37px Iconic-hide bug model
      visible = false;
    }),
    setSkipTaskbar: vi.fn((skip: boolean) => { order.push(`setSkipTaskbar:${skip}`); }),
    setVisibleOnAllWorkspaces: vi.fn((v: boolean) => { order.push(`setVisibleOnAllWorkspaces:${v}`); }),
    restore: vi.fn(() => { order.push('restore'); minimized = false; }),
    show: vi.fn(() => { order.push('show'); visible = true; }),
    moveTop: vi.fn(() => { order.push('moveTop'); }),
    focus: vi.fn(() => { order.push('focus'); }),
    minimize: vi.fn(() => { minimized = true; }),
    maximize: vi.fn(),
    unmaximize: vi.fn(),
    isMaximized: () => false,
    isMinimized: () => minimized,
    isVisible: () => visible,
    isDestroyed: () => destroyed,
    getBounds: () => ({ ...bounds }),
    getNativeWindowHandle: () => handleBuf,
    close: vi.fn(),
    destroy: vi.fn(),
    on: (ev, fn) => {
      const list = listeners.get(ev) ?? [];
      list.push(fn);
      listeners.set(ev, list);
    },
  };
  return {
    win,
    order,
    getBounds: () => ({ ...bounds }),
    setMinimized: (v: boolean) => { minimized = v; },
    setVisible: (v: boolean) => { visible = v; },
    setDestroyed: (v: boolean) => { destroyed = v; },
  };
}

describe('BF-759 (DEF-S5B-LWD-02): Linux GNOME XWayland tray restore (0 hide when Iconic, 0 -37px Y drift, EWMH fallback)', () => {
  const origEnv = { ...process.env };
  const origArgv = [...process.argv];

  afterEach(() => {
    vi.useRealTimers();
    vi.restoreAllMocks();
    process.env = { ...origEnv };
    process.argv = [...origArgv];
  });

  it('un-minimizes Iconic window directly WITHOUT calling hide() (0 -37px Y drift) and shows hidden Withdrawn window cleanly', async () => {
    const iconic = createLinuxMockWindow({ minimized: true, visible: false, y: 175 });
    restoreLinuxTrayWindow(iconic.win);
    expect(iconic.order).toEqual(['setSkipTaskbar:false', 'restore', 'show', 'moveTop', 'focus']);
    expect(iconic.win.hide).not.toHaveBeenCalled();
    expect(iconic.getBounds().y).toBe(175);

    // Hidden (Withdrawn, not minimized) path via scheduled tick
    const hidden = createLinuxMockWindow({ minimized: false, visible: false, y: 175 });
    const queued: Array<() => void> = [];
    restoreLinuxTrayWindow(hidden.win, (fn) => queued.push(fn));
    expect(hidden.order).toEqual(['setSkipTaskbar:false']);
    expect(queued).toHaveLength(1);
    queued[0]!();
    expect(hidden.order).toEqual(['setSkipTaskbar:false', 'show', 'moveTop', 'focus']);
    expect(hidden.win.hide).not.toHaveBeenCalled();
    expect(hidden.getBounds().y).toBe(175);
  });

  it('aborts safely if window is destroyed before scheduled hidden-restore fires', () => {
    const mock = createLinuxMockWindow({ minimized: false, visible: false });
    const queued: Array<() => void> = [];

    restoreLinuxTrayWindow(mock.win, (fn) => queued.push(fn));
    mock.setDestroyed(true);
    queued[0]!();

    expect(mock.order).toEqual(['setSkipTaskbar:false']);
  });

  it('routes TrayManager Linux click & menu open directly without hide() when minimized, and uses direct reveal when visible', async () => {
    const mock = createLinuxMockWindow({ minimized: true, visible: false, y: 175 });
    const trayHooks: { click: (() => void) | null } = { click: null };
    let menuTemplate: MenuItemSpec[] = [];
    const tray: TrayLike = {
      setToolTip: vi.fn(),
      setContextMenu: vi.fn(),
      on: vi.fn((ev, cb) => {
        if (ev === 'click') trayHooks.click = cb;
      }),
      destroy: vi.fn(),
    };
    const mgr = new TrayManager({
      supportsTray: true,
      platform: 'linux',
      createTray: () => tray,
      buildMenu: (tpl) => {
        menuTemplate = tpl;
        return tpl;
      },
      onQuit: vi.fn(),
    });
    mgr.attach(mock.win);

    trayHooks.click?.();
    expect(mock.order).toEqual(['setSkipTaskbar:false', 'restore', 'show', 'moveTop', 'focus']);
    expect(mock.win.hide).not.toHaveBeenCalled();
    expect(mock.getBounds().y).toBe(175);

    // Already normal + visible -> direct show+focus (no hide flicker)
    mock.order.length = 0;
    mock.setMinimized(false);
    mock.setVisible(true);
    const openItem = menuTemplate.find((m) => m.label === '打开 BotFlow 主窗口');
    openItem?.click?.();
    expect(mock.order).toEqual(['show', 'focus']);
  });

  it('revealLinuxWindow on X11/XWayland un-minimizes without hide(), invokes EWMH wmctrl/xdotool fallback, and keeps exact Y', () => {
    vi.useFakeTimers();
    process.env.XDG_SESSION_TYPE = 'x11';
    delete process.env.WAYLAND_DISPLAY;
    delete process.env.BOTFLOW_OZONE_PLATFORM;
    process.env.DISPLAY = ':0';
    process.argv = ['electron'];
    const mock = createLinuxMockWindow({ minimized: true, visible: false, xid: 0x1000004, y: 175 });
    linuxPlatformAdapter.attachWindowEvents(mock.win);

    const ewmhCalls: Array<{ cmd: string; args: readonly string[] }> = [];
    const runner: X11EwmhRunner = (cmd, args, onErr) => {
      ewmhCalls.push({ cmd, args });
      onErr?.(null);
    };

    revealLinuxWindow(mock.win, true, runner);
    expect(mock.order).toEqual(['setSkipTaskbar:false', 'restore', 'show', 'moveTop', 'focus']);
    expect(mock.win.hide).not.toHaveBeenCalled();
    expect(mock.getBounds().y).toBe(175);
    expect(ewmhCalls).toEqual([
      { cmd: 'wmctrl', args: ['-i', '-r', '0x1000004', '-b', 'remove,hidden'] },
      { cmd: 'wmctrl', args: ['-i', '-a', '0x1000004'] },
    ]);
  });

  it('honors optional BF_LINUX_OZONE_WAYLAND=1 probe flag without overriding explicit BOTFLOW_OZONE_PLATFORM or CLI args', () => {
    const nvidiaProbes = {
      readFileText: (p: string) =>
        p === '/proc/driver/nvidia/version' ? 'NVRM 595.112.07' : null,
      pathExists: () => true,
    };

    const probed = detectLinuxSession(
      {
        XDG_SESSION_TYPE: 'wayland',
        WAYLAND_DISPLAY: 'wayland-1',
        DISPLAY: ':2',
        BF_LINUX_OZONE_WAYLAND: '1',
      },
      nvidiaProbes,
    );
    expect(probed.extraSwitches).toContainEqual({ name: 'ozone-platform', value: 'wayland' });

    const explicit = detectLinuxSession(
      {
        XDG_SESSION_TYPE: 'wayland',
        WAYLAND_DISPLAY: 'wayland-1',
        DISPLAY: ':2',
        BF_LINUX_OZONE_WAYLAND: '1',
        BOTFLOW_OZONE_PLATFORM: 'x11',
      },
      nvidiaProbes,
    );
    expect(explicit.extraSwitches).toContainEqual({ name: 'ozone-platform', value: 'x11' });
  });
});

import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { EventEmitter } from 'node:events';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import type { AppLike, BrowserWindowLike, MenuItemSpec, PlatformAdapter, TrayLike } from '../common/index.js';
import { bootstrapShell } from '../common/main.js';
import { TrayManager } from '../common/tray-manager.js';
import { isLinuxX11Backend, linuxPlatformAdapter, revealLinuxWindow } from '../plat/linux/window_linux.js';

function makeFakeLinuxWindow(opts?: { minimized?: boolean; visible?: boolean; destroyed?: boolean; emitHideOnHide?: boolean }) {
  const listeners = new Map<string, Array<(...args: unknown[]) => void>>();
  let minimized = opts?.minimized ?? true;
  let visible = opts?.visible ?? true;
  let destroyed = opts?.destroyed ?? false;
  const order: string[] = [];
  const emit = (event: string, ...args: unknown[]) => {
    for (const fn of listeners.get(event) ?? []) fn(...args);
  };
  const origRestore = vi.fn(() => {
    order.push('origRestore');
  });
  const hide = vi.fn(() => {
    order.push('hide');
    if (opts?.emitHideOnHide) emit('hide');
  });
  const show = vi.fn(() => { order.push('show'); });
  const focus = vi.fn(() => { order.push('focus'); });
  const win: BrowserWindowLike = {
    webContents: {
      send: vi.fn(),
      setWindowOpenHandler: vi.fn(),
      setZoomFactor: vi.fn(),
      getZoomFactor: vi.fn(() => 1),
      getURL: vi.fn(() => 'http://127.0.0.1:41689/'),
      loadURL: vi.fn(async () => undefined),
      capturePage: vi.fn(async () => ({ toDataURL: () => '' })),
      executeJavaScript: vi.fn(async () => undefined),
    },
    loadURL: vi.fn(),
    show,
    hide,
    focus,
    minimize: vi.fn(() => { minimized = true; }),
    maximize: vi.fn(),
    unmaximize: vi.fn(),
    restore: origRestore,
    close: vi.fn(),
    destroy: vi.fn(),
    isMaximized: vi.fn(() => false),
    isMinimized: vi.fn(() => minimized),
    isVisible: vi.fn(() => visible),
    isDestroyed: vi.fn(() => destroyed),
    setBackgroundColor: vi.fn(),
    on(event: string, listener: (...args: unknown[]) => void) {
      const list = listeners.get(event) ?? [];
      list.push(listener);
      listeners.set(event, list);
    },
  };
  return {
    win,
    origRestore,
    hide,
    show,
    focus,
    order,
    setMinimized: (v: boolean) => { minimized = v; },
    setVisible: (v: boolean) => { visible = v; },
    setDestroyed: (v: boolean) => { destroyed = v; },
    emit,
  };
}

describe('BF-719: Linux X11 / XWayland IconicState async-settled restore, tray menu routing & timer teardown', () => {
  const origEnv = { ...process.env };
  const origArgv = [...process.argv];

  beforeEach(() => {
    vi.useFakeTimers();
  });

  afterEach(() => {
    vi.useRealTimers();
    process.env = { ...origEnv };
    process.argv = [...origArgv];
  });

  it('isLinuxX11Backend detects pure X11, Wayland+--ozone-platform=x11, and NVIDIA+Wayland+DISPLAY XWayland while skipping pure Wayland', () => {
    const noNvidia = { readFileText: () => null, pathExists: () => false };
    const withNvidia = { readFileText: (p: string) => (p === '/proc/driver/nvidia/version' ? 'NVRM 595.112.07' : null), pathExists: () => false };

    expect(isLinuxX11Backend({ XDG_SESSION_TYPE: 'x11', DISPLAY: ':0' }, noNvidia, ['electron'])).toBe(true);
    expect(isLinuxX11Backend({ XDG_SESSION_TYPE: 'x11', DISPLAY: ':0' }, noNvidia, ['electron', '--ozone-platform=wayland'])).toBe(false);
    expect(isLinuxX11Backend({ XDG_SESSION_TYPE: 'x11', DISPLAY: ':0', BOTFLOW_OZONE_PLATFORM: 'wayland' }, noNvidia, ['electron'])).toBe(false);

    expect(isLinuxX11Backend({ XDG_SESSION_TYPE: 'wayland', WAYLAND_DISPLAY: 'wayland-1', DISPLAY: ':2' }, noNvidia, ['electron', '--ozone-platform=x11'])).toBe(true);
    expect(isLinuxX11Backend({ XDG_SESSION_TYPE: 'wayland', WAYLAND_DISPLAY: 'wayland-1', DISPLAY: ':2' }, noNvidia, ['electron', '--ozone-platform', 'x11'])).toBe(true);
    expect(isLinuxX11Backend({ XDG_SESSION_TYPE: 'wayland', WAYLAND_DISPLAY: 'wayland-1', DISPLAY: ':2' }, withNvidia, ['electron'])).toBe(true);
    expect(isLinuxX11Backend({ XDG_SESSION_TYPE: 'wayland', WAYLAND_DISPLAY: 'wayland-1' }, withNvidia, ['electron'])).toBe(false);
    expect(isLinuxX11Backend({ XDG_SESSION_TYPE: 'wayland', WAYLAND_DISPLAY: 'wayland-0' }, noNvidia, ['electron'])).toBe(false);
  });

  it('performs two-phase async-settled hide->45ms->show+focus (no 0ms origRestore race), ignores async hide/minimize echoes, retries once at 220ms, and stops', () => {
    process.env.XDG_SESSION_TYPE = 'x11';
    delete process.env.WAYLAND_DISPLAY;
    delete process.env.BOTFLOW_OZONE_PLATFORM;
    process.env.DISPLAY = ':0';
    process.argv = ['electron'];

    const fake = makeFakeLinuxWindow({ minimized: true, emitHideOnHide: true });
    linuxPlatformAdapter.attachWindowEvents(fake.win);

    // Phase 1 (t=0): ONLY win.hide() fires (no conflicting origRestore, no 0ms show/focus)
    fake.win.restore();
    expect(fake.order).toEqual(['hide']);
    expect(fake.origRestore).not.toHaveBeenCalled();

    // Delayed async XWayland hide & minimize echoes during settle do NOT cancel Phase 2
    vi.advanceTimersByTime(15);
    fake.emit('hide');
    fake.emit('minimize');
    expect(fake.order).toEqual(['hide']);

    // Phase 2 (t=45ms): withdrawal settled -> origRestore clears _NET_WM_STATE_HIDDEN before show, defensive post-show origRestore if still minimized, then focus
    vi.advanceTimersByTime(30);
    expect(fake.order).toEqual(['hide', 'origRestore', 'show', 'origRestore', 'focus']);

    // Delayed async hide/minimize echo during verify window does NOT self-cancel the 220ms safety retry
    vi.advanceTimersByTime(60);
    fake.emit('hide');
    fake.emit('minimize');

    // Phase 3 (t=45+220ms): still minimized -> exactly 1 bounded retry (hide -> 45ms -> origRestore+show+origRestore+focus)
    vi.advanceTimersByTime(160);
    expect(fake.order).toEqual(['hide', 'origRestore', 'show', 'origRestore', 'focus', 'hide']);
    vi.advanceTimersByTime(45);
    expect(fake.order).toEqual(['hide', 'origRestore', 'show', 'origRestore', 'focus', 'hide', 'origRestore', 'show', 'origRestore', 'focus']);

    // No further timers or retries after bounded 2nd attempt
    vi.advanceTimersByTime(1000);
    expect(fake.hide).toHaveBeenCalledTimes(2);
    expect(fake.show).toHaveBeenCalledTimes(2);
    expect(fake.focus).toHaveBeenCalledTimes(2);
  });

  it('BF-719 Chromium X11 _NET_WM_STATE_HIDDEN fix: clears window_properties_ via native origRestore before MapWindow so minimized window restores on FIRST tray click (and supports post-map fallback & double-attach)', () => {
    process.env.XDG_SESSION_TYPE = 'wayland';
    process.env.WAYLAND_DISPLAY = 'wayland-1';
    process.env.DISPLAY = ':2';
    delete process.env.BOTFLOW_OZONE_PLATFORM;
    process.argv = ['electron', '--ozone-platform=x11'];

    // 1) Faithful Chromium X11Window model: Hide() sets mapped=false WITHOUT clearing _NET_WM_STATE_HIDDEN;
    //    native Restore() erases _NET_WM_STATE_HIDDEN from window_properties_ when unmapped;
    //    Map()/show() re-applies window_properties_ so it stays Iconic if _NET_WM_STATE_HIDDEN wasn't cleared!
    let mapped = true;
    let hasNetWmStateHidden = true;
    const fake = makeFakeLinuxWindow({ minimized: true, visible: true, emitHideOnHide: true });
    fake.win.isMinimized = vi.fn(() => hasNetWmStateHidden);
    fake.win.hide = vi.fn(() => {
      fake.order.push('hide');
      mapped = false;
      fake.emit('hide');
    });
    fake.win.restore = vi.fn(() => {
      fake.order.push('origRestore');
      hasNetWmStateHidden = false;
    });
    fake.win.show = vi.fn(() => {
      fake.order.push('show');
      mapped = true;
      // If _NET_WM_STATE_HIDDEN was NOT cleared before MapWindow, WM re-maps window as Iconic!
      if (hasNetWmStateHidden) fake.setVisible(true);
    });

    // Double attachWindowEvents MUST keep the real native restore and never recurse
    linuxPlatformAdapter.attachWindowEvents(fake.win);
    linuxPlatformAdapter.attachWindowEvents(fake.win);

    revealLinuxWindow(fake.win, true);
    expect(fake.order).toEqual(['hide']);
    expect(mapped).toBe(false);
    expect(hasNetWmStateHidden).toBe(true);

    vi.advanceTimersByTime(45);
    expect(fake.order).toEqual(['hide', 'origRestore', 'show', 'focus']);
    expect(mapped).toBe(true);
    expect(hasNetWmStateHidden).toBe(false);
    expect(fake.win.isMinimized()).toBe(false);

    // No safety retry needed because window is already NormalState after attempt 1
    vi.advanceTimersByTime(1000);
    expect(fake.order).toEqual(['hide', 'origRestore', 'show', 'focus']);

    // 2) Defensive post-map fallback: WM ignores pre-map Restore() until mapped=true -> post-show origRestore clears it
    let mapped2 = true;
    let hidden2 = true;
    const fake2 = makeFakeLinuxWindow({ minimized: true, visible: true, emitHideOnHide: true });
    fake2.win.isMinimized = vi.fn(() => hidden2);
    fake2.win.hide = vi.fn(() => { fake2.order.push('hide'); mapped2 = false; });
    fake2.win.restore = vi.fn(() => {
      fake2.order.push('origRestore');
      if (mapped2) hidden2 = false;
    });
    fake2.win.show = vi.fn(() => { fake2.order.push('show'); mapped2 = true; });
    linuxPlatformAdapter.attachWindowEvents(fake2.win);

    revealLinuxWindow(fake2.win, true);
    vi.advanceTimersByTime(45);
    expect(fake2.order).toEqual(['hide', 'origRestore', 'show', 'origRestore', 'focus']);
    expect(hidden2).toBe(false);
    vi.advanceTimersByTime(1000);
    expect(fake2.order).toEqual(['hide', 'origRestore', 'show', 'origRestore', 'focus']);

    // 3) Explicit close-to-tray (!isMinimized && !isVisible): ZERO origRestore calls, 100% identical hide->45ms->show+focus
    const closedTray = makeFakeLinuxWindow({ minimized: false, visible: false, emitHideOnHide: true });
    linuxPlatformAdapter.attachWindowEvents(closedTray.win);
    revealLinuxWindow(closedTray.win, true);
    vi.advanceTimersByTime(45);
    expect(closedTray.order).toEqual(['hide', 'show', 'focus']);
    expect(closedTray.origRestore).not.toHaveBeenCalled();
  });

  it('QA R1224-223258 / R1224-225106 P1: cancels verify-retry immediately on close-to-tray (with sync focus OR missing focus) and post-reveal explicit re-minimize/hide -> 0 unintended reopen at ~314ms', () => {
    process.env.XDG_SESSION_TYPE = 'x11';
    delete process.env.WAYLAND_DISPLAY;
    delete process.env.BOTFLOW_OZONE_PLATFORM;
    process.env.DISPLAY = ':0';
    process.argv = ['electron'];

    // 1) Close-to-tray at ~96ms (t=45ms show + 51ms) with BOTH missing focus AND sync focus -> 0 unintended reopen at ~314ms
    for (const withSyncFocus of [false, true]) {
      const fake = makeFakeLinuxWindow({ minimized: true, emitHideOnHide: true });
      linuxPlatformAdapter.attachWindowEvents(fake.win);
      const tray: TrayLike = { setToolTip: vi.fn(), setContextMenu: vi.fn(), on: vi.fn(), destroy: vi.fn() };
      const mgr = new TrayManager({
        supportsTray: true,
        initialMinimizeToTray: true,
        createTray: () => tray,
        buildMenu: (t) => t,
        onQuit: vi.fn(),
        onTrayClick: (w) => linuxPlatformAdapter.onTrayClick?.(w),
      });
      mgr.attach(fake.win);

      fake.win.restore();
      vi.advanceTimersByTime(45);
      expect(fake.order).toEqual(['hide', 'origRestore', 'show', 'origRestore', 'focus']);

      if (withSyncFocus) {
        fake.setMinimized(false);
        fake.setVisible(true);
        fake.emit('focus');
      }

      // User clicks Close-to-tray at ~96ms
      vi.advanceTimersByTime(51);
      const preventDefault = vi.fn();
      fake.setVisible(false);
      fake.emit('close', { preventDefault });
      expect(preventDefault).toHaveBeenCalledTimes(1);
      expect(fake.order).toEqual(['hide', 'origRestore', 'show', 'origRestore', 'focus', 'hide']);

      // Advance well past 265ms/314ms/1000ms -> window MUST stay hidden, ZERO unintended reopen
      vi.advanceTimersByTime(1000);
      expect(fake.show).toHaveBeenCalledTimes(1);
      expect(fake.focus).toHaveBeenCalledTimes(1);
      expect(fake.order).toEqual(['hide', 'origRestore', 'show', 'origRestore', 'focus', 'hide']);
    }

    // 2) Close during Phase-1 settle (t=20ms) also cancels Phase 2 immediately
    const closeInSettle = makeFakeLinuxWindow({ minimized: true, emitHideOnHide: true });
    linuxPlatformAdapter.attachWindowEvents(closeInSettle.win);
    closeInSettle.win.restore();
    vi.advanceTimersByTime(20);
    closeInSettle.emit('close', { preventDefault: vi.fn() });
    vi.advanceTimersByTime(1000);
    expect(closeInSettle.show).not.toHaveBeenCalled();

    // 3a) Post-reveal ('show' event once WM unminimized, no focus) explicit re-minimize at ~96ms cancels verify-retry -> 0 unintended reopen at ~314ms
    const reminShowFake = makeFakeLinuxWindow({ minimized: true, emitHideOnHide: true });
    linuxPlatformAdapter.attachWindowEvents(reminShowFake.win);
    reminShowFake.win.restore();
    vi.advanceTimersByTime(45);
    expect(reminShowFake.order).toEqual(['hide', 'origRestore', 'show', 'origRestore', 'focus']);
    reminShowFake.setMinimized(false);
    reminShowFake.setVisible(true);
    reminShowFake.emit('show');
    vi.advanceTimersByTime(51);
    reminShowFake.setMinimized(true);
    reminShowFake.emit('minimize');
    vi.advanceTimersByTime(1000);
    expect(reminShowFake.show).toHaveBeenCalledTimes(1);
    expect(reminShowFake.focus).toHaveBeenCalledTimes(1);
    expect(reminShowFake.order).toEqual(['hide', 'origRestore', 'show', 'origRestore', 'focus']);

    // 3b) Post-reveal (!isMinimized && isVisible post-show, no 'show'/'focus' event) explicit re-minimize at ~96ms -> 0 unintended reopen
    const reminStateFake = makeFakeLinuxWindow({ minimized: true, emitHideOnHide: true });
    const origShow = reminStateFake.win.show;
    reminStateFake.win.show = vi.fn(() => {
      reminStateFake.setMinimized(false);
      reminStateFake.setVisible(true);
      origShow();
    });
    linuxPlatformAdapter.attachWindowEvents(reminStateFake.win);
    reminStateFake.win.restore();
    vi.advanceTimersByTime(45);
    expect(reminStateFake.order).toEqual(['hide', 'origRestore', 'show', 'focus']);
    vi.advanceTimersByTime(51);
    reminStateFake.setMinimized(true);
    reminStateFake.emit('minimize');
    vi.advanceTimersByTime(1000);
    expect(reminStateFake.win.show).toHaveBeenCalledTimes(1);
    expect(reminStateFake.focus).toHaveBeenCalledTimes(1);
    expect(reminStateFake.order).toEqual(['hide', 'origRestore', 'show', 'focus']);

    // 4) Post-reveal explicit programmatic hide at ~96ms (missing focus, no close event) cancels verify-retry -> 0 unintended reopen
    const hideFake = makeFakeLinuxWindow({ minimized: true, emitHideOnHide: true });
    linuxPlatformAdapter.attachWindowEvents(hideFake.win);
    hideFake.win.restore();
    vi.advanceTimersByTime(45);
    hideFake.setMinimized(false);
    hideFake.setVisible(true);
    hideFake.emit('show');
    vi.advanceTimersByTime(51);
    hideFake.setVisible(false);
    hideFake.win.hide();
    vi.advanceTimersByTime(1000);
    expect(hideFake.show).toHaveBeenCalledTimes(1);
    expect(hideFake.focus).toHaveBeenCalledTimes(1);

    // 5) Optimistic 'show' while STILL Iconic/minimized does NOT falsely mark revealed -> delayed echo still allows 220ms safety retry
    const optShowFake = makeFakeLinuxWindow({ minimized: true, emitHideOnHide: true });
    linuxPlatformAdapter.attachWindowEvents(optShowFake.win);
    optShowFake.win.restore();
    vi.advanceTimersByTime(45);
    optShowFake.emit('show');
    vi.advanceTimersByTime(60);
    optShowFake.emit('hide');
    optShowFake.emit('minimize');
    vi.advanceTimersByTime(160);
    expect(optShowFake.order).toEqual(['hide', 'origRestore', 'show', 'origRestore', 'focus', 'hide']);
    vi.advanceTimersByTime(45);
    expect(optShowFake.order).toEqual(['hide', 'origRestore', 'show', 'origRestore', 'focus', 'hide', 'origRestore', 'show', 'origRestore', 'focus']);
  });

  it('cancels pending verify timer on verified unminimized restore/focus, cancels mid-settle on closed/destroyed, and ignores stale minimized restore/focus', () => {
    process.env.XDG_SESSION_TYPE = 'x11';
    delete process.env.WAYLAND_DISPLAY;
    delete process.env.BOTFLOW_OZONE_PLATFORM;
    process.env.DISPLAY = ':0';
    process.argv = ['electron'];

    // 1) After settle, restore or focus with !isMinimized() cancels 220ms retry immediately
    for (const ev of ['restore', 'focus'] as const) {
      const fake = makeFakeLinuxWindow({ minimized: true });
      linuxPlatformAdapter.attachWindowEvents(fake.win);
      fake.win.restore();
      vi.advanceTimersByTime(45);
      expect(fake.show).toHaveBeenCalledTimes(1);

      // Optimistic event while STILL minimized must NOT cancel retry
      fake.emit(ev);
      fake.setMinimized(false);
      // Verified event once unminimized cancels retry
      fake.emit(ev);
      fake.setMinimized(true); // would retry if timer were still alive
      vi.advanceTimersByTime(400);
      expect(fake.hide).toHaveBeenCalledTimes(1);
      expect(fake.show).toHaveBeenCalledTimes(1);
    }

    // 2) 'closed' mid-settle cancels Phase 2 so show/focus never run
    const closedFake = makeFakeLinuxWindow({ minimized: true });
    linuxPlatformAdapter.attachWindowEvents(closedFake.win);
    closedFake.win.restore();
    expect(closedFake.hide).toHaveBeenCalledTimes(1);
    closedFake.emit('closed');
    vi.advanceTimersByTime(400);
    expect(closedFake.show).not.toHaveBeenCalled();
    expect(closedFake.focus).not.toHaveBeenCalled();

    // 3) Destroyed window before settle -> never calls show/focus
    const destroyedFake = makeFakeLinuxWindow({ minimized: true });
    linuxPlatformAdapter.attachWindowEvents(destroyedFake.win);
    destroyedFake.win.restore();
    destroyedFake.setDestroyed(true);
    vi.advanceTimersByTime(400);
    expect(destroyedFake.show).not.toHaveBeenCalled();
  });

  it('routes tray menu Open Main Window via onTrayClick on XWayland x3 cycles, deduplicates role status menu rebuilds, and guards destroyed windows', () => {
    process.env.XDG_SESSION_TYPE = 'wayland';
    process.env.WAYLAND_DISPLAY = 'wayland-1';
    process.env.DISPLAY = ':2';
    delete process.env.BOTFLOW_OZONE_PLATFORM;
    process.argv = ['electron', '--ozone-platform=x11'];

    const fake = makeFakeLinuxWindow({ minimized: true, emitHideOnHide: true });
    linuxPlatformAdapter.attachWindowEvents(fake.win);
    expect(fake.win.restore).not.toBe(fake.origRestore);

    let lastMenu: MenuItemSpec[] = [];
    const onTrayClick = vi.fn((w: BrowserWindowLike) => linuxPlatformAdapter.onTrayClick?.(w));
    const tray: TrayLike = {
      setToolTip: vi.fn(),
      setContextMenu: vi.fn(),
      on: vi.fn(),
      destroy: vi.fn(),
    };
    const mgr = new TrayManager({
      supportsTray: true,
      createTray: () => tray,
      buildMenu: (template) => { lastMenu = template; return template; },
      onQuit: vi.fn(),
      onTrayClick,
    });
    mgr.attach(fake.win);
    expect(tray.setContextMenu).toHaveBeenCalledTimes(1);

    // Same role status does NOT redundantly rebuild dbusmenu context menu
    mgr.setRoleStatus('本机服务 · 启动中', fake.win);
    expect(tray.setContextMenu).toHaveBeenCalledTimes(1);
    mgr.setRoleStatus('本机服务 · 运行中', fake.win);
    expect(tray.setContextMenu).toHaveBeenCalledTimes(2);

    const openItem = lastMenu.find((m) => m.label === '打开 BotFlow 主窗口');
    expect(openItem?.click).toBeTypeOf('function');

    // 3 consecutive IconicState minimize -> tray menu restore cycles
    for (let cycle = 1; cycle <= 3; cycle += 1) {
      fake.setMinimized(true);
      fake.order.length = 0;
      openItem?.click?.();
      expect(onTrayClick).toHaveBeenCalledTimes(cycle);
      expect(fake.order).toEqual(['hide']);

      vi.advanceTimersByTime(45);
      expect(fake.order).toEqual(['hide', 'origRestore', 'show', 'origRestore', 'focus']);

      if (cycle === 1) {
        // Simulate Mutter staying Iconic on attempt 1 -> 220ms retry + 45ms settle succeeds
        vi.advanceTimersByTime(220);
        expect(fake.order).toEqual(['hide', 'origRestore', 'show', 'origRestore', 'focus', 'hide']);
        vi.advanceTimersByTime(45);
        expect(fake.order).toEqual(['hide', 'origRestore', 'show', 'origRestore', 'focus', 'hide', 'origRestore', 'show', 'origRestore', 'focus']);
      } else {
        // Window transitioned to NormalState -> 220ms verify does nothing extra
        fake.setMinimized(false);
        vi.advanceTimersByTime(300);
        expect(fake.order).toEqual(['hide', 'origRestore', 'show', 'origRestore', 'focus']);
      }
    }

    // Already visible/normal -> 0 hide() flicker, plain show()+focus(), 0 timers
    fake.setMinimized(false);
    fake.setVisible(true);
    fake.order.length = 0;
    openItem?.click?.();
    expect(fake.order).toEqual(['show', 'focus']);
    vi.advanceTimersByTime(300);
    expect(fake.order).toEqual(['show', 'focus']);

    // Stale isMinimized()==false while hidden-DOM / hidden-window (isVisible()==false) -> still runs settled remap on FIRST click
    fake.setMinimized(false);
    fake.setVisible(false);
    fake.order.length = 0;
    openItem?.click?.();
    expect(fake.order).toEqual(['hide']);
    vi.advanceTimersByTime(45);
    expect(fake.order).toEqual(['hide', 'show', 'focus']);
    // If still hidden at 220ms, bounded 1-shot retry fires; once visible, stops cleanly
    vi.advanceTimersByTime(220);
    expect(fake.order).toEqual(['hide', 'show', 'focus', 'hide']);
    fake.setVisible(true);
    vi.advanceTimersByTime(45);
    expect(fake.order).toEqual(['hide', 'show', 'focus', 'hide', 'show', 'focus']);
    vi.advanceTimersByTime(500);
    expect(fake.order).toEqual(['hide', 'show', 'focus', 'hide', 'show', 'focus']);

    // Destroyed window -> tray click safely ignored
    fake.setDestroyed(true);
    const prevCalls = onTrayClick.mock.calls.length;
    openItem?.click?.();
    expect(onTrayClick).toHaveBeenCalledTimes(prevCalls);
  });

  it('deduplicates rapid revealLinuxWindow calls during settle, routes main.ts revealMain through adapter.onTrayClick, & skips wrapping on pure Wayland', async () => {
    process.env.XDG_SESSION_TYPE = 'x11';
    delete process.env.WAYLAND_DISPLAY;
    delete process.env.BOTFLOW_OZONE_PLATFORM;
    process.env.DISPLAY = ':0';
    process.argv = ['electron'];

    // Rapid double call within 45ms settle deduplicates to 1 hide + 1 show/focus
    const x11Fake = makeFakeLinuxWindow({ minimized: true });
    linuxPlatformAdapter.attachWindowEvents(x11Fake.win);
    revealLinuxWindow(x11Fake.win, true);
    revealLinuxWindow(x11Fake.win, true);
    expect(x11Fake.hide).toHaveBeenCalledTimes(1);
    vi.advanceTimersByTime(45);
    expect(x11Fake.show).toHaveBeenCalledTimes(1);
    x11Fake.setMinimized(false);
    vi.advanceTimersByTime(300);
    expect(x11Fake.show).toHaveBeenCalledTimes(1);

    // Pure Wayland (no DISPLAY, no --ozone-platform=x11): does NOT wrap win.restore and does NOT hide/nudge
    process.env.XDG_SESSION_TYPE = 'wayland';
    process.env.WAYLAND_DISPLAY = 'wayland-0';
    delete process.env.DISPLAY;
    process.argv = ['electron'];
    const wlFake = makeFakeLinuxWindow({ minimized: true });
    linuxPlatformAdapter.attachWindowEvents(wlFake.win);
    expect(wlFake.win.restore).toBe(wlFake.origRestore);
    revealLinuxWindow(wlFake.win, false);
    expect(wlFake.hide).toHaveBeenCalledTimes(0);
    const wlShowAfterReveal = wlFake.show.mock.calls.length;
    vi.advanceTimersByTime(300);
    expect(wlFake.show).toHaveBeenCalledTimes(wlShowAfterReveal);

    // main.ts revealMain routes app 'activate' through adapter.onTrayClick instead of bypassing it
    const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'bf719-main-'));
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
      const winFake = makeFakeLinuxWindow({ minimized: true });
      const onTrayClick = vi.fn();
      const adapter: PlatformAdapter = {
        ...linuxPlatformAdapter,
        supportsTray: () => false,
        prelaunchCheck: () => ({ ok: true, warnings: [], errors: [] }),
        resolveCoreBinaryPath: () => path.join(tmpDir, 'botflow-core'),
        onTrayClick,
      };
      const shell = bootstrapShell({
        app,
        ipcMain: { handle: vi.fn() },
        createWindow: () => winFake.win,
        createView: vi.fn() as never,
        createTray: () => null,
        buildMenu: () => null,
        showErrorBox: vi.fn(),
        openFileDialog: async () => [],
        openDirDialog: async () => null,
        openExternalPath: async () => {},
        resourcesDir: tmpDir,
        preloadPath: path.join(tmpDir, 'preload.cjs'),
        uiEntryUrl: 'file:///ui/index.html',
        argv: ['--isolated', '--data-dir', path.join(tmpDir, 'data')],
        adapter,
        skipManifestCheck: true,
        disableBrowserBridge: true,
        spawnCoreFn: () => {
          const ee = new EventEmitter();
          return Object.assign(ee, {
            pid: 99992,
            stdin: { write: vi.fn(), end: vi.fn() },
            stdout: new EventEmitter(),
            stderr: new EventEmitter(),
            kill: vi.fn(() => { ee.emit('exit', 0, null); return true; }),
          }) as never;
        },
      });
      expect(shell).not.toBeNull();
      for (const fn of appListeners.get('activate') ?? []) fn();
      expect(onTrayClick).toHaveBeenCalledTimes(1);
      expect(onTrayClick).toHaveBeenCalledWith(winFake.win);
      await shell!.shutdown();
    } finally {
      fs.rmSync(tmpDir, { recursive: true, force: true });
    }
  });
});

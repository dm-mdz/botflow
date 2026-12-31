import { execFile } from 'node:child_process';
import fs from 'node:fs'; import path from 'node:path';
import { attachStandardWindowEvents, createBaseWindowOptions, revealWindow, type BoundsRect, type BrowserWindowLike, type BrowserWindowOptions, type PlatformAdapter, type PlatformCheckResult, type ThemeMode } from '../../common/index.js';
import { detectLinuxTraySupport, resolveLinuxTrayIconPath } from './tray_linux.js';
type BoundsWindow = BrowserWindowLike & { setBounds?: (b: BoundsRect, animate?: boolean) => void; setPosition?: (x: number, y: number, animate?: boolean) => void };
export interface LinuxEnvProbes { readonly readFileText?: (filePath: string) => string | null; readonly pathExists?: (filePath: string) => boolean; }
export interface LinuxSessionInfo { readonly sessionType: 'wayland' | 'x11' | 'unknown'; readonly needsNoSandbox: boolean; readonly pipewireAvailable: boolean; readonly extraSwitches: Array<{ name: string; value?: string }>; readonly warnings: string[]; }
export type X11EwmhRunner = (cmd: string, args: readonly string[], onErr?: (err: NodeJS.ErrnoException | null) => void) => void;
const defaultReadText = (p: string): string | null => { try { return fs.readFileSync(p, 'utf8').trim(); } catch { return null; } };
const defaultEwmhRunner: X11EwmhRunner = (cmd, args, onErr) => { try { execFile(cmd, [...args], { timeout: 800, windowsHide: true }, (err) => onErr?.(err as NodeJS.ErrnoException | null)); } catch { /* ignore */ } };
const x11Timers = new WeakMap<BrowserWindowLike, [ReturnType<typeof setTimeout>, boolean]>(), x11OrigRestore = new WeakMap<BrowserWindowLike, () => void>();
const x11SavedBounds = new WeakMap<BrowserWindowLike, BoundsRect>(), x11BoundsTimers = new WeakMap<BrowserWindowLike, ReturnType<typeof setTimeout>>();
const clearX11 = (win: BrowserWindowLike): void => { const st = x11Timers.get(win); if (st) { clearTimeout(st[0]); x11Timers.delete(win); } };
const clearX11Bounds = (win: BrowserWindowLike): void => { const t = x11BoundsTimers.get(win); if (t) { clearTimeout(t); x11BoundsTimers.delete(win); } };
const saveBounds = (win: BrowserWindowLike, reqVis = true): void => { if (win.isDestroyed?.() || win.isMaximized() || (reqVis && (win.isMinimized() || win.isVisible?.() === false))) return; const b = win.getBounds?.(); if (b && b.width > 0 && b.height > 0) x11SavedBounds.set(win, { x: b.x, y: b.y, width: b.width, height: b.height }); };
const restoreBounds = (win: BrowserWindowLike): void => { if (win.isDestroyed?.() || win.isMinimized() || win.isMaximized() || win.isVisible?.() === false) return; const s = x11SavedBounds.get(win), c = win.getBounds?.(), bw = win as BoundsWindow; if (s && c && (c.x !== s.x || c.y !== s.y || c.width !== s.width || c.height !== s.height)) typeof bw.setBounds === 'function' ? bw.setBounds({ ...s }) : bw.setPosition?.(s.x, s.y); };
const scheduleRestoreBounds = (win: BrowserWindowLike): void => { clearX11Bounds(win); if (x11SavedBounds.has(win)) { const bt = setTimeout(() => { x11BoundsTimers.delete(win); restoreBounds(win); }, 40); bt.unref?.(); x11BoundsTimers.set(win, bt); } };
export const readLinuxX11WindowId = (win: BrowserWindowLike): number | null => { try { const b = win.getNativeWindowHandle?.(); const id = b && b.length >= 4 ? b.readUInt32LE(0) : 0; return id > 0 ? id : null; } catch { return null; } };
const activateX11Ewmh = (win: BrowserWindowLike, run: X11EwmhRunner = defaultEwmhRunner): void => { const xid = readLinuxX11WindowId(win); if (xid === null) return; const hex = `0x${xid.toString(16)}`, dec = String(xid); run('wmctrl', ['-i', '-r', hex, '-b', 'remove,hidden'], (err) => run(err ? 'xdotool' : 'wmctrl', err ? ['windowmap', dec, 'windowactivate', dec] : ['-i', '-a', hex])); };
const unminimizeX11 = (win: BrowserWindowLike, run: X11EwmhRunner = defaultEwmhRunner): void => {
  if (win.isDestroyed?.()) return;
  const orig = x11OrigRestore.get(win) ?? win.restore.bind(win);
  win.setSkipTaskbar?.(false); orig(); win.show(); win.moveTop?.(); win.focus(); activateX11Ewmh(win, run); clearX11(win);
  const t = setTimeout(() => { x11Timers.delete(win); if (win.isDestroyed?.() || (!win.isMinimized() && win.isVisible?.() !== false)) return; win.hide(); orig(); win.show(); restoreBounds(win); win.moveTop?.(); win.focus(); scheduleRestoreBounds(win); }, 160);
  t.unref?.(); x11Timers.set(win, [t, !win.isMinimized() && win.isVisible?.() !== false]);
};
export function isLinuxX11Backend(env: NodeJS.ProcessEnv = process.env, probes?: LinuxEnvProbes, argv: readonly string[] = process.argv): boolean {
  const cli = argv.reduce((acc, a, i) => (a.startsWith('--ozone-platform=') ? a.slice(17) : a === '--ozone-platform' ? (argv[i + 1] ?? '') : acc), '').trim().toLowerCase();
  if (cli === 'x11' || cli === 'wayland') return cli === 'x11';
  const info = detectLinuxSession(env, probes, argv);
  return info.extraSwitches.some((s) => s.name === 'ozone-platform' && s.value === 'x11') || (info.sessionType === 'x11' && !info.extraSwitches.some((s) => s.name === 'ozone-platform' && s.value === 'wayland'));
}
export const revealLinuxWindow = (win: BrowserWindowLike, isX11 = isLinuxX11Backend(), run: X11EwmhRunner = defaultEwmhRunner): void => {
  if (win.isDestroyed?.()) return;
  if (!isX11 || (!win.isMinimized() && win.isVisible?.() !== false)) { revealWindow(win); return; }
  if (win.isMinimized()) { unminimizeX11(win, run); return; }
  win.setSkipTaskbar?.(false); win.show(); restoreBounds(win); win.moveTop?.(); win.focus(); scheduleRestoreBounds(win);
};
export const resolveLinuxCoreBinaryPath = (resourcesDir: string, env: NodeJS.ProcessEnv = process.env): string => env.APPDIR ? path.join(env.APPDIR, 'resources', 'bin', 'botflow-core') : path.join(resourcesDir, 'bin', 'botflow-core');
export function detectLinuxSession(env: NodeJS.ProcessEnv = process.env, probes?: LinuxEnvProbes, argv: readonly string[] = []): LinuxSessionInfo {
  const readText = probes?.readFileText ?? defaultReadText, exists = probes?.pathExists ?? fs.existsSync, raw = (env.XDG_SESSION_TYPE ?? '').toLowerCase(), runtimeDir = env.PIPEWIRE_RUNTIME_DIR ?? env.XDG_RUNTIME_DIR ?? '';
  const sessionType: 'wayland' | 'x11' | 'unknown' = raw === 'wayland' || Boolean(env.WAYLAND_DISPLAY) ? 'wayland' : raw === 'x11' || Boolean(env.DISPLAY) ? 'x11' : 'unknown';
  const needsNoSandbox = readText('/proc/sys/kernel/unprivileged_userns_clone') === '0' || readText('/proc/sys/user/max_user_namespaces') === '0' || readText('/proc/sys/kernel/apparmor_restrict_unprivileged_userns') === '1';
  const pipewireAvailable = Boolean(runtimeDir && exists(path.join(runtimeDir, 'pipewire-0')));
  const extraSwitches: Array<{ name: string; value?: string }> = [], warnings: string[] = [], ozone = (env.BOTFLOW_OZONE_PLATFORM || (env.BF_LINUX_OZONE_WAYLAND === '1' ? 'wayland' : '')).trim().toLowerCase();
  if (needsNoSandbox) { extraSwitches.push({ name: 'no-sandbox' }); warnings.push('Unprivileged userns disabled; enabled --no-sandbox.'); }
  if (!argv.some((a) => /^--ozone-platform(?:-hint)?(?:=|$)/.test(a))) {
    const nvWayland = !ozone && sessionType === 'wayland' && Boolean(readText('/proc/driver/nvidia/version'));
    if (ozone === 'x11' || ozone === 'wayland' || (nvWayland && Boolean(env.DISPLAY))) extraSwitches.push({ name: 'ozone-platform', value: ozone || 'x11' });
    else if (ozone === 'auto' || sessionType === 'wayland') extraSwitches.push({ name: 'ozone-platform-hint', value: 'auto' });
    if (nvWayland && !env.DISPLAY) extraSwitches.push({ name: 'disable-gpu-compositing' });
  }
  if (sessionType === 'wayland') { extraSwitches.push({ name: 'enable-features', value: 'WebRTCPipeWireCapturer' }); if (!pipewireAvailable) warnings.push('Wayland without PipeWire socket; remote screen capture unavailable.'); }
  return { sessionType, needsNoSandbox, pipewireAvailable, extraSwitches, warnings };
}
export const buildLinuxWindowOptions = (theme: ThemeMode, preloadPath: string): BrowserWindowOptions => createBaseWindowOptions(theme, preloadPath, { title: 'BotFlow', autoHideMenuBar: true });
export const linuxPlatformAdapter: PlatformAdapter = {
  chromeStyle: 'linux', coreBinaryName: 'botflow-core', trayIconRelPath: 'icons/botflow-256.png',
  resolveTrayIconPath: (resourcesDir) => resolveLinuxTrayIconPath(resourcesDir, 'icons/botflow-256.png'),
  supportsTray: (env) => detectLinuxTraySupport({ env }).supportsTray, resolveCoreBinaryPath: resolveLinuxCoreBinaryPath,
  prelaunchCheck(_resourcesDir, env): PlatformCheckResult { const info = detectLinuxSession(env); return { ok: true, warnings: info.warnings, errors: [], extraSwitches: info.extraSwitches }; },
  buildWindowOptions: buildLinuxWindowOptions, onTrayClick: (win) => revealLinuxWindow(win),
  attachWindowEvents(win: BrowserWindowLike, onMetricsChanged?: () => void): void {
    attachStandardWindowEvents(win, onMetricsChanged); saveBounds(win);
    for (const [ev, fullScreen] of [['enter-full-screen', true], ['leave-full-screen', false]] as const) win.on(ev, () => win.webContents.send('bf:fullscreen-change', { fullScreen }));
    for (const ev of ['move', 'resize', 'resized'] as const) win.on(ev, () => { if (!x11BoundsTimers.has(win)) saveBounds(win); });
    for (const ev of ['show', 'restore', 'focus', 'hide', 'minimize', 'close', 'closed'] as const) win.on(ev, () => { if ((ev === 'hide' || ev === 'minimize') && !x11SavedBounds.has(win)) saveBounds(win, false); if (ev === 'hide' || ev === 'minimize' || ev === 'close' || ev === 'closed') clearX11Bounds(win); const st = x11Timers.get(win); if (!st) return; if (ev === 'show') { if (!win.isMinimized() && win.isVisible?.() !== false) st[1] = true; } else if (ev === 'close' || ev === 'closed' || (ev === 'hide' || ev === 'minimize' ? st[1] : !win.isMinimized() && win.isVisible?.() !== false)) clearX11(win); });
    if (isLinuxX11Backend() && (x11OrigRestore.has(win) || x11OrigRestore.set(win, win.restore.bind(win)))) win.restore = () => unminimizeX11(win);
  },
};

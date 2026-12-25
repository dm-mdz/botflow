import fs from 'node:fs';
import path from 'node:path';
import { attachStandardWindowEvents, createBaseWindowOptions, revealWindow, type BrowserWindowLike, type BrowserWindowOptions, type PlatformAdapter, type PlatformCheckResult, type ThemeMode } from '../../common/index.js';
import { detectLinuxTraySupport } from './tray_linux.js';
export interface LinuxEnvProbes { readonly readFileText?: (filePath: string) => string | null; readonly pathExists?: (filePath: string) => boolean; }
export interface LinuxSessionInfo { readonly sessionType: 'wayland' | 'x11' | 'unknown'; readonly needsNoSandbox: boolean; readonly pipewireAvailable: boolean; readonly extraSwitches: Array<{ name: string; value?: string }>; readonly warnings: string[]; }
const defaultReadText = (p: string): string | null => { try { return fs.readFileSync(p, 'utf8').trim(); } catch { return null; } };
const x11Timers = new WeakMap<BrowserWindowLike, [ReturnType<typeof setTimeout>, boolean, boolean]>(), x11OrigRestore = new WeakMap<BrowserWindowLike, () => void>();
const clearX11 = (win: BrowserWindowLike): void => { const st = x11Timers.get(win); if (st) { clearTimeout(st[0]); x11Timers.delete(win); } };
const armX11 = (win: BrowserWindowLike, settle: boolean, ms: number, fn: () => void, revealed = false): void => { clearX11(win); const t = setTimeout(() => { x11Timers.delete(win); fn(); }, ms); t.unref?.(); x11Timers.set(win, [t, settle, revealed]); };
const remapX11 = (win: BrowserWindowLike, retries = 1): void => {
  if (win.isDestroyed?.() || x11Timers.get(win)?.[1]) return;
  armX11(win, true, 45, () => {
    if (win.isDestroyed?.()) return;
    if (win.isMinimized()) x11OrigRestore.get(win)?.(); win.show(); if (win.isMinimized()) x11OrigRestore.get(win)?.(); win.focus();
    if (retries > 0) armX11(win, false, 220, () => { if (!win.isDestroyed?.() && (win.isMinimized() || win.isVisible?.() === false)) remapX11(win, retries - 1); }, !win.isMinimized() && win.isVisible?.() !== false);
  });
  win.hide();
};
export function isLinuxX11Backend(env: NodeJS.ProcessEnv = process.env, probes?: LinuxEnvProbes, argv: readonly string[] = process.argv): boolean {
  const cli = argv.reduce((acc, a, i) => (a.startsWith('--ozone-platform=') ? a.slice(17) : a === '--ozone-platform' ? (argv[i + 1] ?? '') : acc), '').trim().toLowerCase();
  if (cli === 'x11' || cli === 'wayland') return cli === 'x11';
  const info = detectLinuxSession(env, probes, argv);
  return info.extraSwitches.some((s) => s.name === 'ozone-platform' && s.value === 'x11') || (info.sessionType === 'x11' && !info.extraSwitches.some((s) => s.name === 'ozone-platform' && s.value === 'wayland'));
}
export const revealLinuxWindow = (win: BrowserWindowLike, isX11 = isLinuxX11Backend()): void => (!isX11 || win.isDestroyed?.() || (!win.isMinimized() && win.isVisible?.() !== false)) ? revealWindow(win) : remapX11(win, 1);
export const resolveLinuxCoreBinaryPath = (resourcesDir: string, env: NodeJS.ProcessEnv = process.env): string => env.APPDIR ? path.join(env.APPDIR, 'resources', 'bin', 'botflow-core') : path.join(resourcesDir, 'bin', 'botflow-core');
export function detectLinuxSession(env: NodeJS.ProcessEnv = process.env, probes?: LinuxEnvProbes, argv: readonly string[] = []): LinuxSessionInfo {
  const readText = probes?.readFileText ?? defaultReadText, exists = probes?.pathExists ?? fs.existsSync, raw = (env.XDG_SESSION_TYPE ?? '').toLowerCase(), runtimeDir = env.PIPEWIRE_RUNTIME_DIR ?? env.XDG_RUNTIME_DIR ?? '';
  const sessionType: 'wayland' | 'x11' | 'unknown' = raw === 'wayland' || Boolean(env.WAYLAND_DISPLAY) ? 'wayland' : raw === 'x11' || Boolean(env.DISPLAY) ? 'x11' : 'unknown';
  const needsNoSandbox = readText('/proc/sys/kernel/unprivileged_userns_clone') === '0' || readText('/proc/sys/user/max_user_namespaces') === '0' || readText('/proc/sys/kernel/apparmor_restrict_unprivileged_userns') === '1';
  const pipewireAvailable = Boolean(runtimeDir && exists(path.join(runtimeDir, 'pipewire-0')));
  const extraSwitches: Array<{ name: string; value?: string }> = [], warnings: string[] = [], ozone = (env.BOTFLOW_OZONE_PLATFORM ?? '').trim().toLowerCase();
  if (needsNoSandbox) { extraSwitches.push({ name: 'no-sandbox' }); warnings.push('Unprivileged userns disabled; enabled --no-sandbox.'); }
  if (!argv.some((a) => /^--ozone-platform(?:-hint)?(?:=|$)/.test(a))) {
    const nvWayland = !ozone && sessionType === 'wayland' && Boolean(readText('/proc/driver/nvidia/version'));
    if (ozone === 'x11' || ozone === 'wayland' || (nvWayland && Boolean(env.DISPLAY))) extraSwitches.push({ name: 'ozone-platform', value: ozone || 'x11' });
    else if (ozone === 'auto' || sessionType === 'wayland') extraSwitches.push({ name: 'ozone-platform-hint', value: 'auto' });
    if (nvWayland && !env.DISPLAY) extraSwitches.push({ name: 'disable-gpu-compositing' });
  }
  if (sessionType === 'wayland') extraSwitches.push({ name: 'enable-features', value: 'WebRTCPipeWireCapturer' });
  if (sessionType === 'wayland' && !pipewireAvailable) warnings.push('Wayland without PipeWire socket; remote screen capture unavailable.');
  return { sessionType, needsNoSandbox, pipewireAvailable, extraSwitches, warnings };
}
export const buildLinuxWindowOptions = (theme: ThemeMode, preloadPath: string): BrowserWindowOptions => createBaseWindowOptions(theme, preloadPath, { title: 'BotFlow', autoHideMenuBar: true });
export const linuxPlatformAdapter: PlatformAdapter = {
  chromeStyle: 'linux', coreBinaryName: 'botflow-core', trayIconRelPath: 'icons/botflow-256.png',
  supportsTray: (env) => detectLinuxTraySupport({ env }).supportsTray, resolveCoreBinaryPath: resolveLinuxCoreBinaryPath,
  prelaunchCheck(_resourcesDir, env): PlatformCheckResult { const info = detectLinuxSession(env); return { ok: true, warnings: info.warnings, errors: [], extraSwitches: info.extraSwitches }; },
  buildWindowOptions: buildLinuxWindowOptions, onTrayClick: (win) => revealLinuxWindow(win),
  attachWindowEvents(win: BrowserWindowLike, onMetricsChanged?: () => void): void {
    attachStandardWindowEvents(win, onMetricsChanged);
    for (const [ev, fullScreen] of [['enter-full-screen', true], ['leave-full-screen', false]] as const) win.on(ev, () => win.webContents.send('bf:fullscreen-change', { fullScreen }));
    for (const ev of ['show', 'restore', 'focus', 'hide', 'minimize', 'close', 'closed'] as const) win.on(ev, () => { if (ev === 'show') { if (x11Timers.get(win)?.[1] === false && !win.isMinimized() && win.isVisible?.() !== false) x11Timers.get(win)![2] = true; } else if (ev === 'close' || ev === 'closed' || (x11Timers.get(win)?.[1] === false && (ev === 'hide' || ev === 'minimize' ? x11Timers.get(win)?.[2] : !win.isMinimized() && win.isVisible?.() !== false))) clearX11(win); });
    if (isLinuxX11Backend() && (x11OrigRestore.has(win) || x11OrigRestore.set(win, win.restore.bind(win)))) win.restore = () => remapX11(win, 1);
  },
};

import path from 'node:path';
import { attachStandardWindowEvents, createBaseWindowOptions, getSurfaceBackgroundColor, revealWindow, SURFACE_DARK, SURFACE_LIGHT, type BrowserWindowLike, type BrowserWindowOptions, type PlatformAdapter, type PlatformCheckResult, type ThemeMode } from '../../common/index.js';
import { checkWindowsCoreStaticLinking } from './runtime_check.js';

export const WIN_SURFACE_DARK = SURFACE_DARK, WIN_SURFACE_LIGHT = SURFACE_LIGHT;
export interface DisplayEventsLike { on(event: 'display-metrics-changed', listener: () => void): void; }
export const getWinBackgroundColor = getSurfaceBackgroundColor;
export const buildWinWindowOptions = (theme: ThemeMode, preloadPath: string): BrowserWindowOptions =>
  createBaseWindowOptions(theme, preloadPath, { title: 'BotFlow', frame: false });
export function attachWinWindowEvents(win: BrowserWindowLike, onMetricsChanged?: () => void, screen?: DisplayEventsLike): void {
  attachStandardWindowEvents(win, onMetricsChanged);
  screen?.on('display-metrics-changed', () => onMetricsChanged?.());
}
export const winPlatformAdapter: PlatformAdapter = {
  chromeStyle: 'win', coreBinaryName: 'botflow-core.exe', trayIconRelPath: 'icons/botflow.ico',
  supportsTray: () => true,
  resolveCoreBinaryPath: (resourcesDir) => path.join(resourcesDir, 'bin', 'botflow-core.exe'),
  prelaunchCheck(resourcesDir): PlatformCheckResult {
    const res = checkWindowsCoreStaticLinking(path.join(resourcesDir, 'bin', 'botflow-core.exe'));
    if (res.ok) return { ok: true, warnings: [], errors: [] };
    const errors = [
      ...(res.missing.length ? [`缺少核心二进制文件：${res.missing.join(', ')}`] : []),
      ...(res.forbiddenDlls.length ? [`检测到非法 MinGW 动态库依赖泄漏：${res.forbiddenDlls.join(', ')}`] : []),
    ];
    return { ok: false, warnings: [], errors };
  },
  buildWindowOptions: buildWinWindowOptions,
  attachWindowEvents: (win, onMetricsChanged) => attachWinWindowEvents(win, onMetricsChanged),
  onTrayClick: revealWindow,
};

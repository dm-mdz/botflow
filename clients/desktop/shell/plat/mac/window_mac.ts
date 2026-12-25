import path from 'node:path';
import { createBaseWindowOptions, getSurfaceBackgroundColor, SURFACE_DARK, SURFACE_LIGHT, type BrowserWindowLike, type BrowserWindowOptions, type PlatformAdapter, type ThemeMode } from '../../common/index.js';
import { buildMacMenuTemplate } from './menu_mac.js';

export const MAC_TRAFFIC_LIGHT_POSITION = { x: 14, y: 12 } as const;
export const MAC_SURFACE_DARK = SURFACE_DARK, MAC_SURFACE_LIGHT = SURFACE_LIGHT;
export const getMacBackgroundColor = getSurfaceBackgroundColor;
export const buildMacWindowOptions = (theme: ThemeMode, preloadPath: string): BrowserWindowOptions =>
  createBaseWindowOptions(theme, preloadPath, { titleBarStyle: 'hiddenInset', trafficLightPosition: { ...MAC_TRAFFIC_LIGHT_POSITION } });
export function attachMacWindowEvents(win: BrowserWindowLike, onMetricsChanged?: () => void): void {
  win.on('enter-full-screen', () => { win.webContents.send('bf:mac-fullscreen', { fullScreen: true, safeLeftInset: 0 }); onMetricsChanged?.(); });
  win.on('leave-full-screen', () => { win.webContents.send('bf:mac-fullscreen', { fullScreen: false, safeLeftInset: 76 }); onMetricsChanged?.(); });
}
export const macPlatformAdapter: PlatformAdapter = {
  chromeStyle: 'mac', coreBinaryName: 'botflow-core', trayIconRelPath: 'icons/trayTemplate.png',
  supportsTray: () => true,
  resolveCoreBinaryPath: (resourcesDir) => path.join(resourcesDir, 'bin', 'botflow-core'),
  prelaunchCheck: () => ({ ok: true, warnings: [], errors: [] }),
  buildWindowOptions: buildMacWindowOptions,
  attachWindowEvents: attachMacWindowEvents,
  buildApplicationMenu: buildMacMenuTemplate,
};

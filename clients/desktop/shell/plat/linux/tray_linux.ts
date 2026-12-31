import fs from 'node:fs'; import path from 'node:path';
export interface LinuxTrayProbeOptions { readonly env?: NodeJS.ProcessEnv; readonly hasStatusNotifierWatcher?: () => boolean; }
export interface LinuxTrayCapability { readonly supportsTray: boolean; readonly fallbackCloseBehavior: 'minimize-to-tray' | 'close-window'; readonly reason: string; }
const KNOWN_TRAY_DESKTOPS = ['kde', 'plasma', 'xfce', 'cinnamon', 'mate', 'lxqt', 'budgie', 'deepin', 'unity'];
const cap = (supportsTray: boolean, reason: string): LinuxTrayCapability => ({ supportsTray, fallbackCloseBehavior: supportsTray ? 'minimize-to-tray' : 'close-window', reason });
export const resolveLinuxTrayIconPath = (resourcesDir: string, preferredRel = 'icons/botflow-256.png', pathExists: (p: string) => boolean = fs.existsSync): string => {
  const primary = path.join(resourcesDir, preferredRel), fallback = path.join(resourcesDir, 'icons', 'app-icon.png');
  return pathExists(primary) ? primary : pathExists(fallback) ? fallback : primary;
};
export function detectLinuxTraySupport(opts?: LinuxTrayProbeOptions): LinuxTrayCapability {
  const env = opts?.env ?? process.env;
  if (env.BOTFLOW_FORCE_NO_TRAY === '1') return cap(false, 'disabled-by-env');
  if (opts?.hasStatusNotifierWatcher) { const ok = opts.hasStatusNotifierWatcher(); return cap(ok, ok ? 'status-notifier-watcher' : 'missing-status-notifier'); }
  if (env.XDG_STATUS_NOTIFIER === '1' || env.APPINDICATOR_ENABLED === '1') return cap(true, 'appindicator-env');
  const desktop = (env.XDG_CURRENT_DESKTOP ?? '').toLowerCase();
  return desktop && KNOWN_TRAY_DESKTOPS.some((d) => desktop.includes(d)) ? cap(true, `desktop:${desktop}`) : cap(false, desktop ? `no-status-notifier:${desktop}` : 'headless-or-unknown-desktop');
}

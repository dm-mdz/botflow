import { revealWindow, type BrowserWindowLike, type MenuItemSpec, type TrayLike } from './index.js';
export { revealWindow };
export interface TrayManagerOptions {
  readonly supportsTray: boolean; readonly initialMinimizeToTray?: boolean; readonly platform?: NodeJS.Platform;
  readonly createTray: () => TrayLike | null; readonly buildMenu: (template: MenuItemSpec[]) => unknown;
  readonly onQuit: () => void; readonly onTrayClick?: (win: BrowserWindowLike) => void;
}
export function restoreLinuxTrayWindow(win: BrowserWindowLike, schedule: (fn: () => void) => unknown = setImmediate): void {
  if (win.isDestroyed?.()) return;
  win.setSkipTaskbar?.(false);
  if (win.isMinimized()) { win.restore(); win.show(); win.moveTop?.(); win.focus(); return; }
  schedule(() => { if (!win.isDestroyed?.()) { win.show(); win.moveTop?.(); win.focus(); } });
}
export const preventDefaultEvent = (event: unknown): boolean => { const fn = (event as { preventDefault?: () => void } | null)?.preventDefault; return typeof fn === 'function' ? (fn.call(event), true) : false; };
export class TrayManager {
  private tray: TrayLike | null = null;
  private minimizeToTray: boolean;
  private roleLabel = '本机服务 · 启动中';
  private quitting = false;
  constructor(private readonly opts: TrayManagerOptions) { this.minimizeToTray = opts.initialMinimizeToTray ?? true; }
  get isTrayActive(): boolean { return this.tray !== null; }
  get shouldHideOnClose(): boolean { return !this.quitting && this.minimizeToTray && this.opts.supportsTray && this.tray !== null; }
  attach(win: BrowserWindowLike): void {
    win.on('close', (ev: unknown) => { if (this.shouldHideOnClose && preventDefaultEvent(ev)) win.hide(); });
    const tray = this.opts.supportsTray ? this.opts.createTray() : null;
    if (!tray) return;
    this.tray = tray; this.tray.setToolTip('BotFlow'); this.tray.on('click', () => this.openMain(win)); this.refreshMenu(win);
  }
  setMinimizeToTray(enabled: boolean): boolean { this.minimizeToTray = Boolean(enabled); return this.opts.supportsTray && this.minimizeToTray; }
  setRoleStatus(label: string, win: BrowserWindowLike): void { if (this.roleLabel !== label) { this.roleLabel = label; if (this.tray) this.refreshMenu(win); } }
  markQuitting(): void { this.quitting = true; }
  destroy(): void { this.tray?.destroy(); this.tray = null; }
  private openMain(win: BrowserWindowLike): void {
    if (win.isDestroyed?.()) return;
    if (this.opts.onTrayClick) this.opts.onTrayClick(win);
    else if ((this.opts.platform ?? process.platform) === 'linux' && (win.isMinimized() || win.isVisible?.() === false)) restoreLinuxTrayWindow(win);
    else revealWindow(win);
  }
  private refreshMenu(win: BrowserWindowLike): void { if (this.tray) this.tray.setContextMenu(this.opts.buildMenu([{ label: '打开 BotFlow 主窗口', click: () => this.openMain(win) }, { label: `本机角色状态：${this.roleLabel}`, enabled: false }, { type: 'separator' }, { label: '彻底退出', click: () => { this.markQuitting(); this.opts.onQuit(); } }])); }
}
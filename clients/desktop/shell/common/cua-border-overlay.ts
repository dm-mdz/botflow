import { createSecureWebPreferences, type BoundsRect, type BrowserWindowOptions } from './index.js';

export type CuaBorderMode = 'none' | 'active' | 'paused_human';
export interface CuaBorderStatePayload {
  readonly kind: 'cua_border_state'; readonly cua_border_state: CuaBorderMode; readonly control_mode: 'foreground' | 'background';
  readonly proj_id?: number; readonly bot_id?: number; readonly preempt_count?: number; readonly retry_base_sec?: number;
  readonly retry_delay_ms?: number; readonly next_retry_at_ms?: number; readonly auto_exited?: boolean; readonly reason?: string;
}
export interface CuaBorderToastPayload { readonly reason: string; readonly message: string; readonly preemptCount: number; readonly projId?: number; readonly botId?: number; }
export interface OverlayWindowLike {
  showInactive?(): void; show(): void; hide(): void; destroy(): void; isDestroyed?(): boolean;
  setBounds?(b: BoundsRect): void; setIgnoreMouseEvents?(ignore: boolean, opts?: { forward?: boolean }): void;
  setAlwaysOnTop?(flag: boolean, level?: string): void; loadURL?(url: string): Promise<void> | void;
}
export interface CuaBorderOverlayOptions {
  readonly createOverlayWindow?: (opts: BrowserWindowOptions & { transparent?: boolean; focusable?: boolean; alwaysOnTop?: boolean; hasShadow?: boolean }) => OverlayWindowLike;
  readonly getScreenBounds?: () => BoundsRect; readonly onToast?: (toast: CuaBorderToastPayload) => void; readonly nowFn?: () => number;
}
function computeResumeSec(s: CuaBorderStatePayload, nowMs: number): number {
  if (typeof s.next_retry_at_ms === 'number' && s.next_retry_at_ms > nowMs) return Math.ceil((s.next_retry_at_ms - nowMs) / 1000);
  if (typeof s.retry_delay_ms === 'number' && s.retry_delay_ms > 0) return Math.ceil(s.retry_delay_ms / 1000);
  return Math.max(0, Math.round(s.retry_base_sec ?? 0));
}
function buildOverlayHtml(mode: 'active' | 'paused_human', resumeSec: number, preemptCount?: number): string {
  const isAmber = mode === 'paused_human', color = isAmber ? '#f59e0b' : '#2563eb';
  const label = isAmber ? `人工接管暂停 · ${Math.max(0, resumeSec)}s 后恢复 (${preemptCount ?? 1}/3)` : 'AI 前台操作中 · 移动鼠标或按键可随时抢占';
  return `data:text/html;charset=utf-8,${encodeURIComponent(`<!doctype html><html><body style="margin:0;overflow:hidden;background:transparent;pointer-events:none;font-family:system-ui,sans-serif"><div style="position:fixed;inset:0;box-sizing:border-box;border:3px solid ${color};box-shadow:inset 0 0 12px ${color}66;border-radius:6px"></div><div style="position:fixed;top:10px;left:50%;transform:translateX(-50%);padding:4px 12px;border-radius:999px;background:${color};color:#fff;font-size:12px;font-weight:600;white-space:nowrap">${label}</div></body></html>`)}`;
}
export function parseCuaBorderState(raw: unknown): CuaBorderStatePayload | null {
  if (!raw || typeof raw !== 'object') return null;
  const r = ((raw as Record<string, unknown>).payload && typeof (raw as Record<string, unknown>).payload === 'object' ? (raw as Record<string, unknown>).payload : raw) as Record<string, unknown>;
  if (r.kind !== 'cua_border_state') return null;
  const stateVal = r.cua_border_state === 'active' || r.cua_border_state === 'paused_human' ? r.cua_border_state : 'none';
  const numOpt = (k: string) => (typeof r[k] === 'number' && Number.isFinite(r[k] as number) ? { [k]: r[k] as number } : {});
  return {
    kind: 'cua_border_state', cua_border_state: stateVal, control_mode: r.control_mode === 'background' ? 'background' : 'foreground',
    ...numOpt('proj_id'), ...numOpt('bot_id'), ...numOpt('preempt_count'), ...numOpt('retry_base_sec'), ...numOpt('retry_delay_ms'), ...numOpt('next_retry_at_ms'),
    ...(typeof r.auto_exited === 'boolean' ? { auto_exited: r.auto_exited } : {}),
    ...(typeof r.reason === 'string' && r.reason.trim() ? { reason: r.reason.trim() } : {}),
  };
}
export class CuaBorderOverlay {
  private win: OverlayWindowLike | null = null; private mode: CuaBorderMode = 'none';
  constructor(private readonly opts: CuaBorderOverlayOptions = {}) {}
  get currentMode(): CuaBorderMode { return this.mode; }
  get isVisible(): boolean { return Boolean(this.win && !this.win.isDestroyed?.() && this.mode !== 'none'); }
  applyState(state: CuaBorderStatePayload): void {
    const preempt = state.preempt_count ?? 0, preemptExit = Boolean(state.auto_exited) || state.reason === 'HUMAN_PREEMPTED_EXIT' || preempt > 3;
    if (preemptExit || state.cua_border_state === 'none' || state.control_mode === 'background') {
      this.destroy();
      if (preemptExit) this.opts.onToast?.({ reason: 'HUMAN_PREEMPTED_EXIT', preemptCount: Math.max(preempt, 4), message: '检测到连续人工抢占，AI 桌面自动化已自动让出并退出。', ...(state.proj_id !== undefined ? { projId: state.proj_id } : {}), ...(state.bot_id !== undefined ? { botId: state.bot_id } : {}) });
      return;
    }
    this.mode = state.cua_border_state;
    if (!this.opts.createOverlayWindow) return;
    const b = this.opts.getScreenBounds?.() ?? { x: 0, y: 0, width: 1440, height: 900 };
    if (!this.win || this.win.isDestroyed?.()) {
      this.win = this.opts.createOverlayWindow({ x: b.x, y: b.y, width: b.width, height: b.height, show: false, frame: false, transparent: true, focusable: false, skipTaskbar: true, alwaysOnTop: true, hasShadow: false, webPreferences: createSecureWebPreferences() });
      this.win.setIgnoreMouseEvents?.(true, { forward: true }); this.win.setAlwaysOnTop?.(true, 'screen-saver');
    } else this.win.setBounds?.(b);
    void this.win.loadURL?.(buildOverlayHtml(state.cua_border_state, computeResumeSec(state, (this.opts.nowFn ?? Date.now)()), preempt));
    if (this.win.showInactive) this.win.showInactive(); else this.win.show();
  }
  destroy(): void {
    this.mode = 'none'; const cur = this.win; this.win = null;
    if (cur && !cur.isDestroyed?.()) { try { cur.hide(); cur.destroy(); } catch { /* ignore */ } }
  }
}

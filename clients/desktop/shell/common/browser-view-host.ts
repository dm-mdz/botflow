import { buildNativeContextMenuTemplate, createSecureWebPreferences, errMsg, type BoundsRect, type BrowserAclRule, type BrowserNavAction, type BrowserNavResult, type BrowserViewEventPayload, type BrowserWindowLike, type ContextMenuParamsLike, type MenuItemSpec, type SecureWebPreferences, type WebContentsLike, type WebContentsViewLike } from './index.js';
import { isSafeHttpUrl, normalizeBrowserUrl } from './ipc-bridge.js';

export const CAPTURE_TIMEOUT_MS = 80, BROWSER_AUTOFILL_RPC_ID = 3843;
export const ALLOWED_CDP_METHODS: ReadonlySet<string> = new Set(['Page.navigate', 'Page.reload', 'Page.captureScreenshot', 'Page.getLayoutMetrics', 'DOM.getDocument', 'DOM.querySelector', 'DOM.getOuterHTML', 'Runtime.evaluate', 'Input.dispatchMouseEvent', 'Input.dispatchKeyEvent', 'Input.insertText', 'Emulation.setDeviceMetricsOverride']);
const ACL_RES_TYPES = new Set(['mainFrame', 'subFrame', 'xhr', 'fetch']);
const ACL_ABORT_CODES = new Set(['ERR_FAILED', 'ERR_ABORTED', 'ERR_BLOCKED_BY_CLIENT']), ACL_ABORT_ERRNOS = new Set([-2, -3, -20]);
const toPid = (id: string | number): number => (Number.isFinite(Number(id)) ? Number(id) : 0);
const failRes = (code: string, error: string): BrowserNavResult => ({ ok: false, code, error });
const globMatch = (pat: string, text: string): boolean => new RegExp(`^${pat.replace(/[.+^${}()|[\]\\]/g, '\\$&').replace(/\*/g, '.*').replace(/\?/g, '.')}$`, 'i').test(text);

export function normalizeAclRules(raw: readonly unknown[]): BrowserAclRule[] {
  const out: BrowserAclRule[] = [];
  for (const item of raw) {
    if (!item || typeof item !== 'object') continue;
    const r = item as Record<string, unknown>, pat = String(r.pattern ?? '').trim();
    if (!pat) continue;
    const rt = String(r.ruleType ?? r.rule_type ?? r.mode ?? r.action ?? 'deny').toLowerCase();
    out.push({ ruleType: rt === 'allow' || rt === 'whitelist' ? 'allow' : 'deny', pattern: pat, enabled: r.enabled !== false && r.enabled !== 0 });
  }
  return out;
}
export interface AutofillField { selector: string; valueBytes: Uint8Array; }
export interface AutofillRequest { expectedOrigin: string; fields: AutofillField[]; }
export type CreateViewFn = (opts: { webPreferences: SecureWebPreferences }) => WebContentsViewLike;
export interface BrowserViewHostOptions { onEvent?: (ev: BrowserViewEventPayload) => void; onContextMenu?: (view: WebContentsViewLike, params: unknown) => void; }
export function zeroizeBytes(buf: Uint8Array): void { buf.fill(0); }
export function buildBrowserContextMenuTemplate(wc: WebContentsLike, rawParams: unknown): MenuItemSpec[] {
  const nav: MenuItemSpec[] = [
    { label: '后退', enabled: Boolean(wc.canGoBack?.()), click: () => { if (wc.canGoBack?.()) wc.goBack?.(); } },
    { label: '前进', enabled: Boolean(wc.canGoForward?.()), click: () => { if (wc.canGoForward?.()) wc.goForward?.(); } },
    { label: '刷新', click: () => { wc.reload?.(); } },
  ];
  const edit = buildNativeContextMenuTemplate((rawParams && typeof rawParams === 'object' ? rawParams : {}) as ContextMenuParamsLike);
  return edit.length ? [...nav, { type: 'separator' }, ...edit] : nav;
}
export class BrowserViewHost {
  private readonly views = new Map<string, WebContentsViewLike>();
  private readonly aclMap = new Map<string, BrowserAclRule[]>();
  private readonly aclBlockedMap = new Map<string, { url: string; reason: string }>();
  constructor(private readonly hostWindow: BrowserWindowLike, private readonly createView: CreateViewFn, private readonly captureTimeoutMs = CAPTURE_TIMEOUT_MS, private readonly opts?: BrowserViewHostOptions) {}
  private hostGone(): boolean { return Boolean(this.hostWindow.isDestroyed?.()); }
  private guardUrlAcl(projId: string | number, url: string, record = true, emit = true): { allowed: boolean; reason?: string; rule?: string } {
    const chk = this.checkUrlAcl(projId, url);
    if (!chk.allowed && emit) {
      const reason = chk.reason ?? 'ACL blocked';
      if (record) this.aclBlockedMap.set(String(projId), { url, reason });
      this.opts?.onEvent?.({ projId: toPid(projId), kind: 'acl_blocked', url, reason, ...(chk.rule ? { rule: chk.rule } : {}) });
    }
    return chk;
  }
  setProjectAcl(projId: string | number, rules: readonly unknown[]): void { this.aclMap.set(String(projId), normalizeAclRules(rules)); }
  checkUrlAcl(projId: string | number, rawUrl: string): { allowed: boolean; reason?: string; rule?: string } {
    if (!rawUrl || rawUrl.toLowerCase() === 'about:blank') return { allowed: true };
    const rules = (this.aclMap.get(String(projId)) ?? []).filter((r) => r.enabled !== false);
    if (!rules.length) return { allowed: true };
    let host = '', cleanUrl = rawUrl;
    try { const u = new URL(rawUrl); host = u.hostname; u.username = ''; u.password = ''; cleanUrl = u.toString(); } catch { return { allowed: false, reason: 'Invalid URL for ACL' }; }
    let hasAllow = false, allowHit = false;
    for (const r of rules) {
      const hit = globMatch(r.pattern, r.pattern.includes('://') || r.pattern.includes('/') ? cleanUrl : host);
      if (r.ruleType === 'deny' && hit) return { allowed: false, reason: `ACL denied: ${r.pattern}`, rule: r.pattern };
      if (r.ruleType === 'allow') { hasAllow = true; if (hit) allowHit = true; }
    }
    return hasAllow && !allowHit ? { allowed: false, reason: 'URL not in ACL allowlist' } : { allowed: true };
  }
  static partitionForProject(projId: string | number): string {
    const clean = String(projId).replace(/[^a-zA-Z0-9_-]/g, '');
    if (!clean) throw new Error('Invalid project id');
    return `persist:bf_proj_${clean}`;
  }
  private navSnapshot = (wc: WebContentsLike) => ({ url: wc.getURL?.() ?? '', canGoBack: Boolean(wc.canGoBack?.()), canGoForward: Boolean(wc.canGoForward?.()) });
  private bindViewEvents(projId: string | number, view: WebContentsViewLike): void {
    const key = String(projId), pid = toPid(projId), wc = view.webContents;
    const emitNav = (kind: 'navigate' | 'loading' = 'navigate', loading?: boolean) => {
      if (kind === 'navigate' || loading) this.aclBlockedMap.delete(key);
      this.opts?.onEvent?.({ projId: pid, kind, ...this.navSnapshot(wc), ...(loading !== undefined ? { loading } : {}) });
    };
    const guardNav = (ev: unknown, url: unknown) => { if (!this.guardUrlAcl(projId, String(url ?? '')).allowed) (ev as { preventDefault?: () => void })?.preventDefault?.(); };
    wc.on?.('will-navigate', guardNav); wc.on?.('will-redirect', guardNav);
    wc.on?.('did-navigate', () => emitNav('navigate')); wc.on?.('did-navigate-in-page', () => emitNav('navigate'));
    wc.on?.('did-start-loading', () => emitNav('loading', true)); wc.on?.('did-stop-loading', () => emitNav('loading', false));
    wc.on?.('page-title-updated', (_ev, title) => this.opts?.onEvent?.({ projId: pid, kind: 'title', title: String(title ?? '') }));
    wc.on?.('did-fail-load', (_ev, errorCode, errorDescription, validatedURL, isMainFrame) => {
      const code = Number(errorCode ?? -1);
      if (isMainFrame === false || code === -3 || (this.aclBlockedMap.has(key) && (code === -2 || code === -20))) return;
      this.opts?.onEvent?.({ projId: pid, kind: 'fail', url: String(validatedURL ?? ''), errorCode: code, errorDescription: String(errorDescription ?? 'LOAD_FAILED') });
    });
    wc.on?.('context-menu', (_ev, params) => this.opts?.onContextMenu?.(view, params));
    wc.setWindowOpenHandler?.((details) => {
      const norm = normalizeBrowserUrl(details?.url ?? '');
      if (norm.ok && norm.url !== 'about:blank' && this.guardUrlAcl(projId, norm.url).allowed) void this.navigate(projId, norm.url);
      return { action: 'deny' };
    });
    wc.session?.webRequest?.onBeforeRequest?.((d, cb) => {
      if (d.resourceType && !ACL_RES_TYPES.has(d.resourceType)) { cb({}); return; }
      cb(this.guardUrlAcl(projId, d.url, true, !d.resourceType || d.resourceType === 'mainFrame').allowed ? {} : { cancel: true });
    });
  }
  getOrCreateView(projId: string | number): WebContentsViewLike {
    const key = String(projId), existing = this.views.get(key);
    if (existing) return existing;
    const view = this.createView({ webPreferences: createSecureWebPreferences({ partition: BrowserViewHost.partitionForProject(key) }) });
    if (!this.hostGone()) this.hostWindow.contentView?.addChildView(view);
    view.setVisible(false); this.views.set(key, view); this.bindViewEvents(projId, view);
    return view;
  }
  async navigate(projId: string | number, rawUrl: string): Promise<BrowserNavResult> {
    if (this.hostGone()) return failRes('HOST_DESTROYED', 'Host window destroyed');
    const norm = normalizeBrowserUrl(rawUrl);
    if (!norm.ok) return failRes(norm.code, norm.error);
    const acl = this.guardUrlAcl(projId, norm.url, false);
    if (!acl.allowed) return failRes('ACL_BLOCKED', acl.reason ?? 'ACL blocked');
    this.aclBlockedMap.delete(String(projId));
    try { await this.getOrCreateView(projId).webContents.loadURL(norm.url); return { ok: true, url: norm.url }; }
    catch (err) {
      const code = String((err as { code?: unknown })?.code ?? ''), errno = Number((err as { errno?: unknown })?.errno ?? 0), blocked = this.aclBlockedMap.get(String(projId));
      if (blocked && (ACL_ABORT_CODES.has(code) || ACL_ABORT_ERRNOS.has(errno))) return failRes('ACL_BLOCKED', blocked.reason);
      return code === 'ERR_ABORTED' || errno === -3 ? { ok: true, url: norm.url } : failRes(code || 'LOAD_FAILED', errMsg(err));
    }
  }
  async performNavAction(projId: string | number, action: BrowserNavAction, url?: string): Promise<BrowserNavResult> {
    if (action === 'navigate') return this.navigate(projId, url ?? '');
    if (this.hostGone()) return failRes('HOST_DESTROYED', 'Host window destroyed');
    const view = this.views.get(String(projId));
    if (!view) return { ok: true, canGoBack: false, canGoForward: false };
    this.aclBlockedMap.delete(String(projId));
    const wc = view.webContents;
    try {
      if (action === 'back') { if (wc.canGoBack?.()) wc.goBack?.(); } else if (action === 'forward') { if (wc.canGoForward?.()) wc.goForward?.(); }
      else if (action === 'reload') wc.reload?.(); else if (action === 'stop') wc.stop?.();
      return { ok: true, ...this.navSnapshot(wc) };
    } catch (err) { return failRes('NAV_ACTION_FAILED', errMsg(err)); }
  }
  async sendCdpCommand(projId: string | number, method: string, params?: Record<string, unknown>): Promise<unknown> {
    if (!ALLOWED_CDP_METHODS.has(method)) throw new Error(`CDP method not in whitelist: ${method}`);
    const view = this.getOrCreateView(projId), aclUrl = method === 'Page.navigate' && typeof params?.url === 'string' ? params.url : method === 'Runtime.evaluate' ? (view.webContents.getURL?.() ?? '') : '';
    if (aclUrl) { const c = this.checkUrlAcl(projId, aclUrl); if (!c.allowed) throw Object.assign(new Error(c.reason ?? 'ACL blocked'), { code: 'ACL_BLOCKED' }); }
    const dbg = view.webContents.debugger;
    if (!dbg) throw new Error('Internal debugger unavailable');
    if (!dbg.isAttached()) dbg.attach('1.3');
    return dbg.sendCommand(method, params ?? {});
  }
  async captureAndHide(projId: string | number): Promise<string | null> {
    const view = this.views.get(String(projId));
    if (!view) return null;
    try {
      return await new Promise<string | null>((resolve) => {
        let settled = false;
        const done = (v: string | null) => { if (!settled) { settled = true; clearTimeout(t); resolve(v); } };
        const t = setTimeout(() => done(null), this.captureTimeoutMs); t.unref?.();
        view.webContents.capturePage().then((img) => {
          const sz = img.getSize?.(), out = sz && sz.width > 0 && img.resize ? img.resize({ width: Math.max(1, Math.round(sz.width * 0.5)) }) : img;
          done(out.toJPEG ? `data:image/jpeg;base64,${out.toJPEG(70).toString('base64')}` : (out.toDataURL ? out.toDataURL() : null));
        }).catch(() => done(null));
      });
    } finally { view.setVisible(false); }
  }
  showAndSyncBounds(projId: string | number, rect: BoundsRect): void {
    if (this.hostGone()) return;
    const clamp = (v: unknown) => (Number.isFinite(v) ? Math.max(0, Math.round(v as number)) : 0);
    const b = { x: clamp(rect?.x), y: clamp(rect?.y), width: clamp(rect?.width), height: clamp(rect?.height) };
    if (b.width <= 0 || b.height <= 0) { this.views.get(String(projId))?.setVisible(false); return; }
    const view = this.getOrCreateView(projId);
    view.setBounds(b); view.setVisible(true);
  }
  async autofill(projId: string | number, req: AutofillRequest): Promise<{ filled: number }> {
    const view = this.views.get(String(projId)), decoder = new TextDecoder(), pairs: Array<[string, string]> = [];
    let script = '';
    try {
      if (!view) throw new Error('Project browser view not found');
      const curRaw = view.webContents.getURL();
      if (!isSafeHttpUrl(curRaw) || !isSafeHttpUrl(req.expectedOrigin)) throw new Error('Autofill requires valid http(s) origin');
      const curOrigin = new URL(curRaw).origin, expOrigin = new URL(req.expectedOrigin).origin;
      if (curOrigin !== expOrigin) throw new Error(`Origin mismatch: expected ${expOrigin}, got ${curOrigin}`);
      for (const f of req.fields) pairs.push([f.selector.trim() || 'input[type="password"]', decoder.decode(f.valueBytes)]);
      script = `(()=>{if(window.location.origin!==${JSON.stringify(expOrigin)})return false;let n=0;const iSet=typeof HTMLInputElement!=='undefined'?Object.getOwnPropertyDescriptor(HTMLInputElement.prototype,'value')?.set:undefined;const tSet=typeof HTMLTextAreaElement!=='undefined'?Object.getOwnPropertyDescriptor(HTMLTextAreaElement.prototype,'value')?.set:undefined;for(const [s,v] of ${JSON.stringify(pairs)}){const e=document.querySelector(s);if(!e)continue;e.focus?.();const set=typeof HTMLTextAreaElement!=='undefined'&&e instanceof HTMLTextAreaElement?tSet:(typeof HTMLInputElement!=='undefined'&&e instanceof HTMLInputElement?iSet:undefined);if(set)set.call(e,v);else e.value=v;e.dispatchEvent?.(new Event('input',{bubbles:true}));e.dispatchEvent?.(new Event('change',{bubbles:true}));n++;}return n;})()`;
      const res = await view.webContents.executeJavaScript(script, true);
      if (res === false) throw new Error('Runtime origin mismatch during atomic autofill');
      return { filled: typeof res === 'number' ? res : 0 };
    } finally { pairs.length = 0; script = ''; for (const f of req.fields) zeroizeBytes(f.valueBytes); }
  }
  async destroyProjectView(projId: string | number): Promise<void> {
    const key = String(projId), view = this.views.get(key);
    if (!view) return;
    this.views.delete(key); this.aclBlockedMap.delete(key); view.setVisible(false);
    try { if (view.webContents.debugger?.isAttached()) view.webContents.debugger.detach(); } catch { /* ignore */ }
    if (!this.hostGone()) this.hostWindow.contentView?.removeChildView(view);
    try { await view.webContents.session?.clearStorageData?.(); } catch { /* ignore */ }
    view.webContents.destroy?.();
  }
}

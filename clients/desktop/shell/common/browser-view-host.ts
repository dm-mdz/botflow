import fs from 'node:fs'; import path from 'node:path';
import { buildNativeContextMenuTemplate, createSecureWebPreferences, errMsg, type BoundsRect, type BrowserAclRule, type BrowserNavAction, type BrowserNavResult, type BrowserTabAction, type BrowserTabInfo, type BrowserViewEventPayload, type BrowserWindowLike, type ContextMenuParamsLike, type MenuItemSpec, type SecureWebPreferences, type WebContentsLike, type WebContentsViewLike } from './index.js';
import { isSafeHttpUrl, normalizeBrowserUrl } from './ipc-bridge.js';
import type { SnapshotRefEntry } from './browser-act-runner.js';

export type { BrowserTabInfo };
export const CAPTURE_TIMEOUT_MS = 250, BROWSER_AUTOFILL_RPC_ID = 3843, MAX_TABS_PER_PROJECT = 8, WARM_IDLE_RETHROTTLE_MS = 30_000, PENDING_PARTITION_WIPES_FILE = 'pending_partition_wipes.json';
export interface PartitionSessionLike { clearStorageData?: () => Promise<void>; clearCache?: () => Promise<void>; }
export type PartitionSessionResolver = (partition: string) => PartitionSessionLike | null | undefined;
export interface PendingPartitionWipeEntry { readonly accountId: string; readonly partitions: readonly string[]; readonly createdAtMs: number; }
const sanitizeId = (raw: string | number | null | undefined): string => String(raw ?? '').trim().replace(/[^a-zA-Z0-9_-]/g, '');
export function readPendingPartitionWipes(userDataDir: string): PendingPartitionWipeEntry[] {
  try {
    const raw = JSON.parse(fs.readFileSync(path.join(userDataDir, PENDING_PARTITION_WIPES_FILE), 'utf8')) as unknown;
    return Array.isArray(raw) ? raw.flatMap((e) => {
      const r = e && typeof e === 'object' ? (e as Record<string, unknown>) : null, accountId = r ? sanitizeId(String(r.accountId ?? '')) : '';
      return !accountId ? [] : [{ accountId, partitions: Array.isArray(r!.partitions) ? r!.partitions.filter((p): p is string => typeof p === 'string' && p.startsWith(`persist:acct_${accountId}_proj_`)) : [], createdAtMs: Number(r!.createdAtMs) || Date.now() }];
    }) : [];
  } catch { return []; }
}
export function writePendingPartitionWipesAtomic(userDataDir: string, entries: readonly PendingPartitionWipeEntry[]): void {
  fs.mkdirSync(userDataDir, { recursive: true });
  const target = path.join(userDataDir, PENDING_PARTITION_WIPES_FILE), tmp = `${target}.tmp.${process.pid}.${Date.now()}`, fd = fs.openSync(tmp, 'w');
  try { fs.writeFileSync(fd, JSON.stringify(entries), 'utf8'); fs.fsyncSync(fd); } finally { fs.closeSync(fd); }
  fs.renameSync(tmp, target);
}
function discoverAccountPartitions(userDataDir: string, cleanAcct: string): { partitions: string[]; dirs: string[] } {
  const partRoot = path.join(userDataDir, 'Partitions'), prefix = `acct_${cleanAcct}_proj_`, partitions: string[] = [], dirs: string[] = [];
  try { for (const n of fs.readdirSync(partRoot)) if (n.startsWith(prefix)) { partitions.push(`persist:${n}`); dirs.push(path.join(partRoot, n)); } } catch { /* absent */ }
  return { partitions, dirs };
}
async function wipeAccountPartitionsNow(userDataDir: string, cleanAcct: string, knownParts: readonly string[], resolver?: PartitionSessionResolver): Promise<string[]> {
  const disk = discoverAccountPartitions(userDataDir, cleanAcct), parts = Array.from(new Set([...knownParts, ...disk.partitions]));
  for (const p of parts) { const s = resolver?.(p); if (s?.clearStorageData) await s.clearStorageData(); if (s?.clearCache) await s.clearCache(); }
  for (const d of disk.dirs) fs.rmSync(d, { recursive: true, force: true });
  return parts;
}
export const OFFSCREEN_PARK_BOUNDS: BoundsRect = { x: -10000, y: -10000, width: 1280, height: 800 };
export const ALLOWED_CDP_METHODS: ReadonlySet<string> = new Set([
  'Page.navigate', 'Page.reload', 'Page.captureScreenshot', 'Page.getLayoutMetrics', 'Page.startScreencast', 'Page.stopScreencast', 'Page.screencastFrameAck',
  'DOM.getDocument', 'DOM.querySelector', 'DOM.getOuterHTML', 'DOM.describeNode', 'DOM.getBoxModel', 'DOM.resolveNode',
  'Accessibility.getFullAXTree', 'Runtime.evaluate', 'Runtime.callFunctionOn',
  'Input.dispatchMouseEvent', 'Input.dispatchKeyEvent', 'Input.insertText', 'Emulation.setDeviceMetricsOverride',
]);
const ACL_RES_TYPES = new Set(['mainFrame', 'subFrame', 'xhr', 'fetch']), ACL_ABORT_CODES = new Set(['ERR_FAILED', 'ERR_ABORTED', 'ERR_BLOCKED_BY_CLIENT']), ACL_ABORT_ERRNOS = new Set([-2, -3, -20]);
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
export interface BrowserViewHostOptions { onEvent?: (ev: BrowserViewEventPayload) => void; onContextMenu?: (view: WebContentsViewLike, params: unknown) => void; assertViewRuntime?: () => void; }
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
interface TabSlot { tabId: string; view: WebContentsViewLike; title: string; openerTabId?: string; lastUsed: number; lastGoodFrame: string | null; refs: SnapshotRefEntry[]; onscreen: boolean; idleTimer: ReturnType<typeof setTimeout> | null; }
interface ProjectPool { tabs: Map<string, TabSlot>; activeTabId: string; seq: number; lastOnscreenBounds: BoundsRect | null; }

export class BrowserViewHost {
  private readonly pools = new Map<string, ProjectPool>(); private readonly aclMap = new Map<string, BrowserAclRule[]>(); private readonly aclBlockedMap = new Map<string, { url: string; reason: string }>();
  private activeAccountId: string | null = null;
  constructor(private readonly hostWindow: BrowserWindowLike, private readonly createView: CreateViewFn, private readonly captureTimeoutMs = CAPTURE_TIMEOUT_MS, private readonly opts?: BrowserViewHostOptions) {}
  private hostGone(): boolean { return Boolean(this.hostWindow.isDestroyed?.()); }
  getActiveAccountId(): string | null { return this.activeAccountId; }
  setActiveAccount(accountId: string | null): void {
    if (!accountId) { this.activeAccountId = null; return; }
    const clean = sanitizeId(accountId); if (!clean) throw Object.assign(new Error('Invalid accountId'), { code: 'ACCOUNT_INVALID' });
    if (this.activeAccountId && this.activeAccountId !== clean) this.disposeAllPools(false);
    this.activeAccountId = clean;
  }
  private requirePoolKey(projId: string | number): string { if (!this.activeAccountId) throw Object.assign(new Error('Confirmed active accountId required before creating BrowserView'), { code: 'ACCOUNT_UNSET' }); return `${this.activeAccountId}:${String(projId)}`; }
  private tryPoolKey(projId: string | number): string | null { return this.activeAccountId ? `${this.activeAccountId}:${String(projId)}` : null; }
  private getPool(projId: string | number): ProjectPool { const key = this.requirePoolKey(projId); let pool = this.pools.get(key); if (!pool) { pool = { tabs: new Map(), activeTabId: '', seq: 0, lastOnscreenBounds: null }; this.pools.set(key, pool); } return pool; }
  private guardUrlAcl(projId: string | number, url: string, record = true, emit = true): { allowed: boolean; reason?: string; rule?: string } {
    const chk = this.checkUrlAcl(projId, url);
    if (!chk.allowed && emit) { const reason = chk.reason ?? 'ACL blocked', k = this.tryPoolKey(projId); if (record && k) this.aclBlockedMap.set(k, { url, reason }); this.opts?.onEvent?.({ projId: toPid(projId), kind: 'acl_blocked', url, reason, ...(chk.rule ? { rule: chk.rule } : {}) }); }
    return chk;
  }
  setProjectAcl(projId: string | number, rules: readonly unknown[]): void { this.aclMap.set(this.tryPoolKey(projId) ?? String(projId), normalizeAclRules(rules)); }
  checkUrlAcl(projId: string | number, rawUrl: string): { allowed: boolean; reason?: string; rule?: string } {
    if (!rawUrl || rawUrl.toLowerCase() === 'about:blank') return { allowed: true };
    const k = this.tryPoolKey(projId), rules = ((k ? this.aclMap.get(k) : undefined) ?? this.aclMap.get(String(projId)) ?? []).filter((r) => r.enabled !== false);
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
  static partitionForProject(projId: string | number, accountId: string): string { const a = sanitizeId(accountId), p = sanitizeId(projId); if (!a || !p) throw new Error('Confirmed active accountId and valid projId required'); return `persist:acct_${a}_proj_${p}`; }
  private navSnapshot = (wc: WebContentsLike) => ({ url: wc.getURL?.() ?? '', canGoBack: Boolean(wc.canGoBack?.()), canGoForward: Boolean(wc.canGoForward?.()) });
  private emitTabsChanged(projId: string | number): void { const k = this.tryPoolKey(projId), pool = k ? this.pools.get(k) : undefined; this.opts?.onEvent?.({ projId: toPid(projId), kind: 'tabs_changed', activeTabId: pool?.activeTabId ?? '', tabs: this.listTabs(projId) }); }
  private disposeSlot(slot: TabSlot, clearStorage = false): void {
    if (slot.idleTimer) { clearTimeout(slot.idleTimer); slot.idleTimer = null; }
    slot.view.setVisible(false);
    try { if (slot.view.webContents.debugger?.isAttached()) slot.view.webContents.debugger.detach(); } catch { /* ignore */ }
    if (!this.hostGone()) this.hostWindow.contentView?.removeChildView(slot.view);
    if (clearStorage) void slot.view.webContents.session?.clearStorageData?.()?.catch?.(() => {});
    slot.view.webContents.destroy?.();
  }
  private bindViewEvents(projId: string | number, poolKey: string, slot: TabSlot): void {
    const pid = toPid(projId), wc = slot.view.webContents;
    const tagTab = () => { const pool = this.pools.get(poolKey); return pool && pool.tabs.size > 1 ? { tabId: slot.tabId } : {}; };
    const emitNav = (kind: 'navigate' | 'loading' = 'navigate', loading?: boolean) => { if (kind === 'navigate' || loading) this.aclBlockedMap.delete(poolKey); this.opts?.onEvent?.({ projId: pid, kind, ...this.navSnapshot(wc), ...(loading !== undefined ? { loading } : {}), ...tagTab() }); };
    const guardNav = (ev: unknown, url: unknown) => { if (!this.guardUrlAcl(projId, String(url ?? '')).allowed) (ev as { preventDefault?: () => void })?.preventDefault?.(); };
    wc.on?.('will-navigate', guardNav); wc.on?.('will-redirect', guardNav);
    wc.on?.('did-navigate', () => emitNav('navigate')); wc.on?.('did-navigate-in-page', () => emitNav('navigate'));
    wc.on?.('did-start-loading', () => emitNav('loading', true)); wc.on?.('did-stop-loading', () => emitNav('loading', false));
    wc.on?.('page-title-updated', (_ev, title) => { slot.title = String(title ?? ''); this.opts?.onEvent?.({ projId: pid, kind: 'title', title: slot.title, ...tagTab() }); });
    wc.on?.('did-fail-load', (_ev, errorCode, errorDescription, validatedURL, isMainFrame) => {
      const code = Number(errorCode ?? -1);
      if (isMainFrame === false || code === -3 || (this.aclBlockedMap.has(poolKey) && (code === -2 || code === -20))) return;
      this.opts?.onEvent?.({ projId: pid, kind: 'fail', url: String(validatedURL ?? ''), errorCode: code, errorDescription: String(errorDescription ?? 'LOAD_FAILED'), ...tagTab() });
    });
    wc.on?.('context-menu', (_ev, params) => this.opts?.onContextMenu?.(slot.view, params));
    wc.setWindowOpenHandler?.((d) => { const n = normalizeBrowserUrl(d?.url ?? ''); if (n.ok && n.url !== 'about:blank' && this.guardUrlAcl(projId, n.url).allowed) void this.createTab(projId, n.url, { openerTabId: slot.tabId, activate: true }); return { action: 'deny' }; });
    wc.session?.webRequest?.onBeforeRequest?.((d, cb) => { if (d.resourceType && !ACL_RES_TYPES.has(d.resourceType)) { cb({}); return; } cb(this.guardUrlAcl(projId, d.url, true, !d.resourceType || d.resourceType === 'mainFrame').allowed ? {} : { cancel: true }); });
  }
  private createSlot(projId: string | number, openerTabId?: string): TabSlot {
    this.opts?.assertViewRuntime?.();
    const key = this.requirePoolKey(projId), acct = this.activeAccountId!, pool = this.getPool(projId);
    if (pool.tabs.size >= MAX_TABS_PER_PROJECT) {
      let oldest: TabSlot | null = null;
      for (const s of pool.tabs.values()) if (s.tabId !== pool.activeTabId && (!oldest || s.lastUsed < oldest.lastUsed)) oldest = s;
      if (oldest) { pool.tabs.delete(oldest.tabId); this.disposeSlot(oldest, false); }
    }
    const tabId = `tab_${++pool.seq}`, view = this.createView({ webPreferences: createSecureWebPreferences({ partition: BrowserViewHost.partitionForProject(projId, acct) }) });
    if (!this.hostGone()) this.hostWindow.contentView?.addChildView(view);
    view.setVisible(false);
    const slot: TabSlot = { tabId, view, title: '', ...(openerTabId ? { openerTabId } : {}), lastUsed: Date.now(), lastGoodFrame: null, refs: [], onscreen: false, idleTimer: null };
    pool.tabs.set(tabId, slot); if (!pool.activeTabId) pool.activeTabId = tabId;
    this.bindViewEvents(projId, key, slot); return slot;
  }
  private resolveSlot(projId: string | number, tabId?: string, createIfMissing = false): TabSlot | null {
    const k = this.tryPoolKey(projId), pool = k ? this.pools.get(k) : undefined;
    if (pool) { const hit = pool.tabs.get(tabId && pool.tabs.has(tabId) ? tabId : pool.activeTabId) ?? pool.tabs.values().next().value; if (hit) { hit.lastUsed = Date.now(); return hit; } }
    return createIfMissing ? this.createSlot(projId) : null;
  }
  private activateSlot(pool: ProjectPool, next: TabSlot): void {
    const prev = pool.tabs.get(pool.activeTabId);
    if (prev && prev !== next) { prev.onscreen = false; prev.view.setVisible(false); }
    pool.activeTabId = next.tabId; next.lastUsed = Date.now();
    if (pool.lastOnscreenBounds && !this.hostGone()) { next.view.setBounds(pool.lastOnscreenBounds); next.view.setVisible(true); next.onscreen = true; }
  }
  getActiveTabId(projId: string | number, preferred?: string): string { const k = this.tryPoolKey(projId), p = k ? this.pools.get(k) : undefined; return !p || !p.tabs.size ? (preferred || 'tab_1') : (preferred && p.tabs.has(preferred) ? preferred : p.activeTabId); }
  listTabs(projId: string | number): BrowserTabInfo[] {
    const k = this.tryPoolKey(projId), p = k ? this.pools.get(k) : undefined;
    return p ? Array.from(p.tabs.values(), (s) => ({ tabId: s.tabId, url: s.view.webContents.getURL?.() ?? '', title: s.title || s.view.webContents.getTitle?.() || '', active: s.tabId === p.activeTabId, ...(s.openerTabId ? { openerTabId: s.openerTabId } : {}) })) : [];
  }
  async createTab(projId: string | number, rawUrl?: string, opts?: { openerTabId?: string; activate?: boolean }): Promise<BrowserTabInfo> {
    this.opts?.assertViewRuntime?.();
    const pool = this.getPool(projId), slot = this.createSlot(projId, opts?.openerTabId);
    if (opts?.activate !== false) this.activateSlot(pool, slot);
    if (rawUrl?.trim()) await this.navigate(projId, rawUrl, slot.tabId);
    const info: BrowserTabInfo = { tabId: slot.tabId, url: slot.view.webContents.getURL?.() ?? rawUrl ?? '', title: slot.title, active: pool.activeTabId === slot.tabId, ...(slot.openerTabId ? { openerTabId: slot.openerTabId } : {}) };
    this.opts?.onEvent?.({ projId: toPid(projId), kind: 'tab_opened', tabId: slot.tabId, ...(slot.openerTabId ? { openerTabId: slot.openerTabId } : {}), url: info.url, tabs: this.listTabs(projId), activeTabId: pool.activeTabId });
    return info;
  }
  switchTab(projId: string | number, tabId: string): boolean {
    const k = this.tryPoolKey(projId), pool = k ? this.pools.get(k) : undefined, next = pool?.tabs.get(tabId);
    if (!pool || !next) return false;
    this.activateSlot(pool, next); this.emitTabsChanged(projId);
    this.opts?.onEvent?.({ projId: toPid(projId), kind: 'navigate', ...this.navSnapshot(next.view.webContents), tabId: next.tabId });
    return true;
  }
  async closeTab(projId: string | number, tabId: string): Promise<boolean> {
    const k = this.tryPoolKey(projId), pool = k ? this.pools.get(k) : undefined, slot = pool?.tabs.get(tabId);
    if (!pool || !slot) return false;
    pool.tabs.delete(tabId); this.disposeSlot(slot, false);
    if (pool.activeTabId === tabId) {
      const fb = (slot.openerTabId && pool.tabs.get(slot.openerTabId)) || Array.from(pool.tabs.values()).sort((a, b) => b.lastUsed - a.lastUsed)[0];
      pool.activeTabId = fb?.tabId ?? '';
      if (fb) this.activateSlot(pool, fb);
    }
    this.emitTabsChanged(projId); return true;
  }
  async tabsAction(projId: string | number, op: BrowserTabAction, arg?: string): Promise<{ ok: boolean; activeTabId: string; tabs: BrowserTabInfo[] }> {
    if (op === 'new') await this.createTab(projId, arg); else if (op === 'switch' && arg) this.switchTab(projId, arg); else if (op === 'close' && arg) await this.closeTab(projId, arg);
    return { ok: true, activeTabId: this.getActiveTabId(projId), tabs: this.listTabs(projId) };
  }
  getOrCreateView(projId: string | number, tabId?: string): WebContentsViewLike { return this.resolveSlot(projId, tabId, true)!.view; }
  warmViewForCommand(projId: string | number, tabId?: string): WebContentsViewLike {
    const slot = this.resolveSlot(projId, tabId, true)!;
    if (!slot.onscreen && !this.hostGone()) { slot.view.setBounds(OFFSCREEN_PARK_BOUNDS); slot.view.setVisible(true); }
    slot.view.webContents.setBackgroundThrottling?.(false);
    if (slot.idleTimer) clearTimeout(slot.idleTimer);
    slot.idleTimer = setTimeout(() => { slot.idleTimer = null; slot.view.webContents.setBackgroundThrottling?.(true); if (!slot.onscreen) slot.view.setVisible(false); }, WARM_IDLE_RETHROTTLE_MS);
    slot.idleTimer.unref?.(); return slot.view;
  }
  setSnapshotRefs(projId: string | number, tabId: string | undefined, refs: SnapshotRefEntry[]): void { const s = this.resolveSlot(projId, tabId, false); if (s) s.refs = refs; }
  getSnapshotRef(projId: string | number, tabId: string | undefined, ref: string): SnapshotRefEntry | undefined { return this.resolveSlot(projId, tabId, false)?.refs.find((r) => r.ref === ref); }
  focusView(projId: string | number, tabId?: string): void { const s = this.resolveSlot(projId, tabId, false); if (s && !this.hostGone()) s.view.webContents.focus?.(); }
  async navigate(projId: string | number, rawUrl: string, tabId?: string): Promise<BrowserNavResult> {
    if (this.hostGone()) return failRes('HOST_DESTROYED', 'Host window destroyed');
    const norm = normalizeBrowserUrl(rawUrl); if (!norm.ok) return failRes(norm.code, norm.error);
    const acl = this.guardUrlAcl(projId, norm.url, false); if (!acl.allowed) return failRes('ACL_BLOCKED', acl.reason ?? 'ACL blocked');
    const k = this.tryPoolKey(projId); if (k) this.aclBlockedMap.delete(k);
    try { await this.getOrCreateView(projId, tabId).webContents.loadURL(norm.url); return { ok: true, url: norm.url }; }
    catch (err) {
      const code = String((err as { code?: unknown })?.code ?? ''), errno = Number((err as { errno?: unknown })?.errno ?? 0), blocked = k ? this.aclBlockedMap.get(k) : undefined;
      if (blocked && (ACL_ABORT_CODES.has(code) || ACL_ABORT_ERRNOS.has(errno))) return failRes('ACL_BLOCKED', blocked.reason);
      return code === 'ERR_ABORTED' || errno === -3 ? { ok: true, url: norm.url } : failRes(code || 'LOAD_FAILED', errMsg(err));
    }
  }
  async performNavAction(projId: string | number, action: BrowserNavAction, url?: string, tabId?: string): Promise<BrowserNavResult> {
    if (action === 'navigate') return this.navigate(projId, url ?? '', tabId);
    if (this.hostGone()) return failRes('HOST_DESTROYED', 'Host window destroyed');
    const slot = this.resolveSlot(projId, tabId, false); if (!slot) return { ok: true, canGoBack: false, canGoForward: false };
    const k = this.tryPoolKey(projId); if (k) this.aclBlockedMap.delete(k); const wc = slot.view.webContents;
    try {
      if (action === 'back') { if (wc.canGoBack?.()) wc.goBack?.(); } else if (action === 'forward') { if (wc.canGoForward?.()) wc.goForward?.(); } else if (action === 'reload') wc.reload?.(); else if (action === 'stop') wc.stop?.();
      return { ok: true, ...this.navSnapshot(wc) };
    } catch (err) { return failRes('NAV_ACTION_FAILED', errMsg(err)); }
  }
  async sendCdpCommand(projId: string | number, method: string, params?: Record<string, unknown>, tabId?: string): Promise<unknown> {
    if (!ALLOWED_CDP_METHODS.has(method)) throw new Error(`CDP method not in whitelist: ${method}`);
    const view = this.warmViewForCommand(projId, tabId), aclUrl = method === 'Page.navigate' && typeof params?.url === 'string' ? params.url : method === 'Runtime.evaluate' ? (view.webContents.getURL?.() ?? '') : '';
    if (aclUrl) { const c = this.checkUrlAcl(projId, aclUrl); if (!c.allowed) throw Object.assign(new Error(c.reason ?? 'ACL blocked'), { code: 'ACL_BLOCKED' }); }
    const dbg = view.webContents.debugger; if (!dbg) throw new Error('Internal debugger unavailable');
    if (!dbg.isAttached()) dbg.attach('1.3');
    return dbg.sendCommand(method, params ?? {});
  }
  private captureSlot(slot: TabSlot, timeoutMs: number, scaleHalf: boolean): Promise<string | null> {
    return new Promise<string | null>((resolve) => {
      let settled = false; const done = (v: string | null) => { if (!settled) { settled = true; clearTimeout(t); resolve(v); } };
      const t = setTimeout(() => done(slot.lastGoodFrame), timeoutMs); t.unref?.();
      slot.view.webContents.capturePage().then((img) => {
        const sz = img.getSize?.(), out = scaleHalf && sz && sz.width > 0 && img.resize ? img.resize({ width: Math.max(1, Math.round(sz.width * 0.5)) }) : img;
        const url = out.toJPEG ? `data:image/jpeg;base64,${out.toJPEG(70).toString('base64')}` : (out.toDataURL ? out.toDataURL() : null);
        if (url) slot.lastGoodFrame = url; done(url);
      }).catch(() => done(null));
    });
  }
  async captureScreenshot(projId: string | number, tabId?: string, timeoutMs = 1500): Promise<string | null> { this.warmViewForCommand(projId, tabId); const s = this.resolveSlot(projId, tabId, false); return s ? this.captureSlot(s, timeoutMs, false) : null; }
  async captureAndHide(projId: string | number, tabId?: string): Promise<string | null> {
    const slot = this.resolveSlot(projId, tabId, false); if (!slot) return null;
    try { return await this.captureSlot(slot, this.captureTimeoutMs, true); } finally { slot.onscreen = false; slot.view.setVisible(false); }
  }
  showAndSyncBounds(projId: string | number, rect: BoundsRect, tabId?: string): void {
    if (this.hostGone()) return;
    const clamp = (v: unknown) => (Number.isFinite(v) ? Math.max(0, Math.round(v as number)) : 0), b = { x: clamp(rect?.x), y: clamp(rect?.y), width: clamp(rect?.width), height: clamp(rect?.height) }, k = this.tryPoolKey(projId), pool = k ? this.pools.get(k) : undefined;
    if (b.width <= 0 || b.height <= 0) { const s = this.resolveSlot(projId, tabId, false); if (s) { s.onscreen = false; s.view.setVisible(false); } if (pool) pool.lastOnscreenBounds = null; return; }
    const slot = this.resolveSlot(projId, tabId, true)!, p = this.getPool(projId);
    p.lastOnscreenBounds = b; slot.onscreen = true; slot.view.setBounds(b); slot.view.setVisible(true);
  }
  async autofill(projId: string | number, req: AutofillRequest, tabId?: string): Promise<{ filled: number }> {
    const slot = this.resolveSlot(projId, tabId, false), decoder = new TextDecoder(), pairs: Array<[string, string]> = []; let script = '';
    try {
      if (!slot) throw new Error('Project browser view not found');
      const curRaw = slot.view.webContents.getURL();
      if (!isSafeHttpUrl(curRaw) || !isSafeHttpUrl(req.expectedOrigin)) throw new Error('Autofill requires valid http(s) origin');
      const curOrigin = new URL(curRaw).origin, expOrigin = new URL(req.expectedOrigin).origin;
      if (curOrigin !== expOrigin) throw new Error(`Origin mismatch: expected ${expOrigin}, got ${curOrigin}`);
      for (const f of req.fields) pairs.push([f.selector.trim() || 'input[type="password"]', decoder.decode(f.valueBytes)]);
      script = `(()=>{if(window.location.origin!==${JSON.stringify(expOrigin)})return false;let n=0;const iSet=typeof HTMLInputElement!=='undefined'?Object.getOwnPropertyDescriptor(HTMLInputElement.prototype,'value')?.set:undefined;const tSet=typeof HTMLTextAreaElement!=='undefined'?Object.getOwnPropertyDescriptor(HTMLTextAreaElement.prototype,'value')?.set:undefined;for(const [s,v] of ${JSON.stringify(pairs)}){const e=document.querySelector(s);if(!e)continue;e.focus?.();const set=typeof HTMLTextAreaElement!=='undefined'&&e instanceof HTMLTextAreaElement?tSet:(typeof HTMLInputElement!=='undefined'&&e instanceof HTMLInputElement?iSet:undefined);if(set)set.call(e,v);else e.value=v;e.dispatchEvent?.(new Event('input',{bubbles:true}));e.dispatchEvent?.(new Event('change',{bubbles:true}));n++;}return n;})()`;
      const res = await slot.view.webContents.executeJavaScript(script, true);
      if (res === false) throw new Error('Runtime origin mismatch during atomic autofill');
      return { filled: typeof res === 'number' ? res : 0 };
    } finally { pairs.length = 0; script = ''; for (const f of req.fields) zeroizeBytes(f.valueBytes); }
  }
  async destroyProjectView(projId: string | number): Promise<void> {
    const key = this.tryPoolKey(projId), pool = key ? this.pools.get(key) : undefined; if (!key || !pool) return;
    this.pools.delete(key); this.aclBlockedMap.delete(key);
    const slots = Array.from(pool.tabs.values()); for (let i = 0; i < slots.length; i++) this.disposeSlot(slots[i]!, i === 0);
  }
  disposeAllPools(clearStorage = false): void {
    for (const pool of this.pools.values()) { const slots = Array.from(pool.tabs.values()); for (let i = 0; i < slots.length; i++) this.disposeSlot(slots[i]!, clearStorage && i === 0); }
    this.pools.clear(); this.aclMap.clear(); this.aclBlockedMap.clear(); this.activeAccountId = null;
  }
  destroyAccountViews(accountId: string, clearStorage = false): string[] {
    const clean = sanitizeId(accountId); if (!clean) return [];
    const prefix = `${clean}:`, partitions: string[] = [];
    for (const [key, pool] of Array.from(this.pools.entries())) {
      if (!key.startsWith(prefix)) continue;
      this.pools.delete(key); this.aclMap.delete(key); this.aclBlockedMap.delete(key);
      const proj = key.slice(prefix.length); if (sanitizeId(proj)) partitions.push(BrowserViewHost.partitionForProject(proj, clean));
      const slots = Array.from(pool.tabs.values()); for (let i = 0; i < slots.length; i++) this.disposeSlot(slots[i]!, clearStorage && i === 0);
    }
    if (this.activeAccountId === clean) this.activeAccountId = null;
    return partitions;
  }
  async tombstoneAndWipeAccount(accountId: string, userDataDir: string, sessionResolver?: PartitionSessionResolver): Promise<string[]> {
    const clean = sanitizeId(accountId); if (!clean) throw new Error('Invalid accountId for tombstone wipe');
    const allParts = Array.from(new Set([...this.destroyAccountViews(clean, false), ...discoverAccountPartitions(userDataDir, clean).partitions]));
    writePendingPartitionWipesAtomic(userDataDir, [...readPendingPartitionWipes(userDataDir).filter((e) => e.accountId !== clean), { accountId: clean, partitions: allParts, createdAtMs: Date.now() }]);
    const wiped = await wipeAccountPartitionsNow(userDataDir, clean, allParts, sessionResolver);
    writePendingPartitionWipesAtomic(userDataDir, readPendingPartitionWipes(userDataDir).filter((e) => e.accountId !== clean));
    return wiped;
  }
  static async reconcilePendingPartitionWipes(userDataDir: string, extraAccountIds: readonly string[] = [], sessionResolver?: PartitionSessionResolver): Promise<{ wipedAccounts: string[]; failedAccounts: string[] }> {
    const map = new Map<string, PendingPartitionWipeEntry>(readPendingPartitionWipes(userDataDir).map((e) => [e.accountId, e])); let dirty = false;
    for (const rawId of extraAccountIds) {
      const clean = sanitizeId(rawId); if (!clean) continue;
      const prev = map.get(clean), merged = Array.from(new Set([...(prev?.partitions ?? []), ...discoverAccountPartitions(userDataDir, clean).partitions]));
      if (!prev || merged.length !== prev.partitions.length) { map.set(clean, { accountId: clean, partitions: merged, createdAtMs: prev?.createdAtMs ?? Date.now() }); dirty = true; }
    }
    if (!map.size) return { wipedAccounts: [], failedAccounts: [] };
    if (dirty) writePendingPartitionWipesAtomic(userDataDir, Array.from(map.values()));
    const wipedAccounts: string[] = [], failedAccounts: string[] = [], remaining: PendingPartitionWipeEntry[] = [];
    for (const entry of map.values()) { try { await wipeAccountPartitionsNow(userDataDir, entry.accountId, entry.partitions, sessionResolver); wipedAccounts.push(entry.accountId); } catch { failedAccounts.push(entry.accountId); remaining.push(entry); } }
    writePendingPartitionWipesAtomic(userDataDir, remaining); return { wipedAccounts, failedAccounts };
  }
}

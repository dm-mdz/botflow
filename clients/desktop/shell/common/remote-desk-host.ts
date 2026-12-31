import { createHash, timingSafeEqual } from 'node:crypto';
import { spawn, type ChildProcess } from 'node:child_process';
import fs from 'node:fs';
import path from 'node:path';
import { terminateChild, type CoreChildLike } from './core-supervisor.js';
import { errMsg, type BoundsRect, type BrowserWindowLike } from './index.js';
export const AFAR_VIEWER_UNAVAILABLE_CODE = 'BF_AFAR_VIEWER_UNAVAILABLE';
export type RemoteDeskPresentationMode = 'mini_centered' | 'fullscreen';
export type RemoteDeskInputMode = 'human_exclusive' | 'shared_yield' | 'view_only';
export type RemoteDeskRole = 'primary' | 'follower';
export interface RemoteDeskOpResult { ok: boolean; code?: string; reason?: string; error?: string; }
export type SpawnViewerFn = (cmd: string, args: string[], opts: { stdio: ['pipe', 'pipe', 'pipe']; windowsHide: true }) => CoreChildLike;
export type RemoteDeskBoundsRect = BoundsRect & { readonly visible?: boolean };
type ContentBoundsWin = BrowserWindowLike & { getContentBounds?: () => BoundsRect };
export interface RemoteDeskHostOptions {
  readonly resourcesDir: string; readonly platform?: NodeJS.Platform; readonly role?: RemoteDeskRole; readonly manifestFile?: string; readonly shutdownTimeoutMs?: number; readonly spawnFn?: SpawnViewerFn;
  readonly onMetrics?: (m: Record<string, unknown>) => void; readonly onFatalError?: (err: { code: string; message: string }) => void; readonly onReady?: (info: Record<string, unknown>) => void; readonly onState?: (state: Record<string, unknown>) => void;
  readonly onPresentationRequested?: (mode: RemoteDeskPresentationMode, raw: Record<string, unknown>) => void; readonly onDisplaySetRequested?: (req: Record<string, unknown>) => void; readonly onExitRequested?: (reason: string, raw: Record<string, unknown>) => void;
}
export interface ViewerVerifyResult { readonly ok: boolean; readonly binaryPath: string; readonly sha256?: string; readonly code?: string; readonly reason?: string; }
const VALID_MODES = new Set<string>(['mini_centered', 'fullscreen']);
const VALID_INPUTS = new Set<string>(['human_exclusive', 'shared_yield', 'view_only']);
const TICKET_ALIASES: Record<string, string> = { sessionId: 'session_id', masterKeyB64: 'master_key_b64', hostAddrs: 'host_addrs', videoPort: 'video_port', inputPort: 'input_port', audioPort: 'audio_port', noCursor: 'no_cursor', audioDown: 'audio_down', audioUp: 'audio_up', audioUpAvailable: 'audio_up_available', inputMode: 'input_mode', transportMode: 'transport_mode', hostDeviceId: 'host_device_id', hostOs: 'host_os', deviceName: 'device_name', hostName: 'device_name', ticketExpiresAtMs: 'ticket_expires_at_ms', ticketTtlMs: 'ticket_ttl_ms', displayId: 'display_id', viewProfile: 'view_profile', clipboardSync: 'clipboard_sync', skipClipboardSync: 'skip_clipboard_sync', hybridRelay: 'hybrid_relay', relaySubtype: 'relay_subtype', nativeTouch: 'native_touch', supportsVirtualDisplay: 'supports_virtual_display', useChineseUI: 'use_chinese_ui' };
const METRIC_ALIASES: Record<string, string> = { fps: 'decodeFps', rtt_ms: 'rttMs', fec_recovered: 'fecRecovered', dropped_frames: 'droppedFrames', rx_pkts: 'rxPkts', aead_err: 'aeadErr' };
const mapKeys = (src: Record<string, unknown>, map: Record<string, string>, out: Record<string, unknown> = { ...src }): Record<string, unknown> => {
  for (const [k, v] of Object.entries(map)) if (out[v] === undefined && out[k] !== undefined) out[v] = out[k];
  return out;
};
const normMetrics = (raw: Record<string, unknown>): Record<string, unknown> => mapKeys(raw, METRIC_ALIASES, { ...raw, ...(raw.packetLossPct === undefined && typeof raw.loss_permille === 'number' ? { packetLossPct: raw.loss_permille / 10 } : {}) });
const failUnavailable = (reason: string): RemoteDeskOpResult => ({ ok: false, code: AFAR_VIEWER_UNAVAILABLE_CODE, reason, error: reason });
const clampRectInt = (v: unknown, min = 0, max = 16384): number => (Number.isFinite(v) ? Math.min(max, Math.max(min, Math.round(v as number))) : min);
const clampBounds = (rect: RemoteDeskBoundsRect, minSize = 0): RemoteDeskBoundsRect => ({ x: clampRectInt(rect?.x, -16384, 16384), y: clampRectInt(rect?.y, -16384, 16384), width: clampRectInt(rect?.width, minSize, 16384), height: clampRectInt(rect?.height, minSize, 16384), ...(typeof rect?.visible === 'boolean' ? { visible: rect.visible } : {}) });
export function drainNdjsonLines(prev: string, chunk: Buffer | string, onObj: (obj: Record<string, unknown>) => void, maxBuf = 65_536): string {
  let buf = (prev + String(chunk)).slice(-maxBuf);
  for (let i = buf.indexOf('\n'); i >= 0; i = buf.indexOf('\n')) {
    const line = buf.slice(0, i).trim(); buf = buf.slice(i + 1);
    if (!line) continue;
    try { const parsed = JSON.parse(line); if (parsed && typeof parsed === 'object') onObj(parsed as Record<string, unknown>); } catch { /* ignore non-JSON lines */ }
  }
  return buf;
}
export function resolveAfarViewerBinary(resourcesDir: string, platform: NodeJS.Platform = process.platform): { binaryPath: string; manifestKeys: string[] } {
  if (platform === 'darwin') {
    const appHelper = path.resolve(resourcesDir, '..', 'Helpers', 'afar-viewer'), fallback = path.join(resourcesDir, 'Helpers', 'afar-viewer');
    return { binaryPath: fs.existsSync(appHelper) ? appHelper : (fs.existsSync(fallback) ? fallback : appHelper), manifestKeys: ['Contents/Helpers/afar-viewer', 'Helpers/afar-viewer', 'afar-viewer'] };
  }
  const name = platform === 'win32' ? 'afar-viewer.exe' : 'afar-viewer';
  return { binaryPath: path.join(resourcesDir, 'bin', name), manifestKeys: [`resources/bin/${name}`, `bin/${name}`, name] };
}
function lookupManifestHash(manifest: Record<string, unknown>, keys: readonly string[]): string | null {
  const norm = (s: string) => s.replace(/\\/g, '/').replace(/^(?:[^/]+\.app\/)?/i, '').toLowerCase();
  const keySet = new Set(keys.map(norm));
  const check = (k: string, raw: unknown): string | null => { const p = norm(k); if (!keySet.has(p) && !keySet.has(path.posix.basename(p))) return null; const h = String(raw ?? '').trim(); return /^[0-9a-f]{64}$/i.test(h) ? h.toLowerCase() : null; };
  if (manifest.files && typeof manifest.files === 'object' && !Array.isArray(manifest.files)) for (const [k, v] of Object.entries(manifest.files as Record<string, unknown>)) { const hit = check(k, typeof v === 'string' ? v : (v as { sha256?: unknown } | null)?.sha256); if (hit) return hit; }
  if (Array.isArray(manifest.required_entries)) for (const e of manifest.required_entries) { if (!e || typeof e !== 'object') continue; const r = e as { path?: unknown; sha256?: unknown }, hit = check(String(r.path ?? ''), r.sha256); if (hit) return hit; }
  return null;
}
export function verifyAfarViewerBinary(resourcesDir: string, platform: NodeJS.Platform = process.platform, manifestFile = 'release-manifest.json'): ViewerVerifyResult {
  const { binaryPath, manifestKeys } = resolveAfarViewerBinary(resourcesDir, platform);
  try { if (!fs.statSync(binaryPath).isFile()) return { ok: false, binaryPath, code: AFAR_VIEWER_UNAVAILABLE_CODE, reason: `afar-viewer is not a regular file: ${binaryPath}` }; if (platform !== 'win32') fs.accessSync(binaryPath, fs.constants.X_OK); } catch { return { ok: false, binaryPath, code: AFAR_VIEWER_UNAVAILABLE_CODE, reason: `afar-viewer missing or not executable: ${binaryPath}` }; }
  let expected: string | null = null;
  try { expected = lookupManifestHash(JSON.parse(fs.readFileSync(path.join(resourcesDir, manifestFile), 'utf8').replace(/^\uFEFF/, '')) as Record<string, unknown>, manifestKeys); } catch { return { ok: false, binaryPath, code: AFAR_VIEWER_UNAVAILABLE_CODE, reason: `release-manifest.json missing or unreadable: ${path.join(resourcesDir, manifestFile)}` }; }
  if (!expected) return { ok: false, binaryPath, code: AFAR_VIEWER_UNAVAILABLE_CODE, reason: 'afar-viewer SHA-256 entry missing in release-manifest.json' };
  const actual = createHash('sha256').update(fs.readFileSync(binaryPath)).digest('hex').toLowerCase();
  return timingSafeEqual(Buffer.from(actual, 'utf8'), Buffer.from(expected, 'utf8')) ? { ok: true, binaryPath, sha256: actual } : { ok: false, binaryPath, sha256: actual, code: AFAR_VIEWER_UNAVAILABLE_CODE, reason: 'afar-viewer SHA-256 mismatch' };
}
export class RemoteDeskHost {
  private child: CoreChildLike | null = null; private closing = false; private stdoutBuf = '';
  private presentationMode: RemoteDeskPresentationMode = 'mini_centered';
  private boundWin: ContentBoundsWin | null = null; private lastClientRect: RemoteDeskBoundsRect | null = null;
  constructor(private readonly opts: RemoteDeskHostOptions) {}
  get isActive(): boolean { return this.child !== null; }
  get currentPresentationMode(): RemoteDeskPresentationMode { return this.presentationMode; }
  bindWindow(win: BrowserWindowLike): void {
    this.boundWin = win as ContentBoundsWin;
    const sync = (vis?: boolean) => { if (this.child && this.lastClientRect && this.presentationMode === 'mini_centered') this.writeControlLine({ op: 'bounds', rect: this.toScreenRect(this.lastClientRect, vis) }); };
    for (const [ev, vis] of [['move'], ['resize'], ['minimize', false], ['hide', false], ['restore', true], ['show', true]] as const) win.on(ev, () => sync(vis));
  }
  private toScreenRect(rect: RemoteDeskBoundsRect, visOverride?: boolean, minSize = 0): RemoteDeskBoundsRect {
    if (!this.boundWin) return clampBounds(rect, minSize);
    const wb = this.boundWin.getContentBounds?.() ?? this.boundWin.getBounds?.();
    const ox = wb && Number.isFinite(wb.x) ? Math.round(wb.x) : 0, oy = wb && Number.isFinite(wb.y) ? Math.round(wb.y) : 0;
    const visible = visOverride ?? rect.visible ?? (!this.boundWin.isMinimized() && (this.boundWin.isVisible ? this.boundWin.isVisible() : true));
    return clampBounds({ x: ox + Math.round(rect.x), y: oy + Math.round(rect.y), width: rect.width, height: rect.height, visible }, minSize);
  }
  private writeControlLine(payload: Record<string, unknown>, sensitive = false): boolean {
    if (!this.child?.stdin) return false;
    const raw = Buffer.from(`${JSON.stringify(payload)}\n`, 'utf8');
    try { this.child.stdin.write(raw.toString('utf8')); return true; }
    catch { return false; } finally { if (sensitive) raw.fill(0); }
  }
  async openSession(ticket: Record<string, unknown>, rect: RemoteDeskBoundsRect, parentHandle?: string): Promise<RemoteDeskOpResult> {
    if (this.child) await this.closeSession('superseded');
    const ver = verifyAfarViewerBinary(this.opts.resourcesDir, this.opts.platform ?? process.platform, this.opts.manifestFile);
    if (!ver.ok) return failUnavailable(ver.reason ?? 'afar-viewer unavailable');
    this.presentationMode = typeof ticket.presentation === 'string' && VALID_MODES.has(ticket.presentation) ? (ticket.presentation as RemoteDeskPresentationMode) : ((ticket.viewProfile ?? ticket.view_profile) === 'full' ? 'fullscreen' : 'mini_centered');
    this.lastClientRect = rect;
    const b = this.toScreenRect(rect, undefined, 1), pHandle = parentHandle ?? this.boundWin?.getNativeWindowHandle?.()?.toString('hex');
    const args = ['--botflow-embed', '--role', this.opts.role ?? 'primary', '--presentation', this.presentationMode, '--x', String(b.x), '--y', String(b.y), '--width', String(b.width), '--height', String(b.height)];
    const secretVals = [ticket.master_key_b64, ticket.masterKeyB64, ticket.ticket_token, ticket.token].filter((v): v is string => typeof v === 'string' && v.length > 0);
    if (secretVals.some((s) => args.some((a) => a.includes(s)))) return failUnavailable('Security violation: ticket secret in argv');
    const spawner: SpawnViewerFn = this.opts.spawnFn ?? ((c, a, o) => spawn(c, a, o) as ChildProcess);
    let child: CoreChildLike;
    try { child = spawner(ver.binaryPath, args, { stdio: ['pipe', 'pipe', 'pipe'], windowsHide: true }); }
    catch (err) { return failUnavailable(`afar-viewer spawn failed: ${errMsg(err)}`); }
    this.child = child; this.closing = false; this.stdoutBuf = '';
    child.stdout?.on('data', (c) => { this.stdoutBuf = drainNdjsonLines(this.stdoutBuf, c, (msg) => this.handleStdoutEvent(msg)); });
    child.stdout?.resume?.(); child.stderr?.on('data', () => undefined); child.stderr?.resume?.();
    child.on('exit', (code) => { const wasClosing = this.closing; if (this.child === child) this.child = null; if (!wasClosing && code !== 0) this.opts.onFatalError?.({ code: AFAR_VIEWER_UNAVAILABLE_CODE, message: `afar-viewer exited with code ${String(code)}` }); });
    const normTicket = mapKeys(ticket, TICKET_ALIASES), openPayload: Record<string, unknown> = { op: 'open', ticket: normTicket, rect: b, presentation: this.presentationMode, ...(pHandle ? { parent_handle: pHandle } : {}) };
    let wrote = false;
    try { wrote = this.writeControlLine(openPayload, true); } finally { normTicket.master_key_b64 = ''; normTicket.masterKeyB64 = ''; }
    if (!wrote) { await this.closeSession('stdin_write_failed'); return failUnavailable('afar-viewer stdin pipe unavailable'); }
    return { ok: true };
  }
  private handleStdoutEvent(msg: Record<string, unknown>): void {
    const t = String(msg.type ?? '');
    if (t === 'metrics' && msg.metrics && typeof msg.metrics === 'object') this.opts.onMetrics?.(normMetrics(msg.metrics as Record<string, unknown>));
    else if (t === 'fatal_error') this.opts.onFatalError?.({ code: String(msg.code || AFAR_VIEWER_UNAVAILABLE_CODE), message: String(msg.message || 'afar-viewer fatal error') });
    else if (t === 'ready') this.opts.onReady?.(msg);
    else if (t === 'state') this.opts.onState?.(msg);
    else if (t === 'display_set_requested') this.opts.onDisplaySetRequested?.(msg);
    else if (t === 'exit_requested') this.opts.onExitRequested?.(String(msg.reason || 'unknown'), msg);
    else if (t === 'presentation_requested' && VALID_MODES.has(String(msg.mode ?? ''))) { this.presentationMode = msg.mode as RemoteDeskPresentationMode; this.opts.onPresentationRequested?.(this.presentationMode, msg); }
  }
  async setPresentationMode(mode: RemoteDeskPresentationMode): Promise<RemoteDeskOpResult> { if (!VALID_MODES.has(mode)) return { ok: false, error: `Invalid presentation mode: ${String(mode)}` }; this.presentationMode = mode; if (this.child) this.writeControlLine({ op: 'presentation', mode }); return { ok: true }; }
  async updateBounds(rect: RemoteDeskBoundsRect): Promise<void> { this.lastClientRect = rect; if (this.child) this.writeControlLine({ op: 'bounds', rect: this.toScreenRect(rect) }); }
  async setInputMode(mode: RemoteDeskInputMode): Promise<RemoteDeskOpResult> { if (!VALID_INPUTS.has(mode)) return { ok: false, error: `Invalid input mode: ${String(mode)}` }; if (this.child) this.writeControlLine({ op: 'input_mode', mode }); return { ok: true }; }
  async setAudio(opts: { audioDown: boolean; audioUp: boolean }): Promise<RemoteDeskOpResult> { if (this.child) this.writeControlLine({ op: 'audio', audioDown: Boolean(opts?.audioDown), audioUp: Boolean(opts?.audioUp) }); return { ok: true }; }
  async sendReleaseAll(): Promise<RemoteDeskOpResult> { if (this.child) this.writeControlLine({ op: 'release_all' }); return { ok: true }; }
  async closeSession(reason = 'user_close'): Promise<RemoteDeskOpResult> {
    this.lastClientRect = null; const active = this.child; if (!active) return { ok: true };
    this.closing = true; this.writeControlLine({ op: 'close', reason });
    await terminateChild(active, this.opts.shutdownTimeoutMs ?? 1500, true);
    if (this.child === active) this.child = null;
    this.closing = false; return { ok: true };
  }
  dispose(): Promise<RemoteDeskOpResult> { return this.closeSession('app_quit'); }
}

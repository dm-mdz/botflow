import { randomBytes } from 'node:crypto';
import { spawn, type ChildProcess } from 'node:child_process';
import fs from 'node:fs';
import net from 'node:net';
import path from 'node:path';
import { CTRL_CHAR_RE } from './index.js';
import { PLUGIN_SHUTDOWN_TIMEOUT_MS, terminateChild, type CoreChildLike } from './core-supervisor.js';
import { delayUnref, isDir, readDaoServeToken, resolveDaoRuntime } from './dao-runtime.js';

export { readDaoServeToken, resolveDaoRuntime } from './dao-runtime.js';

export const PLUGIN_PROTOCOL = 'bfplugin', PLUGIN_TOKEN_ENV = 'BOTFLOW_PLUGIN_AUTH_TOKEN';
export const LOCKED_PLUGIN_CSP = "default-src 'self'; script-src 'self'; style-src 'self'; img-src 'self' data: blob:; object-src 'none'; frame-ancestors file: botflow://app http://127.0.0.1:* http://localhost:*; base-uri 'none'; connect-src http://127.0.0.1:* ws://127.0.0.1:*";
export type PluginMode = 'loopback' | 'static';
export type PluginPortMode = 'dynamic' | 'fixed';
export interface PluginRuntimeSpec { readonly command: string; readonly args?: readonly string[]; readonly cwd?: string; }
export interface PluginManifest {
  readonly schemaVersion?: number; readonly id: string; readonly name: string; readonly version: string; readonly description?: string; readonly icon?: string;
  readonly mode?: PluginMode; readonly healthPath?: string; readonly portMode?: PluginPortMode; readonly permissions?: readonly string[]; readonly runtime?: PluginRuntimeSpec;
  readonly rootDir: string; readonly entry: string; readonly trusted: boolean; readonly enabled?: boolean; readonly allowedOrigins?: readonly string[]; readonly csp?: string;
  readonly loopbackCommand?: string; readonly loopbackArgs?: readonly string[]; readonly loopbackPort?: number; readonly loopbackCwd?: string;
}
export interface PluginListEntry {
  readonly id: string; readonly name: string; readonly version: string; readonly description: string; readonly entry: string; readonly trusted: boolean;
  readonly mode: PluginMode; readonly hasCommand: boolean; readonly origin: string; readonly entryUrl: string; readonly enabled: boolean; readonly healthPath?: string;
  readonly portMode?: PluginPortMode; readonly icon?: string; readonly permissions?: readonly string[]; readonly allowedOrigins?: readonly string[]; readonly loopbackPort?: number;
}
export interface PluginProtocolResponse { readonly statusCode: number; readonly headers: Record<string, string>; readonly filePath?: string; readonly error?: string; }
export interface PluginLoopbackResult { readonly pid?: number; readonly port?: number; readonly reused?: boolean; readonly origin?: string; readonly entryUrl?: string; }
export type SpawnPluginFn = (cmd: string, args: string[], opts: { env: NodeJS.ProcessEnv; cwd: string; stdio?: ['pipe', 'ignore', 'ignore'] }) => CoreChildLike;
export type HealthCheckFn = (url: string) => Promise<boolean>;
export interface PluginHostOptions { readonly spawnFn?: SpawnPluginFn; readonly realpathFn?: (p: string) => string; readonly reservedPorts?: Iterable<number>; readonly healthCheckFn?: HealthCheckFn; readonly allocPortFn?: () => Promise<number>; readonly readyTimeoutMs?: number; readonly readyIntervalMs?: number; readonly daoHomeDir?: string; readonly tokenWaitMs?: number; }

const SAFE_PLUGIN_ID_RE = /^[a-z0-9][a-z0-9._-]{0,63}$/;
const UNSAFE_CSP_RE = /unsafe-eval|unsafe-inline|\s\*(?:[\s;]|$)|data:|blob:|default-src|object-src|frame-ancestors/i;
const PLUGIN_MIME: Record<string, string> = { '.html': 'text/html; charset=utf-8', '.htm': 'text/html; charset=utf-8', '.js': 'text/javascript; charset=utf-8', '.mjs': 'text/javascript; charset=utf-8', '.css': 'text/css; charset=utf-8', '.json': 'application/json; charset=utf-8', '.svg': 'image/svg+xml', '.png': 'image/png', '.jpg': 'image/jpeg', '.jpeg': 'image/jpeg', '.webp': 'image/webp', '.gif': 'image/gif', '.ico': 'image/x-icon', '.woff2': 'font/woff2' };
const withinDir = (child: string, root: string): boolean => child === root || child.startsWith(root + path.sep);
const protoErr = (statusCode: number, error: string): PluginProtocolResponse => ({ statusCode, headers: {}, error });
const parseSafeUrl = (raw?: string): URL | null => {
  if (!raw || CTRL_CHAR_RE.test(raw)) return null;
  try { const u = new URL(raw); return !u.protocol || !u.host || u.username || u.password ? null : u; } catch { return null; }
};
const normalizeOrigin = (raw?: string): string | null => {
  const u = parseSafeUrl(raw);
  return !u || u.search || u.hash || (u.pathname && u.pathname !== '/') ? null : `${u.protocol}//${u.host}`;
};
function parseHttpEntry(raw: string): { origin: string; entryUrl: string; port?: number } | null {
  const u = /^https?:\/\//i.test(raw) ? parseSafeUrl(raw) : null;
  if (!u || (u.protocol !== 'http:' && u.protocol !== 'https:')) return null;
  return { origin: `${u.protocol}//${u.host}`, entryUrl: u.toString().replace(/\/$/, ''), ...(u.port ? { port: Number(u.port) } : {}) };
}
function buildTarget(m: PluginManifest, portOverride?: number): { port?: number; origin: string; entryUrl: string } {
  const http = parseHttpEntry(m.entry), port = portOverride ?? m.loopbackPort ?? http?.port;
  if (http) {
    if (port && port !== http.port) { const u = new URL(m.entry); u.port = String(port); return { port, origin: `${u.protocol}//${u.host}`, entryUrl: u.toString().replace(/\/$/, '') }; }
    return { ...(port ? { port } : {}), origin: http.origin, entryUrl: http.entryUrl };
  }
  const origin = port ? `http://127.0.0.1:${port}` : `${PLUGIN_PROTOCOL}://${m.id}`;
  return { ...(port ? { port } : {}), origin, entryUrl: `${origin}/${m.entry.replace(/^\/+/, '') || 'index.html'}` };
}
const formatSpawnError = (err: unknown, cmd: string, pluginId: string): Error => {
  const name = path.basename(cmd) || 'plugin';
  return new Error((err as { code?: string })?.code === 'ENOENT' ? `未检测到本机插件命令（${name}），请先安装 ${name} CLI 后重试` : `Plugin loopback failed to start: ${pluginId}`);
};
export const getPluginMimeType = (filePath: string): string => PLUGIN_MIME[path.extname(filePath).toLowerCase()] ?? 'application/octet-stream';
export function createPluginProtocolHandler(host: PluginHost): (request: Request) => Promise<Response> {
  const txtHdr = { 'Content-Type': 'text/plain; charset=utf-8', 'X-Content-Type-Options': 'nosniff' };
  return async (request: Request): Promise<Response> => {
    const method = (request.method || 'GET').toUpperCase();
    if (method !== 'GET' && method !== 'HEAD') return new Response('Method Not Allowed', { status: 405, headers: txtHdr });
    const res = host.resolveProtocolRequest(request.url, request.headers?.get?.('origin') ?? undefined);
    if (res.statusCode !== 200 || !res.filePath) return new Response(res.error ?? 'Forbidden', { status: res.statusCode, headers: { ...txtHdr, ...res.headers } });
    try { return new Response(method === 'HEAD' ? null : await fs.promises.readFile(res.filePath), { status: 200, headers: { ...res.headers, 'Content-Type': getPluginMimeType(res.filePath), 'Cache-Control': 'no-store' } }); }
    catch { return new Response('Plugin asset unreadable', { status: 404, headers: txtHdr }); }
  };
}
export class PluginHost {
  private readonly manifests = new Map<string, PluginManifest>(); private readonly enabledIds = new Set<string>();
  private readonly procs = new Map<string, CoreChildLike>(); private readonly liveTargets = new Map<string, { port?: number; origin: string; entryUrl: string }>();
  private readonly subframeTokens = new Map<string, { origin: string; token: string }>(); private readonly spawnErrs = new WeakMap<CoreChildLike, unknown>();
  private readonly reservedPorts = new Set<number>(); private readonly cfg: PluginHostOptions;
  private activeProjectDir: string | null = null; private bindEpoch = 0;
  constructor(spawnOrOpts?: SpawnPluginFn | PluginHostOptions, realpathFn: (p: string) => string = fs.realpathSync, reservedPorts?: Iterable<number>) {
    this.cfg = typeof spawnOrOpts === 'object' && spawnOrOpts !== null ? { realpathFn, ...spawnOrOpts } : { spawnFn: spawnOrOpts, realpathFn };
    this.addReservedPorts(this.cfg.reservedPorts ?? reservedPorts ?? []);
  }
  addReservedPorts(ports: Iterable<number>): void { for (const p of ports) if (Number.isInteger(p) && p > 0) this.reservedPorts.add(p); }
  getActiveProject(): { projectDir: string | null; epoch: number } { return { projectDir: this.activeProjectDir, epoch: this.bindEpoch }; }
  setActiveProject(projectDir: string | null): { projectDir: string | null; epoch: number } {
    this.bindEpoch += 1;
    const r = typeof projectDir === 'string' && projectDir.trim() ? path.resolve(projectDir.trim()) : '';
    this.activeProjectDir = r && isDir(r) ? r : null;
    return this.getActiveProject();
  }
  getSubframeAuthToken(origin: string): string | null {
    const norm = normalizeOrigin(origin);
    if (!norm) return null;
    for (const [id, entry] of this.subframeTokens.entries()) if (this.enabledIds.has(id) && entry.origin === norm) return entry.token;
    return null;
  }
  private async refreshDaoToken(pluginId: string, m: PluginManifest, target?: { port?: number; origin: string }): Promise<void> {
    const isDao = pluginId.startsWith('dao-') || (Boolean(m.loopbackCommand) && path.basename(m.loopbackCommand!, '.exe') === 'dao');
    const norm = target?.origin.startsWith('http') ? normalizeOrigin(target.origin) : null;
    if (!isDao || !target?.port || !norm) return;
    const tok = await readDaoServeToken(target.port, this.cfg.daoHomeDir, this.cfg.tokenWaitMs ?? 3000);
    if (tok && this.enabledIds.has(pluginId)) this.subframeTokens.set(pluginId, { origin: norm, token: tok }); else this.subframeTokens.delete(pluginId);
  }
  private clearRuntimeState(pluginId: string): void { this.procs.delete(pluginId); this.liveTargets.delete(pluginId); this.subframeTokens.delete(pluginId); }
  registerManifest(manifest: PluginManifest): void {
    if (!manifest.trusted) throw new Error(`Untrusted plugin rejected: ${manifest.id}`);
    if (!SAFE_PLUGIN_ID_RE.test(manifest.id)) throw new Error('Invalid plugin id');
    if (manifest.csp && UNSAFE_CSP_RE.test(manifest.csp)) throw new Error(`Unsafe plugin CSP override rejected: ${manifest.id}`);
    const rootDir = path.resolve(manifest.rootDir), cmd = manifest.loopbackCommand || manifest.runtime?.command, args = manifest.loopbackArgs ?? manifest.runtime?.args;
    const cwdRel = manifest.loopbackCwd ?? manifest.runtime?.cwd, cwdFull = cwdRel ? path.resolve(rootDir, cwdRel) : rootDir;
    if (!withinDir(cwdFull, rootDir)) throw new Error(`Plugin runtime cwd escapes rootDir: ${manifest.id}`);
    const http = parseHttpEntry(manifest.entry);
    if (/^https?:\/\//i.test(manifest.entry) && !http) throw new Error(`Invalid plugin loopback entry URL: ${manifest.id}`);
    const mode: PluginMode = manifest.mode === 'loopback' || Boolean(http || cmd || manifest.loopbackPort) ? 'loopback' : 'static';
    if (!http && !withinDir(path.resolve(rootDir, manifest.entry), rootDir)) throw new Error(`Plugin entry escapes rootDir: ${manifest.id}`);
    const loopbackPort = manifest.loopbackPort ?? http?.port;
    if (loopbackPort && this.reservedPorts.has(loopbackPort)) throw new Error(`Plugin loopback port conflicts with core: ${manifest.id}`);
    this.manifests.set(manifest.id, { ...manifest, rootDir, mode, ...(cmd ? { loopbackCommand: cmd } : {}), ...(args ? { loopbackArgs: args } : {}), ...(cwdRel ? { loopbackCwd: cwdFull } : {}), ...(loopbackPort ? { loopbackPort } : {}) });
    if (manifest.enabled !== false) this.enabledIds.add(manifest.id);
  }
  listPlugins(): PluginListEntry[] {
    return Array.from(this.manifests.values(), (m) => {
      const t = this.liveTargets.get(m.id) ?? buildTarget(m);
      return { id: m.id, name: m.name, version: m.version, description: m.description ?? '', entry: m.entry, trusted: m.trusted, mode: m.mode ?? 'static', hasCommand: Boolean(m.loopbackCommand), origin: t.origin, entryUrl: t.entryUrl, enabled: this.enabledIds.has(m.id), ...(m.healthPath ? { healthPath: m.healthPath } : {}), ...(m.portMode ? { portMode: m.portMode } : {}), ...(m.icon ? { icon: m.icon } : {}), ...(m.permissions ? { permissions: m.permissions } : {}), ...(m.allowedOrigins ? { allowedOrigins: m.allowedOrigins } : {}), ...(t.port ? { loopbackPort: t.port } : {}) };
    });
  }
  getEnabledMap(): Record<string, boolean> { return Object.fromEntries(Array.from(this.manifests.keys(), (id) => [id, this.enabledIds.has(id)])); }
  setEnabled(pluginId: string, enabled: boolean, shutdownTimeoutMs = PLUGIN_SHUTDOWN_TIMEOUT_MS): { ok: boolean; error?: string } {
    if (!this.manifests.has(pluginId)) return { ok: false, error: `Plugin not found: ${SAFE_PLUGIN_ID_RE.test(pluginId) ? pluginId : 'invalid'}` };
    if (enabled) { this.enabledIds.add(pluginId); return { ok: true }; }
    this.enabledIds.delete(pluginId); const child = this.procs.get(pluginId); this.clearRuntimeState(pluginId);
    if (child) void this.killChildWithTimeout(child, shutdownTimeoutMs);
    return { ok: true };
  }
  resolveProtocolRequest(rawUrl: string, requestOrigin?: string): PluginProtocolResponse {
    if (CTRL_CHAR_RE.test(rawUrl)) return protoErr(400, 'Invalid control character in plugin URL');
    let parsed: URL;
    try { parsed = new URL(rawUrl); } catch { return protoErr(400, 'Malformed bfplugin URL'); }
    if (rawUrl.includes('#') || Boolean(parsed.hash)) return protoErr(400, 'URL fragment not allowed in plugin URL');
    if (parsed.protocol !== `${PLUGIN_PROTOCOL}:`) return protoErr(400, 'Unsupported protocol');
    const manifest = this.manifests.get(parsed.hostname);
    if (!manifest) return protoErr(404, 'Plugin not found');
    if (!this.enabledIds.has(manifest.id)) return protoErr(403, 'Plugin disabled');
    if (manifest.allowedOrigins?.length) { const reqNorm = normalizeOrigin(requestOrigin); if (!reqNorm || !manifest.allowedOrigins.some((o) => normalizeOrigin(o) === reqNorm)) return protoErr(403, 'Origin denied by plugin whitelist'); }
    let decodedRaw: string, rel: string;
    try { decodedRaw = decodeURIComponent(rawUrl.slice(rawUrl.indexOf(parsed.hostname) + parsed.hostname.length).split('?')[0] ?? ''); rel = decodeURIComponent(parsed.pathname.replace(/^\/+/, '')) || manifest.entry; }
    catch { return protoErr(400, 'Malformed percent-encoding in plugin URL'); }
    if ([decodedRaw, rel].some((s) => CTRL_CHAR_RE.test(s))) return protoErr(400, 'Invalid control character in plugin URL');
    const candidate = path.resolve(manifest.rootDir, rel);
    if ([decodedRaw, rel].some((s) => s.split(/[\\/]/).includes('..')) || !withinDir(candidate, manifest.rootDir)) return protoErr(403, 'Path traversal blocked');
    if (!fs.existsSync(candidate)) return protoErr(404, 'Plugin asset missing');
    let realRoot: string, realCandidate: string;
    try { const rp = this.cfg.realpathFn ?? fs.realpathSync; realRoot = rp(manifest.rootDir); realCandidate = rp(candidate); } catch { return protoErr(404, 'Plugin asset unreadable'); }
    return !withinDir(realCandidate, realRoot) ? protoErr(403, 'Symlink path traversal blocked') : { statusCode: 200, filePath: realCandidate, headers: { 'Content-Security-Policy': LOCKED_PLUGIN_CSP, 'X-Content-Type-Options': 'nosniff' } };
  }
  private async checkHealth(url: string): Promise<boolean> {
    try {
      if (this.cfg.healthCheckFn) return Boolean(await this.cfg.healthCheckFn(url));
      if (typeof fetch !== 'function') return false;
      const r = await fetch(url, { signal: AbortSignal.timeout(800) });
      return r.ok || r.status === 401;
    } catch { return false; }
  }
  private async pickFreePort(): Promise<number> {
    const used = new Set<number>([...this.reservedPorts, ...Array.from(this.liveTargets.values(), (t) => t.port ?? 0)]);
    for (let i = 0; i < 8; i++) {
      const p = this.cfg.allocPortFn ? await this.cfg.allocPortFn() : await new Promise<number>((res, rej) => { const s = net.createServer(); s.unref(); s.once('error', rej); s.listen(0, '127.0.0.1', () => { const a = s.address(); s.close(() => res(typeof a === 'object' && a ? a.port : 0)); }); });
      if (Number.isInteger(p) && p > 0 && !used.has(p)) return p;
    }
    throw new Error('Unable to allocate free loopback port');
  }
  private async waitLoopbackReady(pluginId: string, child: CoreChildLike, cmd: string, probeUrl: string): Promise<void> {
    let exited = false, wake: (() => void) | null = null;
    const bump = () => { wake?.(); wake = null; };
    child.once('error', bump); child.once('exit', () => { exited = true; bump(); });
    for (const deadline = Date.now() + (this.cfg.readyTimeoutMs ?? 2500); ;) {
      if (this.spawnErrs.has(child)) throw formatSpawnError(this.spawnErrs.get(child), cmd, pluginId);
      if (exited) throw new Error(`Plugin loopback exited before ready: ${pluginId}`);
      if (await this.checkHealth(probeUrl)) return;
      const rem = deadline - Date.now();
      if (rem <= 0) return;
      await delayUnref(Math.min(this.cfg.readyIntervalMs ?? 100, rem), (r) => { wake = r; });
    }
  }
  async ensureLoopback(pluginId: string): Promise<PluginLoopbackResult> {
    const m = this.manifests.get(pluginId);
    if (!m || !this.enabledIds.has(pluginId)) throw new Error(`Plugin loopback unavailable: ${pluginId}`);
    if (this.procs.has(pluginId)) { const t = this.liveTargets.get(pluginId); await this.refreshDaoToken(pluginId, m, t); return { pid: this.procs.get(pluginId)?.pid, reused: true, ...t }; }
    const def = buildTarget(m), hp = m.healthPath ? (m.healthPath.startsWith('/') ? m.healthPath : `/${m.healthPath}`) : '/';
    if (def.origin.startsWith('http') && (m.healthPath || this.cfg.healthCheckFn) && await this.checkHealth(`${def.origin}${hp}`)) {
      if (!this.enabledIds.has(pluginId)) throw new Error(`Plugin loopback unavailable: ${pluginId}`);
      this.liveTargets.set(pluginId, def); await this.refreshDaoToken(pluginId, m, def); return { reused: true, ...def };
    }
    const port = (m.portMode === 'dynamic' || !def.port || this.reservedPorts.has(def.port)) ? await this.pickFreePort() : def.port;
    const launched = this.launchLoopback(pluginId, port), child = this.procs.get(pluginId), target = this.liveTargets.get(pluginId);
    if (child && target?.origin.startsWith('http') && m.loopbackCommand) await this.waitLoopbackReady(pluginId, child, m.loopbackCommand, `${target.origin}${hp}`);
    await this.refreshDaoToken(pluginId, m, target);
    return { ...launched, reused: false, ...target };
  }
  launchLoopback(pluginId: string, portOverride?: number): { pid?: number; port?: number } {
    const manifest = this.manifests.get(pluginId), port = portOverride ?? manifest?.loopbackPort;
    if (!manifest?.loopbackCommand || !this.enabledIds.has(pluginId)) throw new Error(`Plugin loopback unavailable: ${pluginId}`);
    if (port && this.reservedPorts.has(port)) throw new Error(`Plugin loopback port conflicts with core: ${pluginId}`);
    if (this.procs.has(pluginId)) return { pid: this.procs.get(pluginId)?.pid, port: this.liveTargets.get(pluginId)?.port ?? port };
    const launchEpoch = this.bindEpoch, oneTimeToken = randomBytes(32).toString('hex'), args = (manifest.loopbackArgs ?? []).map((a) => (port ? a.replaceAll('${PORT}', String(port)) : a));
    if (args.some((a) => a.includes(oneTimeToken))) throw new Error('Plugin token leaked into argv');
    const daoRes = resolveDaoRuntime(manifest.loopbackCommand, process.env, this.cfg.daoHomeDir ? { homeDir: this.cfg.daoHomeDir } : undefined);
    const env: NodeJS.ProcessEnv = { ...process.env, ...daoRes.envPatch, [PLUGIN_TOKEN_ENV]: oneTimeToken, BOTFLOW_PLUGIN_BIND: '127.0.0.1', ...(port ? { BOTFLOW_PLUGIN_PORT: String(port) } : {}) };
    const spawner: SpawnPluginFn = this.cfg.spawnFn ?? ((c, a, o) => spawn(c, a, { ...o, stdio: ['pipe', 'ignore', 'ignore'], ...(process.platform === 'win32' ? { windowsHide: true } : {}) }) as ChildProcess);
    let child: CoreChildLike;
    try { child = spawner(daoRes.command, args, { env, cwd: manifest.loopbackCwd ?? manifest.rootDir, stdio: ['pipe', 'ignore', 'ignore'] }); }
    catch (err) { throw formatSpawnError(err, manifest.loopbackCommand, pluginId); } finally { delete env[PLUGIN_TOKEN_ENV]; }
    child.once('error', (err) => { this.spawnErrs.set(child, err); if (this.procs.get(pluginId) === child) this.clearRuntimeState(pluginId); });
    if (!this.enabledIds.has(pluginId) || this.bindEpoch !== launchEpoch) { void this.killChildWithTimeout(child, PLUGIN_SHUTDOWN_TIMEOUT_MS); throw new Error(`Plugin loopback launch superseded: ${pluginId}`); }
    this.procs.set(pluginId, child); this.liveTargets.set(pluginId, buildTarget(manifest, port));
    child.once('exit', () => { if (this.procs.get(pluginId) === child) this.clearRuntimeState(pluginId); });
    return { pid: child.pid, port };
  }
  private killChildWithTimeout(child: CoreChildLike, timeoutMs: number, id?: string): Promise<void> {
    return terminateChild(child, timeoutMs, true).then(() => { if (id && this.procs.get(id) === child) this.clearRuntimeState(id); });
  }
  async shutdownAll(timeoutMs = PLUGIN_SHUTDOWN_TIMEOUT_MS): Promise<void> {
    const entries = Array.from(this.procs.entries()); this.procs.clear(); this.liveTargets.clear(); this.subframeTokens.clear();
    await Promise.all(entries.map(([id, child]) => this.killChildWithTimeout(child, timeoutMs, id)));
  }
}

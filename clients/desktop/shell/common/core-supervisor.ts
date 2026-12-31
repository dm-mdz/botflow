import { createHash, randomBytes } from 'node:crypto';
import { execFileSync, spawn, type ChildProcess } from 'node:child_process';
import fs from 'node:fs'; import os from 'node:os'; import path from 'node:path';
import { normalizeVaultKekHex } from './vault-kek.js';
export const CORE_AUTH_TOKEN_ENV = 'BOTFLOW_CORE_AUTH_TOKEN', CORE_VAULT_KEK_ENV = 'BOTFLOW_VAULT_KEK', CORE_EXIT_ACCOUNT_SWITCH = 42, BACKOFF_DELAYS_MS = [500, 2000, 5000] as const;
export const CRASH_WINDOW_MS = 60_000, CRASH_BREAKER_LIMIT = 5, HEALTH_INTERVAL_MS = 3_000, HEALTH_FAILURE_LIMIT = 3, PLUGIN_SHUTDOWN_TIMEOUT_MS = 2_000, CORE_SHUTDOWN_TIMEOUT_MS = 3_000;
const loginPathCache = new Map<string, string>(), COMMON_HOME_BINS = [['.local', 'bin'], ['.cargo', 'bin'], ['.bun', 'bin'], ['.volta', 'bin']] as const;
export function resolveDefaultIpcPath(dataDir: string, platform: NodeJS.Platform = process.platform): string {
  const hash = (n: number) => createHash('sha256').update(path.resolve(dataDir)).digest('hex').slice(0, n);
  if (platform === 'win32') return `\\\\.\\pipe\\botflow-${hash(16)}`;
  const sock = path.join(dataDir, 'botflow.sock');
  return Buffer.byteLength(sock, 'utf8') < 100 ? sock : path.join(os.tmpdir(), `bf-${hash(12)}.sock`);
}
function probeLoginShellPath(baseEnv: NodeJS.ProcessEnv, home: string): string {
  const shell = baseEnv.SHELL || (fs.existsSync('/bin/zsh') ? '/bin/zsh' : '/bin/sh'), cacheKey = `${shell}|${home}`, cached = loginPathCache.get(cacheKey);
  if (cached !== undefined) return cached;
  let resolved = '';
  try { resolved = /__BF_PATH__(.*?)__BF_END__/s.exec(execFileSync(shell, ['-lc', 'printf "__BF_PATH__%s__BF_END__" "$PATH"'], { env: { ...baseEnv, HOME: home }, timeout: 3000, encoding: 'utf8', stdio: ['ignore', 'pipe', 'ignore'] }))?.[1] ?? ''; } catch { /* fallback */ }
  loginPathCache.set(cacheKey, resolved); return resolved;
}
function dedupePath(dirs: Iterable<string>, ci: boolean, filterExists = false): string[] {
  const seen = new Set<string>(), out: string[] = [];
  for (const d of dirs) { if (!d) continue; const k = ci ? d.toLowerCase() : d; if (!seen.has(k) && (!filterExists || fs.existsSync(d))) { seen.add(k); out.push(d); } }
  return out;
}
export function buildCoreEnv(baseEnv: NodeJS.ProcessEnv = process.env, platform: NodeJS.Platform = process.platform, loginPathResolver?: () => string, resourcesDir?: string): NodeJS.ProcessEnv {
  const env: NodeJS.ProcessEnv = { ...baseEnv }, isWin = platform === 'win32', sep = isWin ? ';' : ':';
  if (env.BOTFLOW_E2E_NO_VENDOR_CLI === '1') {
    const iso = env.BOTFLOW_DATA_DIR || os.tmpdir();
    for (const k of Object.keys(env)) if (/^(path|home|userprofile|appdata|localappdata|botflow_extra_path|botflow_extra_bin_dirs)$/i.test(k)) delete env[k];
    env.PATH = ''; env.HOME = iso; env.USERPROFILE = iso; env.APPDATA = iso; env.LOCALAPPDATA = iso; return env;
  }
  const resolvedResDir = resourcesDir ?? (process as NodeJS.Process & { resourcesPath?: string }).resourcesPath;
  const resBin = resolvedResDir ? path.join(resolvedResDir, 'bin') : '', hasResBin = Boolean(resBin && fs.existsSync(resBin)), rawPaths: string[] = [], extra: string[] = [];
  if (isWin) {
    for (const k of Object.keys(env)) if (k.toLowerCase() === 'path') { if (env[k]) rawPaths.push(...String(env[k]).split(';')); delete env[k]; }
    const getCi = (name: string) => { const hit = Object.keys(env).find((k) => k.toLowerCase() === name); return (hit ? env[hit] : '') ?? ''; };
    for (const k of ['botflow_extra_path', 'botflow_extra_bin_dirs']) if (getCi(k)) extra.push(...getCi(k).split(';').filter(Boolean));
    const home = getCi('userprofile') || (baseEnv === process.env ? os.homedir() : ''), appData = getCi('appdata'), localAppData = getCi('localappdata');
    if (home) for (const rel of [...COMMON_HOME_BINS, ['.opencode', 'bin']]) extra.push(path.join(home, ...rel));
    if (appData) extra.push(path.join(appData, 'npm')); if (localAppData) extra.push(path.join(localAppData, 'pnpm'));
  } else {
    rawPaths.push(...(env.PATH ?? '').split(':'));
    const home = env.HOME || os.homedir(), loginPath = loginPathResolver ? loginPathResolver() : probeLoginShellPath(env, home);
    if (loginPath) extra.push(...loginPath.split(':').filter(Boolean));
    if (env.BOTFLOW_EXTRA_PATH) extra.push(...env.BOTFLOW_EXTRA_PATH.split(':').filter(Boolean));
    if (env.BOTFLOW_EXTRA_BIN_DIRS) extra.push(...env.BOTFLOW_EXTRA_BIN_DIRS.split(path.delimiter).filter(Boolean));
    if (home) {
      for (const rel of [['bin'], ...COMMON_HOME_BINS, ['.npm-global', 'bin'], ...(platform === 'darwin' ? [['Library', 'pnpm']] : []), ['.local', 'share', 'pnpm']]) extra.push(path.join(home, ...rel));
      const nvmRoot = path.join(home, '.nvm', 'versions', 'node');
      try { if (fs.existsSync(nvmRoot)) for (const ver of fs.readdirSync(nvmRoot).sort().reverse()) extra.push(path.join(nvmRoot, ver, 'bin')); } catch { /* ignore */ }
    }
    extra.push('/opt/homebrew/bin', '/usr/local/bin');
  }
  const existing = dedupePath([...(hasResBin ? [resBin] : []), ...rawPaths], isWin), existingSet = new Set(existing.map((d) => (isWin ? d.toLowerCase() : d)));
  const merged = [...existing, ...dedupePath(extra.filter((d) => !existingSet.has(isWin ? d.toLowerCase() : d)), isWin, true)];
  if (!isWin || merged.length) env.PATH = merged.join(sep); return env;
}
export interface ManifestVerifyResult { readonly ok: boolean; readonly missing: string[]; readonly manifestPath: string; readonly error?: string; }
export function verifyReleaseManifest(resourcesDir: string, manifestFile = 'release-manifest.json', platform: NodeJS.Platform = process.platform): ManifestVerifyResult {
  const manifestPath = path.join(resourcesDir, manifestFile);
  if (!fs.existsSync(manifestPath)) return { ok: false, missing: [manifestFile], manifestPath, error: `安装包文件不完整：缺少 ${manifestFile}` };
  try {
    const data = JSON.parse(fs.readFileSync(manifestPath, 'utf8').replace(/^\uFEFF/, '')) as { files?: Record<string, string>; required_entries?: Array<{ path: string }> };
    const entries = data.files ? Object.keys(data.files) : (data.required_entries ?? []).map((e) => e.path);
    const bundleRoot = platform === 'darwin' ? path.resolve(resourcesDir, '..', '..', '..') : path.resolve(resourcesDir, '..');
    const missing = entries.filter((rel) => { const stripped = rel.replace(/^(?:[^\\/]+\.app[\\/]Contents[\\/])?resources[\\/]/i, ''); return !fs.existsSync(path.join(resourcesDir, stripped)) && !fs.existsSync(path.join(resourcesDir, rel)) && !fs.existsSync(path.join(bundleRoot, rel)); });
    return missing.length ? { ok: false, missing, manifestPath, error: `安装包文件不完整：缺少 ${missing.join(', ')}，请重新下载完整安装包` } : { ok: true, missing: [], manifestPath };
  } catch (err) { return { ok: false, missing: [manifestFile], manifestPath, error: `无法解析 ${manifestFile}: ${String(err)}` }; }
}
export interface CoreStreamLike { on(event: 'data', cb: (chunk: Buffer | string) => void): unknown; resume?(): unknown; }
export interface CoreChildLike { readonly pid?: number; readonly stdin?: { write(data: string): void; end(): void } | null; readonly stdout?: CoreStreamLike | null; readonly stderr?: CoreStreamLike | null; kill(signal?: NodeJS.Signals | number): boolean; on(event: 'exit', cb: (code: number | null, signal: NodeJS.Signals | null) => void): unknown; once(event: 'exit', cb: (code: number | null, signal: NodeJS.Signals | null) => void): unknown; once(event: string, cb: (...args: unknown[]) => void): unknown; }
export function terminateChild(child: CoreChildLike, timeoutMs: number, endStdin = false): Promise<boolean> {
  return new Promise<boolean>((resolve) => {
    let done = false; const finish = (forced: boolean) => { if (!done) { done = true; clearTimeout(t); resolve(forced); } };
    child.once('exit', () => finish(false));
    const t = setTimeout(() => { try { child.kill('SIGKILL'); } catch { /* ignore */ } finish(true); }, timeoutMs); t.unref?.();
    if (endStdin) try { child.stdin?.end?.(); } catch { /* ignore */ }
    try { child.kill('SIGTERM'); } catch { finish(false); }
  });
}
export type SpawnCoreFn = (cmd: string, args: string[], opts: { env: NodeJS.ProcessEnv; stdio: ['pipe' | 'ignore', 'pipe', 'pipe'] }) => CoreChildLike;
export type CoreRuntimeState = 'starting' | 'running' | 'restarting' | 'tripped' | 'stopped';
export interface CoreSupervisorOptions {
  readonly coreBinaryPath: string; readonly resourcesDir: string; readonly dataDir: string; readonly port: number; readonly httpPort?: number; readonly ipcPath?: string; readonly disableDefaultIpc?: boolean; readonly deviceId?: string;
  readonly logPath: string; readonly tokenTransport?: 'env' | 'stdin'; readonly skipManifestCheck?: boolean; readonly healthIntervalMs?: number; readonly healthFailureLimit?: number; readonly backoffDelaysMs?: readonly number[];
  readonly crashWindowMs?: number; readonly crashLimit?: number; readonly pluginShutdownTimeoutMs?: number; readonly coreShutdownTimeoutMs?: number;
  readonly spawnFn?: SpawnCoreFn; readonly healthCheck?: () => Promise<boolean>; readonly onHealthWarn?: (consecutiveFailures: number) => void;
  readonly onErrorDialog?: (title: string, detail: string) => void; readonly onStateChange?: (s: CoreRuntimeState) => void; readonly nowFn?: () => number;
  readonly getVaultKek?: () => string | null | undefined; readonly onBeforeAccountRestart?: () => Promise<void> | void;
}
export class CoreSupervisor {
  private child: CoreChildLike | null = null; private token = ''; private stopping = false; private tripped = false; private crashTimestamps: number[] = []; private healthFailures = 0; private stderrTail = '';
  private healthTimer: ReturnType<typeof setInterval> | null = null; private restartTimer: ReturnType<typeof setTimeout> | null = null; private lastSpawnArgs: string[] = []; private lastTransport: 'env' | 'stdin' | null = null; private restartPromise: Promise<void> | null = null;
  constructor(private readonly opts: CoreSupervisorOptions) {}
  get authToken(): string { return this.token; }
  get isCircuitTripped(): boolean { return this.tripped; }
  get spawnArgs(): readonly string[] { return this.lastSpawnArgs; }
  get tokenTransportUsed(): 'env' | 'stdin' | null { return this.lastTransport; }
  get consecutiveHealthFailures(): number { return this.healthFailures; }
  get recentStderr(): string { return this.stderrTail; }
  private clearHealthTimer(): void { if (this.healthTimer) { clearInterval(this.healthTimer); this.healthTimer = null; } }
  start(): ManifestVerifyResult {
    if (!this.opts.skipManifestCheck) { const check = verifyReleaseManifest(this.opts.resourcesDir); if (!check.ok) { this.opts.onErrorDialog?.('BotFlow 启动校验失败', check.error ?? '安装包文件不完整'); return check; } }
    this.stopping = false; this.tripped = false; this.healthFailures = 0; this.spawnCore();
    return { ok: true, missing: [], manifestPath: path.join(this.opts.resourcesDir, 'release-manifest.json') };
  }
  private spawnCore(): void {
    this.token = randomBytes(32).toString('hex');
    const args: string[] = ['--data-dir', this.opts.dataDir, '--port', String(this.opts.port)];
    if (process.env.BOTFLOW_BIND_LOOPBACK === '1') args.push('--host', '127.0.0.1');
    if (this.opts.httpPort) args.push('--http-port', String(this.opts.httpPort));
    const ipcPath = this.opts.ipcPath ?? (this.opts.disableDefaultIpc ? undefined : resolveDefaultIpcPath(this.opts.dataDir));
    if (ipcPath) args.push('--ipc', ipcPath); if (this.opts.deviceId) args.push('--device-id', this.opts.deviceId);
    const transport = this.opts.tokenTransport ?? 'env', tempEnv = buildCoreEnv(process.env, process.platform, undefined, this.opts.resourcesDir);
    tempEnv.BOTFLOW_SUPERVISED = '1';
    if (transport === 'env') { args.push('--auth-token-env', CORE_AUTH_TOKEN_ENV); tempEnv[CORE_AUTH_TOKEN_ENV] = this.token; }
    delete tempEnv[CORE_VAULT_KEK_ENV];
    const vaultKek = normalizeVaultKekHex(this.opts.getVaultKek?.()) ?? '';
    if (vaultKek) { args.push('--vault-kek-env', CORE_VAULT_KEK_ENV); tempEnv[CORE_VAULT_KEK_ENV] = vaultKek; }
    if (args.some((a) => a.includes(this.token) || (vaultKek && a.includes(vaultKek)))) throw new Error('Security violation: secret in argv');
    this.lastSpawnArgs = [...args]; this.lastTransport = transport; this.healthFailures = 0; this.opts.onStateChange?.('starting');
    const spawner: SpawnCoreFn = this.opts.spawnFn ?? ((c, a, o) => spawn(c, a, o) as ChildProcess); let child: CoreChildLike;
    try { child = spawner(this.opts.coreBinaryPath, args, { env: tempEnv, stdio: [transport === 'stdin' ? 'pipe' : 'ignore', 'pipe', 'pipe'] }); } finally { delete tempEnv[CORE_AUTH_TOKEN_ENV]; delete tempEnv[CORE_VAULT_KEK_ENV]; }
    if (transport === 'stdin' && child.stdin) { child.stdin.write(`${this.token}\n`); child.stdin.end(); }
    this.stderrTail = ''; child.stdout?.on('data', () => {}); child.stdout?.resume?.();
    child.stderr?.on('data', (chunk) => { this.stderrTail = (this.stderrTail + String(chunk)).slice(-16_384); }); child.stderr?.resume?.();
    this.child = child; this.opts.onStateChange?.('running');
    if (this.opts.healthCheck) { this.healthTimer = setInterval(() => { void this.runHealthProbe(); }, this.opts.healthIntervalMs ?? HEALTH_INTERVAL_MS); this.healthTimer.unref?.(); }
    child.on('exit', (code) => { this.clearHealthTimer(); this.child = null; if (!this.stopping) { if (code === CORE_EXIT_ACCOUNT_SWITCH) void this.handleAccountSwitchRestart(); else this.handleCrash(); } });
  }
  private async handleAccountSwitchRestart(): Promise<void> {
    this.healthFailures = 0; this.opts.onStateChange?.('restarting');
    try { await this.opts.onBeforeAccountRestart?.(); } catch { /* continue account restart */ }
    if (!this.stopping) this.spawnCore();
  }
  private async runHealthProbe(): Promise<void> {
    if (this.stopping || !this.child || !this.opts.healthCheck) return;
    let healthy = false; try { healthy = Boolean(await this.opts.healthCheck()); } catch { healthy = false; }
    if (healthy) { this.healthFailures = 0; return; }
    this.healthFailures++; this.opts.onHealthWarn?.(this.healthFailures);
    if (this.healthFailures >= (this.opts.healthFailureLimit ?? HEALTH_FAILURE_LIMIT) && this.child && !this.stopping) { this.healthFailures = 0; try { this.child.kill('SIGTERM'); } catch { /* ignore */ } }
  }
  private handleCrash(): void {
    const now = (this.opts.nowFn ?? Date.now)(), winMs = this.opts.crashWindowMs ?? CRASH_WINDOW_MS, limit = this.opts.crashLimit ?? CRASH_BREAKER_LIMIT;
    this.crashTimestamps = this.crashTimestamps.filter((t) => now - t <= winMs); this.crashTimestamps.push(now);
    if (this.crashTimestamps.length >= limit) { this.tripped = true; this.opts.onStateChange?.('tripped'); this.opts.onErrorDialog?.('BotFlow 核心服务已熔断', `botflow-core 在 ${Math.round(winMs / 1000)}s 内连续异常退出 ${limit} 次，请查看日志：${this.opts.logPath}`); return; }
    const delays = this.opts.backoffDelaysMs ?? BACKOFF_DELAYS_MS, delay = delays[Math.min(this.crashTimestamps.length - 1, delays.length - 1)];
    this.opts.onStateChange?.('restarting');
    this.restartTimer = setTimeout(() => { this.restartTimer = null; if (!this.stopping) this.spawnCore(); }, delay); this.restartTimer.unref?.();
  }
  async stop(shutdownPlugins?: () => Promise<void>): Promise<{ pluginsTimedOut: boolean; coreForceKilled: boolean }> {
    this.stopping = true; this.clearHealthTimer(); if (this.restartTimer) { clearTimeout(this.restartTimer); this.restartTimer = null; }
    let pluginsTimedOut = false, coreForceKilled = false;
    if (shutdownPlugins) pluginsTimedOut = await new Promise<boolean>((resolve) => { const t = setTimeout(() => resolve(true), this.opts.pluginShutdownTimeoutMs ?? PLUGIN_SHUTDOWN_TIMEOUT_MS); t.unref?.(); shutdownPlugins().then(() => { clearTimeout(t); resolve(false); }, () => { clearTimeout(t); resolve(false); }); });
    if (this.child) { coreForceKilled = await terminateChild(this.child, this.opts.coreShutdownTimeoutMs ?? CORE_SHUTDOWN_TIMEOUT_MS); this.child = null; }
    this.token = ''; this.opts.onStateChange?.('stopped'); return { pluginsTimedOut, coreForceKilled };
  }
  manualRestart(): Promise<void> { return (this.restartPromise ??= (async () => { try { await this.stop(); this.stopping = false; this.tripped = false; this.crashTimestamps = []; this.healthFailures = 0; this.spawnCore(); } finally { this.restartPromise = null; } })()); }
}

import { spawn, type ChildProcess } from 'node:child_process';
import fs from 'node:fs';
import path from 'node:path';
import { terminateChild, type CoreChildLike } from './core-supervisor.js';
import { drainNdjsonLines, type SpawnViewerFn } from './remote-desk-host.js';
export interface MacOsAsrProbeResult { supported: boolean; engine: 'apple_speech_analyzer' | 'apple_sf_speech' | 'none'; platform: 'macos' | 'win' | 'linux'; supportsStreamingPartial: boolean; supportsOffline: boolean; reason?: string; }
export interface MacOsAsrStartOptions { language?: string; locale?: string; preferOffline?: boolean; sessionId?: string; }
export interface MacOsAsrStartResult { ok: boolean; sessionId?: string; engine?: string; code?: string; error?: string; }
export interface MacOsAsrHostOptions { readonly resourcesDir: string; readonly platform?: NodeJS.Platform; readonly binaryPath?: string; readonly spawnFn?: SpawnViewerFn; readonly onEvent?: (ev: Record<string, unknown>) => void; }
const unsupported = (p: NodeJS.Platform, reason: string): MacOsAsrProbeResult => ({ supported: false, engine: 'none', platform: p === 'darwin' ? 'macos' : (p === 'win32' ? 'win' : 'linux'), supportsStreamingPartial: false, supportsOffline: false, reason });
export class MacOsAsrHost {
  private child: CoreChildLike | null = null; private activeSessionId: string | null = null; private stdoutBuf = '';
  constructor(private readonly opts: MacOsAsrHostOptions) {}
  private get plat(): NodeJS.Platform { return this.opts.platform ?? process.platform; }
  private resolveBin(): string { return this.opts.binaryPath ?? path.join(this.opts.resourcesDir, 'bin', 'botflow-macos-asr'); }
  private spawnBin(bin: string): CoreChildLike { return (this.opts.spawnFn ?? ((c, a, o) => spawn(c, a, o) as ChildProcess))(bin, [], { stdio: ['pipe', 'pipe', 'pipe'], windowsHide: true }); }
  async probe(): Promise<MacOsAsrProbeResult> {
    if (this.plat !== 'darwin') return unsupported(this.plat, 'UNSUPPORTED_PLATFORM');
    const bin = this.resolveBin(); if (!this.opts.spawnFn && !fs.existsSync(bin)) return unsupported('darwin', 'HELPER_MISSING');
    let child: CoreChildLike; try { child = this.spawnBin(bin); } catch { return unsupported('darwin', 'SPAWN_FAILED'); }
    return new Promise<MacOsAsrProbeResult>((resolve) => {
      let buf = '', settled = false;
      const done = (r: MacOsAsrProbeResult) => { if (!settled) { settled = true; clearTimeout(t); void terminateChild(child, 500, true); resolve(r); } };
      const t = setTimeout(() => done(unsupported('darwin', 'PROBE_TIMEOUT')), 3000);
      child.stdout?.on('data', (c) => { buf = drainNdjsonLines(buf, c, (m) => { if (m.type === 'probe' || typeof m.supported === 'boolean') done({ supported: Boolean(m.supported), engine: (m.engine as MacOsAsrProbeResult['engine']) ?? 'none', platform: 'macos', supportsStreamingPartial: Boolean(m.supportsStreamingPartial), supportsOffline: Boolean(m.supportsOffline), ...(m.reason ? { reason: String(m.reason) } : {}) }); }, 16_384); });
      child.on('exit', () => done(unsupported('darwin', 'HELPER_EXITED')));
      try { child.stdin?.write('{"cmd":"probe","exitAfter":true}\n'); } catch { done(unsupported('darwin', 'STDIN_FAILED')); }
    });
  }
  async start(req?: MacOsAsrStartOptions): Promise<MacOsAsrStartResult> {
    if (this.plat !== 'darwin') return { ok: false, code: 'UNAVAILABLE', error: 'UNSUPPORTED_PLATFORM' };
    const bin = this.resolveBin(); if (!this.opts.spawnFn && !fs.existsSync(bin)) return { ok: false, code: 'UNAVAILABLE', error: 'HELPER_MISSING' };
    if (this.child) await this.stopOrCancel('cancel');
    let child: CoreChildLike; try { child = this.spawnBin(bin); } catch (e) { return { ok: false, code: 'UNAVAILABLE', error: e instanceof Error ? e.message : 'SPAWN_FAILED' }; }
    const sessionId = req?.sessionId?.trim() || `macos_${Date.now()}`; this.child = child; this.activeSessionId = sessionId; this.stdoutBuf = '';
    child.stderr?.on('data', () => undefined); child.stderr?.resume?.();
    return new Promise<MacOsAsrStartResult>((resolve) => {
      let settled = false; const done = (r: MacOsAsrStartResult) => { if (!settled) { settled = true; clearTimeout(t); resolve(r); } };
      const t = setTimeout(() => { void this.stopOrCancel('cancel'); done({ ok: false, code: 'UNAVAILABLE', error: 'START_TIMEOUT' }); }, 4000);
      child.stdout?.on('data', (c) => { this.stdoutBuf = drainNdjsonLines(this.stdoutBuf, c, (m) => { if (m.type === 'start') { if (m.ok === true) done({ ok: true, sessionId: String(m.sessionId || sessionId), engine: String(m.engine || 'apple_sf_speech') }); else { void this.stopOrCancel('cancel'); done({ ok: false, code: String(m.code || 'UNAVAILABLE'), error: String(m.error || 'start_failed') }); } } else if (m.type === 'event' || typeof m.kind === 'string') this.opts.onEvent?.(m); }); });
      child.on('exit', () => { if (this.child === child) { this.child = null; this.activeSessionId = null; } done({ ok: false, code: 'UNAVAILABLE', error: 'HELPER_EXITED' }); });
      try { child.stdin?.write(`${JSON.stringify({ cmd: 'start', sessionId, locale: req?.locale ?? req?.language ?? 'zh-CN', preferOffline: req?.preferOffline !== false })}\n`); } catch { void this.stopOrCancel('cancel'); done({ ok: false, code: 'UNAVAILABLE', error: 'STDIN_FAILED' }); }
    });
  }
  private async stopOrCancel(cmd: 'stop' | 'cancel', sessionId?: string): Promise<{ ok: boolean }> {
    const active = this.child; if (!active || (sessionId && this.activeSessionId && sessionId !== this.activeSessionId)) return { ok: true };
    try { active.stdin?.write(`${JSON.stringify({ cmd, sessionId: sessionId ?? this.activeSessionId ?? '' })}\n`); } catch { /* ignore */ }
    await terminateChild(active, 1200, true); if (this.child === active) { this.child = null; this.activeSessionId = null; } return { ok: true };
  }
  stop(sid?: string): Promise<{ ok: boolean }> { return this.stopOrCancel('stop', sid); }
  cancel(sid?: string): Promise<{ ok: boolean }> { return this.stopOrCancel('cancel', sid); }
  dispose(): Promise<{ ok: boolean }> { return this.stopOrCancel('cancel'); }
}

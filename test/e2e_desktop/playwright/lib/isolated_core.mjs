import crypto from 'node:crypto';
import fs from 'node:fs';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';
import { execFileSync, spawn } from 'node:child_process';

export const ISOLATION_ENV_BASE = Object.freeze({
  BOTFLOW_BIND_LOOPBACK: '1',
  BOTFLOW_LAN_PORT: '0',
  BOTFLOW_SYNC_PORT: '0',
  BOTFLOW_NO_NMH_POINTER: '1',
  BOTFLOW_DISABLE_BOOT_PROBE: '1',
  UV_THREADPOOL_SIZE: '4',
});

export class BlockedError extends Error {
  constructor(message) {
    super(message);
    this.name = 'BlockedError';
    this.exitCode = 3;
  }
}

export function resolveCoreBinary(repoRoot) {
  const candidates = [
    process.env.BOTFLOW_CORE_BIN || '',
    path.join(repoRoot, 'build', 'win-x64-release', 'botflow-core.exe'),
    path.join(repoRoot, 'build', 'win-x64-relwithdebinfo', 'botflow-core.exe'),
    path.join(repoRoot, 'build', 'botflow-core.exe'),
    path.join(repoRoot, 'build', 'botflow-core'),
  ].filter(Boolean);
  for (const p of candidates) {
    if (fs.existsSync(p)) return path.resolve(p);
  }
  throw new BlockedError(`BLOCKED: botflow-core binary not found (set BOTFLOW_CORE_BIN). Checked: ${candidates.join(', ')}`);
}

export async function allocateEphemeralPort(exclude = new Set([41688, 41689, 41690])) {
  for (let i = 0; i < 20; i += 1) {
    const port = await new Promise((resolve, reject) => {
      const srv = net.createServer();
      srv.unref();
      srv.once('error', reject);
      srv.listen(0, '127.0.0.1', () => {
        const addr = srv.address();
        const p = typeof addr === 'object' && addr ? addr.port : 0;
        srv.close(() => resolve(p));
      });
    });
    if (port > 0 && !exclude.has(port)) return port;
  }
  throw new Error('Failed to allocate free ephemeral loopback port');
}

export function makeIsolatedIpcPath(tmpRoot) {
  const hash = crypto.createHash('sha256').update(path.resolve(tmpRoot)).digest('hex').slice(0, 16);
  return process.platform === 'win32' ? `\\\\.\\pipe\\botflow-e2e-${hash}` : path.join(tmpRoot, 'bf.sock');
}

export function snapshotHostDirs() {
  const dirs = process.platform === 'win32'
    ? [process.env.APPDATA && path.join(process.env.APPDATA, 'BotFlow'), process.env.LOCALAPPDATA && path.join(process.env.LOCALAPPDATA, 'BotFlow')].filter(Boolean)
    : [path.join(os.homedir(), 'Library', 'Application Support', 'BotFlow'), path.join(os.homedir(), '.config', 'BotFlow')];
  const snap = {};
  for (const dir of dirs) {
    if (!fs.existsSync(dir)) { snap[dir] = { exists: false, mtimeMs: 0, entries: [] }; continue; }
    const st = fs.statSync(dir);
    let entries = [];
    try { entries = fs.readdirSync(dir).sort(); } catch { entries = []; }
    snap[dir] = { exists: true, mtimeMs: st.mtimeMs, entries };
  }
  return snap;
}

export function verifyHostClean(beforeSnap) {
  const afterSnap = snapshotHostDirs();
  const diffs = [];
  for (const dir of Object.keys(beforeSnap)) {
    const b = beforeSnap[dir], a = afterSnap[dir];
    if (b.exists !== a.exists || Math.floor(b.mtimeMs) !== Math.floor(a.mtimeMs) || JSON.stringify(b.entries) !== JSON.stringify(a.entries)) {
      diffs.push({ dir, before: b, after: a });
    }
  }
  return { clean: diffs.length === 0, diffs };
}

export function stageResourcesDir(repoRoot, coreBin, resourcesDir) {
  const binDir = path.join(resourcesDir, 'bin');
  fs.mkdirSync(binDir, { recursive: true });
  const targetBin = path.join(binDir, process.platform === 'win32' ? 'botflow-core.exe' : 'botflow-core');
  try { fs.linkSync(coreBin, targetBin); } catch { fs.copyFileSync(coreBin, targetBin); }
  const uiDist = path.join(repoRoot, 'clients', 'desktop', 'ui', 'dist');
  const uiIdx = path.join(uiDist, 'index.html');
  if (!fs.existsSync(uiIdx)) throw new BlockedError(`BLOCKED: missing built UI dist at ${uiIdx}`);
  const uiTarget = path.join(resourcesDir, 'ui');
  if (!fs.existsSync(uiTarget)) fs.symlinkSync(uiDist, uiTarget, process.platform === 'win32' ? 'junction' : 'dir');
  return { resourcesDir, targetBin, uiIndexPath: path.join(uiTarget, 'index.html') };
}

let rpcSeq = 1;

export async function callCoreRpc(apiBaseUrl, authToken, method, params = {}, opts = {}) {
  const endpoint = opts.sensitive ? `${apiBaseUrl}/rpc/sensitive` : `${apiBaseUrl}/rpc`;
  const headers = {
    'Content-Type': opts.sensitive ? 'application/json; x-bf-frame-flags=sensitive' : 'application/json',
    Authorization: `Bearer ${authToken}`,
    ...(opts.sensitive ? { 'X-BF-Frame-Flags': '4' } : {}),
  };
  const res = await fetch(endpoint, { method: 'POST', headers, body: JSON.stringify({ id: rpcSeq++, linkId: 0, method, params }) });
  const text = await res.text();
  let json = null;
  try { json = JSON.parse(text); } catch { /* ignore */ }
  if (!res.ok || !json || json.ok === false) {
    throw new Error(`Core RPC ${method} failed (HTTP ${res.status}): ${json?.error?.message || json?.error || text.slice(0, 200)}`);
  }
  return json.result ?? json.data ?? json;
}

async function waitForCoreReady(apiBaseUrl, authToken, child, timeoutMs = 15000) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    if (child.exitCode !== null) throw new Error(`Isolated botflow-core exited prematurely with code ${child.exitCode}`);
    try { await callCoreRpc(apiBaseUrl, authToken, 'dm.ping', {}); return; } catch { await new Promise((r) => setTimeout(r, 150)); }
  }
  throw new Error(`Timed out waiting for isolated botflow-core at ${apiBaseUrl}`);
}

async function sendShellWsShutdown(wsUrl, authToken, timeoutMs = 2500) {
  if (typeof WebSocket !== 'function') return false;
  return new Promise((resolve) => {
    let settled = false;
    const done = (ok) => {
      if (settled) return;
      settled = true;
      clearTimeout(timer);
      try { ws.close(); } catch { /* ignore */ }
      resolve(ok);
    };
    const ws = new WebSocket(wsUrl);
    const timer = setTimeout(() => done(false), timeoutMs);
    ws.addEventListener('open', () => ws.send(JSON.stringify({ id: 1, method: 'dm.hello', params: { role: 'shell', token: authToken } })));
    ws.addEventListener('message', (ev) => {
      try {
        const msg = JSON.parse(String(ev.data || ''));
        if (msg.id === 1 && msg.ok) {
          ws.send(JSON.stringify({ id: 2, method: 'dm.shutdown', params: {} }));
          setTimeout(() => done(true), 120);
        } else if (msg.id === 1 && msg.ok === false) done(false);
        else if (msg.id === 2) done(true);
      } catch { /* ignore */ }
    });
    ws.addEventListener('error', () => done(false));
    ws.addEventListener('close', () => { if (!settled) done(true); });
  });
}

function forceKillTree(pid) {
  if (!pid) return;
  try {
    if (process.platform === 'win32') execFileSync('taskkill', ['/F', '/T', '/PID', String(pid)], { stdio: 'ignore' });
    else process.kill(pid, 'SIGKILL');
  } catch { /* already exited */ }
}

export async function startIsolatedCore({ repoRoot, coreBin }) {
  const resolvedBin = coreBin || resolveCoreBinary(repoRoot);
  const tmpRoot = fs.mkdtempSync(path.join(os.tmpdir(), 'bf-e2e-'));
  const dataDir = path.join(tmpRoot, 'data'), userDataDir = path.join(tmpRoot, 'userData'), resourcesDir = path.join(tmpRoot, 'resources');
  fs.mkdirSync(dataDir, { recursive: true });
  fs.mkdirSync(userDataDir, { recursive: true });

  const tcpPort = await allocateEphemeralPort();
  const httpPort = await allocateEphemeralPort(new Set([41688, 41689, 41690, tcpPort]));
  const ipcPath = makeIsolatedIpcPath(tmpRoot);
  const authToken = crypto.randomBytes(32).toString('hex');
  const apiBaseUrl = `http://127.0.0.1:${httpPort}`, wsUrl = `ws://127.0.0.1:${httpPort}/ws`;

  const args = [
    '--headless', '--no-boot-probe', '--data-dir', dataDir, '--host', '127.0.0.1',
    '--port', String(tcpPort), '--http-port', String(httpPort), '--ipc', ipcPath,
    '--auth-token-env', 'BOTFLOW_CORE_AUTH_TOKEN',
  ];
  // Isolate PATH & user profile dirs so real vendor CLIs (claude/codex/agy) are never discovered or spawned (0 paid LLM calls)
  const env = { ...process.env, ...ISOLATION_ENV_BASE, BOTFLOW_CORE_AUTH_TOKEN: authToken };
  for (const k of Object.keys(env)) if (/^(path|home|userprofile|appdata|localappdata|botflow_extra_path|botflow_extra_bin_dirs)$/i.test(k)) delete env[k];
  Object.assign(env, { PATH: '', HOME: dataDir, USERPROFILE: dataDir, APPDATA: dataDir, LOCALAPPDATA: dataDir });
  const child = spawn(resolvedBin, args, { env, stdio: ['ignore', 'pipe', 'pipe'], windowsHide: true });

  let stdoutBuf = '', stderrBuf = '';
  child.stdout?.on('data', (c) => { stdoutBuf = (stdoutBuf + String(c)).slice(-32_768); });
  child.stderr?.on('data', (c) => { stderrBuf = (stderrBuf + String(c)).slice(-32_768); });

  let stopped = false;
  const stop = async () => {
    if (stopped) return { exitCode: child.exitCode, leakedBytesZero: stderrBuf.includes('leaked_bytes=0') };
    stopped = true;
    const exitPromise = new Promise((resolve) => {
      if (child.exitCode !== null) { resolve(child.exitCode); return; }
      child.once('exit', (code) => resolve(code));
    });
    if (child.exitCode === null) {
      await sendShellWsShutdown(wsUrl, authToken, 2500);
      const exited = await Promise.race([exitPromise.then(() => true), new Promise((r) => setTimeout(() => r(false), 3000))]);
      if (!exited && child.exitCode === null) {
        try { child.kill('SIGTERM'); } catch { /* ignore */ }
        const termOk = await Promise.race([exitPromise.then(() => true), new Promise((r) => setTimeout(() => r(false), 1500))]);
        if (!termOk && child.exitCode === null) forceKillTree(child.pid);
      }
    }
    const exitCode = await Promise.race([exitPromise, new Promise((r) => setTimeout(() => r(child.exitCode), 500))]);
    const leakedBytesZero = `${stdoutBuf}\n${stderrBuf}`.includes('leaked_bytes=0');
    try { fs.rmSync(tmpRoot, { recursive: true, force: true }); } catch { /* ignore */ }
    return { exitCode, leakedBytesZero, stderrTail: stderrBuf.slice(-800) };
  };

  try { await waitForCoreReady(apiBaseUrl, authToken, child, 15000); } catch (err) { await stop(); throw err; }

  return {
    tmpRoot, dataDir, userDataDir, resourcesDir, tcpPort, httpPort, ipcPath, authToken, apiBaseUrl, wsUrl, child,
    rpc: (method, params, opts) => callCoreRpc(apiBaseUrl, authToken, method, params, opts),
    getStderr: () => stderrBuf,
    stop,
  };
}

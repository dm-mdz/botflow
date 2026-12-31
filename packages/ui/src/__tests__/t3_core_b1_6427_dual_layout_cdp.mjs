#!/usr/bin/env node
/**
 * Boss S1226-090858 T3-CARRY-B1: Real Headless Chrome CDP Dual-Layout 6427 Verification.
 *
 * Clicks ALL 6 6427 branches (M08-a..f: Cancel=0, idle +1, reject -209022, wait_idle pending->commit,
 * stop_now cancel+commit, stale CAS -209004, AND registered offline 3rd node -209007) in BOTH:
 *   - Wide layout (1180x760 -> WideShell ComposerModelPopover -> ComposerExecDeviceSection)
 *   - Compact layout (390x844 -> CompactShell CompactChatHeader host pill -> ComposerExecDeviceSection)
 * against a live 3-node non-RC BF-797 `botflow-core` cluster (Primary + Follower + OfflineNode).
 *
 * Proves:
 *  - Real Chrome CDP pointer clicks for all 6 branches in BOTH layouts (12 UI-driven trials total)
 *  - Synchronized dual-view state across Wide <-> Compact transitions without page reload
 *  - Visible user feedback (`composer-exec-device-notice` / `composer-exec-device-error`)
 *  - Persisted sanitized wire capture JSONL with `core_bin_sha256`, `be_commit_sha`,
 *    honest `doubles: "partial"`, and complete `responderInventory`
 *  - Clean SIGTERM exit=0, positive `leaked_bytes=0`, and pre-cleanup `.sock` unlink on all 3 nodes.
 */
import assert from 'node:assert/strict';
import crypto from 'node:crypto';
import fs from 'node:fs';
import http from 'node:http';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';
import { spawn } from 'node:child_process';
import { fileURLToPath } from 'node:url';

const __filename = fileURLToPath(import.meta.url);
const __dirname = path.dirname(__filename);
const REPO_ROOT = path.resolve(__dirname, '../../../..');
const DIST_DIR = path.join(REPO_ROOT, 'packages/ui/dist');
const CHROME_BIN =
  process.env.CHROME_BIN || '/Applications/Google Chrome.app/Contents/MacOS/Google Chrome';

function parseArgs(argv) {
  let outDir = '';
  let coreBinArg = '';
  let beCommitSha = (process.env.BOTFLOW_BE_COMMIT_SHA || '').trim();
  for (let i = 0; i < argv.length; i += 1) {
    if (argv[i] === '--out-dir' && argv[i + 1]) {
      outDir = path.resolve(argv[i + 1]);
      i += 1;
    } else if (argv[i] === '--core-bin' && argv[i + 1]) {
      coreBinArg = argv[i + 1];
      i += 1;
    } else if (argv[i] === '--be-commit-sha' && argv[i + 1]) {
      beCommitSha = argv[i + 1].trim();
      i += 1;
    }
  }
  return { outDir, coreBinArg, beCommitSha };
}

function resolveNonRcCoreBinary(coreBinArg = '') {
  const fromEnv = (coreBinArg || process.env.BOTFLOW_CORE_BIN || '').trim();
  if (!fromEnv || !fs.existsSync(fromEnv)) {
    throw new Error('BOTFLOW_CORE_BIN or --core-bin must point to an approved non-RC botflow-core binary');
  }
  const resolved = fs.realpathSync(fromEnv);
  if (resolved.includes('bf_p2_s5b_pkgs')) {
    throw new Error(`E4 VIOLATION: must NOT use frozen RC directory: ${resolved}`);
  }
  return resolved;
}

function sha256File(p) {
  return crypto.createHash('sha256').update(fs.readFileSync(p)).digest('hex');
}

function getFreePort() {
  return new Promise((resolve, reject) => {
    const srv = net.createServer();
    srv.unref();
    srv.on('error', reject);
    srv.listen(0, '127.0.0.1', () => {
      const addr = srv.address();
      if (!addr || typeof addr === 'string') {
        srv.close(() => reject(new Error('Failed to acquire ephemeral port')));
        return;
      }
      const { port } = addr;
      srv.close((err) => (err ? reject(err) : resolve(port)));
    });
  });
}

function sleep(ms) {
  return new Promise((r) => setTimeout(r, ms));
}

function sanitizeObj(val) {
  if (val === null || val === undefined) return val;
  if (Array.isArray(val)) return val.map(sanitizeObj);
  if (typeof val === 'object') {
    const out = {};
    for (const [k, v] of Object.entries(val)) {
      out[k] = /token|passphrase|secret|auth/i.test(k) ? '[REDACTED]' : sanitizeObj(v);
    }
    return out;
  }
  return val;
}

class CdpClient {
  constructor(wsUrl) {
    this.wsUrl = wsUrl;
    this.nextId = 1;
    this.pending = new Map();
    this.pageErrors = [];
  }
  connect(timeoutMs = 15_000) {
    return new Promise((resolve, reject) => {
      const timer = setTimeout(() => reject(new Error('CDP connect timeout')), timeoutMs);
      this.ws = new WebSocket(this.wsUrl);
      this.ws.addEventListener('open', async () => {
        clearTimeout(timer);
        try {
          await this.send('Page.enable');
          await this.send('Runtime.enable');
          resolve();
        } catch (err) {
          reject(err);
        }
      });
      this.ws.addEventListener('message', (ev) => {
        let msg;
        try { msg = JSON.parse(String(ev.data)); } catch { return; }
        if (msg.method === 'Runtime.exceptionThrown') {
          this.pageErrors.push(msg.params?.exceptionDetails?.text || 'exceptionThrown');
        }
        if (typeof msg.id === 'number' && this.pending.has(msg.id)) {
          const ent = this.pending.get(msg.id);
          this.pending.delete(msg.id);
          clearTimeout(ent.t);
          if (msg.error) ent.rej(new Error(`CDP ${ent.method}: ${JSON.stringify(msg.error)}`));
          else ent.res(msg.result);
        }
      });
      this.ws.addEventListener('error', () => { clearTimeout(timer); reject(new Error('CDP WS error')); });
      this.ws.addEventListener('close', () => {
        for (const [id, ent] of this.pending.entries()) {
          this.pending.delete(id);
          clearTimeout(ent.t);
          ent.rej(new Error(`CDP WS closed while waiting for ${ent.method}`));
        }
      });
    });
  }
  send(method, params = {}, timeoutMs = 15_000) {
    const id = this.nextId++;
    return new Promise((res, rej) => {
      const t = setTimeout(() => { this.pending.delete(id); rej(new Error(`CDP timeout: ${method}`)); }, timeoutMs);
      this.pending.set(id, { res, rej, t, method });
      this.ws.send(JSON.stringify({ id, method, params }));
    });
  }
  async eval(expr) {
    const res = await this.send('Runtime.evaluate', { expression: expr, returnByValue: true, awaitPromise: true });
    if (res.exceptionDetails) throw new Error(`CDP eval error: ${JSON.stringify(res.exceptionDetails)}`);
    return res.result?.value;
  }
  async waitFor(expr, { timeoutMs = 12_000, label = expr } = {}) {
    const deadline = Date.now() + timeoutMs;
    let last = null;
    while (Date.now() < deadline) {
      last = await this.eval(expr);
      if (last) return last;
      await sleep(100);
    }
    throw new Error(`CDP waitFor timeout (${timeoutMs}ms) for ${label}; last=${JSON.stringify(last)}`);
  }
  async locateCenter(selector) {
    return this.eval(`(() => {
      const el = document.querySelector(${JSON.stringify(selector)});
      if (!el) return null;
      const r = el.getBoundingClientRect();
      if (r.width <= 0 || r.height <= 0) return null;
      return { x: Math.round(r.left + r.width / 2), y: Math.round(r.top + r.height / 2) };
    })()`);
  }
  async click(selector) {
    const pos = await this.waitFor(
      `(() => {
        const el = document.querySelector(${JSON.stringify(selector)});
        if (!el) return null;
        const r = el.getBoundingClientRect();
        return r.width > 0 && r.height > 0 ? { x: Math.round(r.left + r.width / 2), y: Math.round(r.top + r.height / 2) } : null;
      })()`,
      { timeoutMs: 10_000, label: `visible ${selector}` },
    );
    await this.send('Input.dispatchMouseEvent', { type: 'mouseMoved', x: pos.x, y: pos.y, button: 'none', clickCount: 0 });
    await this.send('Input.dispatchMouseEvent', { type: 'mousePressed', x: pos.x, y: pos.y, button: 'left', clickCount: 1 });
    await this.send('Input.dispatchMouseEvent', { type: 'mouseReleased', x: pos.x, y: pos.y, button: 'left', clickCount: 1 });
    return pos;
  }
  async close() {
    if (!this.ws || this.ws.readyState === WebSocket.CLOSED) return;
    await new Promise((done) => {
      this.ws.addEventListener('close', () => done(), { once: true });
      this.ws.close();
    });
  }
}

async function waitForCdpPageTarget(port, timeoutMs = 20_000) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    try {
      const resp = await fetch(`http://127.0.0.1:${port}/json/list`);
      if (resp.ok) {
        const list = await resp.json();
        const page = list.find((t) => t.type === 'page' && t.webSocketDebuggerUrl);
        if (page) return page;
      }
    } catch { /* retry */ }
    await sleep(120);
  }
  throw new Error(`Chrome CDP port ${port} did not expose a page target`);
}

function writeLocalAcpResponder(binDir) {
  fs.mkdirSync(binDir, { recursive: true });
  const scriptPath = path.join(binDir, 'bf_local_acp_responder.mjs');
  const script = `#!/usr/bin/env node
import readline from 'node:readline';
if (process.argv.includes('--version') || process.argv.includes('-v')) { process.stdout.write('2.1.0\\n'); process.exit(0); }
if (process.argv.includes('--help') || process.argv.includes('-h')) { process.stdout.write('acp\\n'); process.exit(0); }
const rl = readline.createInterface({ input: process.stdin, crlfDelay: Infinity });
let activeTimer = null;
let activePromptId = null;
const sid = 'sess_b1_dual_cdp';
const emit = (o) => process.stdout.write(JSON.stringify(o) + '\\n');
const finish = (stopReason) => {
  if (activeTimer) { clearTimeout(activeTimer); activeTimer = null; }
  if (activePromptId !== null) {
    const id = activePromptId;
    activePromptId = null;
    emit({ jsonrpc: '2.0', id, result: { stopReason } });
  }
};
rl.on('line', (line) => {
  const t = line.trim();
  if (!t) return;
  let m;
  try { m = JSON.parse(t); } catch { return; }
  if (m.method === 'initialize') return emit({ jsonrpc: '2.0', id: m.id, result: { protocolVersion: 1, agentCapabilities: { loadSession: false } } });
  if (m.method === 'session/new') return emit({ jsonrpc: '2.0', id: m.id, result: { sessionId: sid, models: { currentModelId: 'deepseek-chat', availableModels: [{ modelId: 'deepseek-chat', name: 'DeepSeek' }] } } });
  if (m.method === 'session/set_model' || m.method === 'session/set_mode') { if (m.id != null) emit({ jsonrpc: '2.0', id: m.id, result: {} }); return; }
  if (m.method === 'session/cancel') { finish('cancelled'); if (m.id != null) emit({ jsonrpc: '2.0', id: m.id, result: {} }); return; }
  if (m.method === 'session/prompt') {
    const hm = JSON.stringify(m.params || {}).match(/HOLD_MS=(\\d+)/);
    const holdMs = hm ? Math.min(15000, Math.max(150, Number(hm[1]))) : 250;
    activePromptId = m.id;
    emit({ jsonrpc: '2.0', method: 'session/update', params: { sessionId: sid, update: { sessionUpdate: 'agent_message_chunk', content: { type: 'text', text: 'b1-start ' } } } });
    activeTimer = setTimeout(() => {
      activeTimer = null;
      emit({ jsonrpc: '2.0', method: 'session/update', params: { sessionId: sid, update: { sessionUpdate: 'agent_message_chunk', content: { type: 'text', text: 'b1-done' } } } });
      finish('end_turn');
    }, holdMs);
  }
});
process.on('SIGTERM', () => { finish('cancelled'); process.exit(0); });
`;
  fs.writeFileSync(scriptPath, script, { mode: 0o755 });
  return scriptPath;
}

async function rawRpcCall(httpPort, token, method, linkId, params, opts = {}) {
  const endpoint = opts.sensitive ? '/rpc/sensitive' : '/rpc';
  const headers = {
    'Content-Type': opts.sensitive ? 'application/json; x-bf-frame-flags=sensitive' : 'application/json',
    Authorization: `Bearer ${token}`,
  };
  if (opts.sensitive) headers['X-BF-Frame-Flags'] = '4';
  const resp = await fetch(`http://127.0.0.1:${httpPort}${endpoint}`, {
    method: 'POST',
    headers,
    body: JSON.stringify({ id: 1, linkId, method, params }),
  });
  return { status: resp.status, json: await resp.json() };
}

async function startCoreNode(coreBin, runDir, name, opts = {}) {
  const dataDir = opts.dataDir || path.join(runDir, `${name}_data`);
  const ipcSock = path.join(runDir, `${name}_${crypto.randomBytes(2).toString('hex')}.sock`);
  fs.mkdirSync(dataDir, { recursive: true });
  const wsPort = await getFreePort();
  const httpPort = await getFreePort();
  const syncPort = await getFreePort();
  const token = crypto.randomBytes(16).toString('hex');
  const envKey = `BOTFLOW_B1_${name.toUpperCase().replace(/[^A-Z0-9]/g, '_')}`;
  const logs = [];
  const env = {
    ...process.env,
    BOTFLOW_NO_NMH_POINTER: '1',
    BOTFLOW_LAN_PORT: '0',
    BOTFLOW_BIND_LOOPBACK: '1',
    BOTFLOW_SYNC_PORT: String(syncPort),
    BOTFLOW_E2E_NO_VENDOR_CLI: '1',
    [envKey]: token,
    HOME: dataDir,
  };
  if (opts.syncSeeds) env.BOTFLOW_SYNC_SEEDS = opts.syncSeeds;
  const child = spawn(
    coreBin,
    [
      '--headless', '--no-boot-probe', '--data-dir', dataDir,
      '--host', '127.0.0.1', '--port', String(wsPort), '--http-port', String(httpPort),
      '--ipc', ipcSock, '--auth-token-env', envKey,
    ],
    { env, stdio: ['ignore', 'pipe', 'pipe'] },
  );
  child.stdout.on('data', (c) => logs.push(c.toString('utf8')));
  child.stderr.on('data', (c) => logs.push(c.toString('utf8')));
  const exitPromise = new Promise((r) => child.on('exit', (code, signal) => r({ code, signal })));

  let deviceId = '';
  const deadline = Date.now() + 15_000;
  while (Date.now() < deadline) {
    try {
      const st = await rawRpcCall(httpPort, token, 'dev.cluster.status', 6404, {});
      if (st.status === 200 && st.json?.ok) {
        deviceId = String(st.json.result?.local_device_id ?? '');
        if (deviceId) break;
      }
    } catch { /* retry */ }
    await sleep(100);
  }
  assert.ok(deviceId.length > 0, `node ${name} failed to start`);

  let stopped = false;
  return {
    name, dataDir, ipcSock, wsPort, httpPort, syncPort, token, deviceId, logs,
    rpc: (method, linkId, params, rpcOpts) => rawRpcCall(httpPort, token, method, linkId, params, rpcOpts),
    async stopAndVerifyClean() {
      if (stopped) return;
      stopped = true;
      child.kill('SIGTERM');
      const exitRes = await Promise.race([
        exitPromise,
        new Promise((_, rej) => setTimeout(() => rej(new Error(`${name} SIGTERM timeout`)), 10_000)),
      ]);
      const combined = logs.join('');
      assert.equal(exitRes.code, 0, `${name} exit=${JSON.stringify(exitRes)}`);
      assert.match(combined, /leaked_bytes=0\b/, `${name} missing leaked_bytes=0`);
      assert.equal(fs.existsSync(ipcSock), false, `${name} socket not unlinked: ${ipcSock}`);
    },
    async forceKill() {
      if (stopped) return;
      stopped = true;
      child.kill('SIGKILL');
      await exitPromise.catch(() => undefined);
    },
  };
}

const MIME_MAP = {
  '.html': 'text/html; charset=utf-8',
  '.js': 'application/javascript; charset=utf-8',
  '.mjs': 'application/javascript; charset=utf-8',
  '.css': 'text/css; charset=utf-8',
  '.json': 'application/json; charset=utf-8',
  '.svg': 'image/svg+xml',
  '.png': 'image/png',
  '.webp': 'image/webp',
  '.woff2': 'font/woff2',
  '.ico': 'image/x-icon',
};

/**
 * Transparent reverse proxy recording all real 6427/5910 wire traffic with optional
 * one-shot stale-CAS epoch delta on the next UI 6427 request ONLY when explicitly armed
 * (simulating an external concurrent switch racing ahead of the UI's cached epoch).
 */
async function startCapturingDistProxy(distDir, coreHttpPort, wireCapture, control) {
  const proxyPort = await getFreePort();
  const wsSockets = new Set();
  const server = http.createServer((req, res) => {
    const reqUrl = req.url || '/';
    const pathname = reqUrl.split('?')[0];
    if (pathname.startsWith('/rpc') || pathname.startsWith('/file') || pathname === '/ping' || pathname === '/health') {
      const chunks = [];
      req.on('data', (c) => chunks.push(c));
      req.on('end', () => {
        let bodyBuf = Buffer.concat(chunks);
        let parsedReq = null;
        if (pathname === '/rpc' && req.method === 'POST') {
          try {
            parsedReq = JSON.parse(bodyBuf.toString('utf8'));
          } catch { /* ignore */ }
        }
        const upstream = http.request(
          {
            hostname: '127.0.0.1',
            port: coreHttpPort,
            path: reqUrl,
            method: req.method,
            headers: { ...req.headers, host: `127.0.0.1:${coreHttpPort}`, 'content-length': String(bodyBuf.length) },
          },
          (upRes) => {
            const respChunks = [];
            upRes.on('data', (c) => respChunks.push(c));
            upRes.on('end', () => {
              const respBuf = Buffer.concat(respChunks);
              if (
                parsedReq &&
                (parsedReq.method === 'bot.exec_device.switch' ||
                  parsedReq.linkId === 6427 ||
                  parsedReq.method === 'chat.msg.send' ||
                  parsedReq.linkId === 5910)
              ) {
                let parsedResp = null;
                try { parsedResp = JSON.parse(respBuf.toString('utf8')); } catch { /* ignore */ }
                wireCapture.push(
                  sanitizeObj({
                    ts: Date.now(),
                    layout: control.currentLayout,
                    dir: 'chrome-ui->core',
                    method: parsedReq.method,
                    linkId: parsedReq.linkId,
                    params: parsedReq.params,
                    httpStatus: upRes.statusCode || 0,
                    response: parsedResp,
                  }),
                );
              }
              res.writeHead(upRes.statusCode || 502, upRes.headers);
              res.end(respBuf);
            });
          },
        );
        upstream.on('error', (err) => {
          res.writeHead(502, { 'Content-Type': 'application/json' });
          res.end(JSON.stringify({ ok: false, error: err.message }));
        });
        if (bodyBuf.length > 0) upstream.write(bodyBuf);
        upstream.end();
      });
      return;
    }

    const rel = pathname === '/' ? '/index.html' : pathname;
    const safePath = path.normalize(path.join(distDir, rel));
    const finalPath =
      safePath.startsWith(distDir) && fs.existsSync(safePath) && !fs.statSync(safePath).isDirectory()
        ? safePath
        : path.join(distDir, 'index.html');
    const ext = path.extname(finalPath).toLowerCase();
    res.writeHead(200, { 'Content-Type': MIME_MAP[ext] || 'application/octet-stream' });
    fs.createReadStream(finalPath).pipe(res);
  });

  // Transparent WS proxy that can optionally pause server->client push frames briefly during M08-f(1)/(2) TOCTOU tests
  server.on('upgrade', (req, clientSock, head) => {
    wsSockets.add(clientSock);
    clientSock.on('close', () => wsSockets.delete(clientSock));
    const coreSock = net.connect(coreHttpPort, '127.0.0.1', () => {
      wsSockets.add(coreSock);
      coreSock.on('close', () => wsSockets.delete(coreSock));
      const hdrLines = [`${req.method} ${req.url} HTTP/1.1`];
      for (let i = 0; i < req.rawHeaders.length; i += 2) {
        const k = req.rawHeaders[i];
        hdrLines.push(`${k}: ${k.toLowerCase() === 'host' ? `127.0.0.1:${coreHttpPort}` : req.rawHeaders[i + 1]}`);
      }
      coreSock.write(`${hdrLines.join('\r\n')}\r\n\r\n`);
      if (head && head.length > 0) coreSock.write(head);
      clientSock.pipe(coreSock);
      coreSock.on('data', (chunk) => {
        if (control.holdServerWsPush) {
          control.heldChunks.push({ sock: clientSock, chunk });
        } else {
          clientSock.write(chunk);
        }
      });
    });
    coreSock.on('error', () => clientSock.destroy());
    clientSock.on('error', () => coreSock.destroy());
  });

  await new Promise((resolve, reject) => {
    server.once('error', reject);
    server.listen(proxyPort, '127.0.0.1', resolve);
  });
  return {
    port: proxyPort,
    flushHeldWs() {
      control.holdServerWsPush = false;
      const items = control.heldChunks.splice(0);
      for (const it of items) {
        if (!it.sock.destroyed) it.sock.write(it.chunk);
      }
    },
    close() {
      for (const s of wsSockets) s.destroy();
      wsSockets.clear();
      server.closeAllConnections?.();
      return new Promise((resolve) => server.close(() => resolve()));
    },
  };
}

async function waitForCondition(fn, timeoutMs, label) {
  const deadline = Date.now() + timeoutMs;
  let last = null;
  while (Date.now() < deadline) {
    last = await fn();
    if (last) return last;
    await sleep(100);
  }
  throw new Error(`Timed out after ${timeoutMs}ms waiting for ${label} (last=${JSON.stringify(last)})`);
}

async function getBotSnap(primary, botId) {
  const snap = await primary.rpc('chat.snapshot', 5914, {});
  assert.equal(snap.json.ok, true);
  const bot = (snap.json.result?.bots || []).find((b) => Number(b.id) === botId);
  assert.ok(bot, `bot ${botId} missing`);
  return { execDeviceId: String(bot.exec_device_id || ''), bindEpoch: Number(bot.bind_epoch || 0) };
}

async function isTurnActive(primary, convId) {
  const res = await primary.rpc('chat.stream.resume', 5929, { conv_id: convId });
  return res.json?.result?.active === true;
}

async function main() {
  const { outDir, coreBinArg, beCommitSha } = parseArgs(process.argv.slice(2));
  const coreBin = resolveNonRcCoreBinary(coreBinArg);
  const coreBinSha256 = sha256File(coreBin);
  assert.ok(fs.existsSync(CHROME_BIN), `Chrome missing at ${CHROME_BIN}`);
  assert.ok(fs.existsSync(path.join(DIST_DIR, 'index.html')), 'Built packages/ui/dist missing');

  const responderInventory = [
    {
      name: 'bf_local_acp_responder.mjs',
      kind: 'local_timed_acp_stdio',
      vendor: 'deepseek',
      handles: ['initialize', 'session/new', 'session/prompt', 'session/cancel'],
    },
  ];

  const runDir = fs.mkdtempSync(path.join(os.tmpdir(), 'bf-t3-b1-dual-cdp-'));
  const chromeProfileDir = path.join(runDir, 'chrome-profile');
  fs.mkdirSync(chromeProfileDir, { recursive: true });
  const acpBin = writeLocalAcpResponder(path.join(runDir, 'bin'));
  const nodes = [];
  const wireCapture = [];
  const proxyControl = { currentLayout: 'boot', holdServerWsPush: false, heldChunks: [] };

  let proxyServer = null;
  let chromeChild = null;
  let cdp = null;

  try {
    const acctName = `b1-dual-${crypto.randomBytes(3).toString('hex')}`;
    const acctPass = 'b1-dual-passphrase-2026';

    // 1. Boot Primary + Follower + OfflineNode (initially online so UI sees 3 nodes, then OfflineNode stops cleanly for M08-f(2))
    const primary = await startCoreNode(coreBin, runDir, 'primary');
    nodes.push(primary);
    assert.equal((await primary.rpc('dev.cluster.enroll', 6421, { action: 'login', account_name: acctName, passphrase: acctPass, device_name: 'Primary-B1' }, { sensitive: true })).json.ok, true);
    assert.equal((await primary.rpc('dev.cluster.policy_set', 6405, { policy_mode: 'preferred_primary', preferred_primary_id: primary.deviceId })).json.ok, true);
    assert.equal((await primary.rpc('tool.diag.harness', 5712, { vendor: 'deepseek', custom_path: acpBin, force: true })).json.ok, true);

    const followerBoot = await startCoreNode(coreBin, runDir, 'follower_boot');
    nodes.push(followerBoot);
    assert.equal((await followerBoot.rpc('dev.cluster.enroll', 6421, { action: 'login', account_name: acctName, passphrase: acctPass, device_name: 'Follower-B1' }, { sensitive: true })).json.ok, true);
    assert.equal((await followerBoot.rpc('dev.cluster.policy_set', 6405, { policy_mode: 'preferred_primary', preferred_primary_id: primary.deviceId })).json.ok, true);
    assert.equal((await followerBoot.rpc('tool.diag.harness', 5712, { vendor: 'deepseek', custom_path: acpBin, force: true })).json.ok, true);
    await followerBoot.stopAndVerifyClean();

    const follower = await startCoreNode(coreBin, runDir, 'follower', {
      dataDir: followerBoot.dataDir,
      syncSeeds: `127.0.0.1:${primary.httpPort}`,
    });
    nodes.push(follower);

    const offlineBoot = await startCoreNode(coreBin, runDir, 'offline_boot');
    nodes.push(offlineBoot);
    assert.equal((await offlineBoot.rpc('dev.cluster.enroll', 6421, { action: 'login', account_name: acctName, passphrase: acctPass, device_name: 'Offline-B1' }, { sensitive: true })).json.ok, true);
    assert.equal((await offlineBoot.rpc('dev.cluster.policy_set', 6405, { policy_mode: 'preferred_primary', preferred_primary_id: primary.deviceId })).json.ok, true);
    assert.equal((await offlineBoot.rpc('tool.diag.harness', 5712, { vendor: 'deepseek', custom_path: acpBin, force: true })).json.ok, true);
    await offlineBoot.stopAndVerifyClean();

    let offlineNode = await startCoreNode(coreBin, runDir, 'offline_node_1', {
      dataDir: offlineBoot.dataDir,
      syncSeeds: `127.0.0.1:${primary.httpPort}`,
    });
    nodes.push(offlineNode);

    await waitForCondition(async () => {
      const nl = await primary.rpc('dev.node.list', 6401, {});
      const list = nl.json?.result?.nodes || [];
      return list.some((n) => n.device_id === primary.deviceId && n.online) &&
        list.some((n) => n.device_id === follower.deviceId && n.online) &&
        list.some((n) => n.device_id === offlineNode.deviceId && n.online);
    }, 20_000, '3 online cluster nodes on Primary');

    // Run live harness probe + dev.node.update on Follower & OfflineNode AFTER pairing so Primary receives
    // their harnesses_json -> can_run_bot=true and distinct display names (BF-795 working-device filter!)
    assert.equal((await primary.rpc('dev.node.update', 6403, { device_id: primary.deviceId, name: 'Primary-B1' })).json.ok, true);
    assert.equal((await follower.rpc('tool.diag.harness', 5712, { vendor: 'deepseek', custom_path: acpBin, force: true })).json.ok, true);
    assert.equal((await follower.rpc('dev.node.update', 6403, { device_id: follower.deviceId, name: 'Follower-B1' })).json.ok, true);
    assert.equal((await offlineNode.rpc('tool.diag.harness', 5712, { vendor: 'deepseek', custom_path: acpBin, force: true })).json.ok, true);
    assert.equal((await offlineNode.rpc('dev.node.update', 6403, { device_id: offlineNode.deviceId, name: 'Offline-B1' })).json.ok, true);
    await waitForCondition(async () => {
      const nl = await primary.rpc('dev.node.list', 6401, {});
      const list = nl.json?.result?.nodes || [];
      return list.some((n) => n.device_id === primary.deviceId && n.can_run_bot === true) &&
        list.some((n) => n.device_id === follower.deviceId && n.can_run_bot === true) &&
        list.some((n) => n.device_id === offlineNode.deviceId && n.can_run_bot === true);
    }, 15_000, 'all 3 nodes can_run_bot=true on Primary');

    // Create project + deepseek bot + dm_human conv
    const projRes = await primary.rpc('chat.proj.create', 5890, { name: 'T3-B1-Dual', desc: 'Dual layout 6427', work_dir: primary.dataDir });
    const projId = Number(projRes.json.result?.id ?? 0);
    const botRes = await primary.rpc('chat.bot.create', 5899, { proj_id: projId, name: 'B1-Dual-Bot', role: 'worker', vendor: 'deepseek', model: 'deepseek-chat' });
    const botId = Number(botRes.json.result?.id ?? 0);
    const snap0 = await primary.rpc('chat.snapshot', 5914, {});
    const createdBot = (snap0.json.result?.bots || []).find((b) => Number(b.id) === botId);
    let convId = Number(createdBot?.dm_conv_id ?? 0);
    if (!convId) {
      const cRes = await primary.rpc('chat.conv.create', 5907, { proj_id: projId, kind: 'dm_human', title: 'B1-Dual-Bot', is_group: false, member_bot_ids: [botId], bots: [botId] });
      convId = Number(cRes.json.result?.id ?? 0);
    }
    assert.ok(convId > 0);

    // Ensure BF-795 working-device list authorizes all 3 cluster nodes for botId
    await primary.rpc('bot.managed_devices.set', 6429, {
      bot_id: botId,
      device_ids: [primary.deviceId, follower.deviceId, offlineNode.deviceId],
    }).catch(() => undefined);

    // Seed 1 initial message so chat view renders cleanly
    await primary.rpc('chat.msg.send', 5910, {
      conv_id: convId, text: 'Initial message for dual-layout B1 6427 verification',
      delivery_mode: 'auto', client_msg_id: `b1-init-${crypto.randomBytes(3).toString('hex')}`, sender_type: 'human',
    });

    proxyServer = await startCapturingDistProxy(DIST_DIR, primary.httpPort, wireCapture, proxyControl);
    const proxyOrigin = `http://127.0.0.1:${proxyServer.port}`;
    const proxyWsUrl = `ws://127.0.0.1:${proxyServer.port}/ws`;
    const cdpPort = await getFreePort();

    chromeChild = spawn(
      CHROME_BIN,
      [
        '--headless=new', '--disable-gpu', '--no-first-run', '--no-default-browser-check',
        `--remote-debugging-port=${cdpPort}`, `--user-data-dir=${chromeProfileDir}`,
        '--window-size=1180,760', 'about:blank',
      ],
      { stdio: ['ignore', 'pipe', 'pipe'] },
    );

    const pageTarget = await waitForCdpPageTarget(cdpPort, 20_000);
    cdp = new CdpClient(pageTarget.webSocketDebuggerUrl);
    await cdp.connect(10_000);

    await cdp.send('Page.addScriptToEvaluateOnNewDocument', {
      source: `
        window.__bfWsSent6427 = 0;
        const _origWsSend = WebSocket.prototype.send;
        WebSocket.prototype.send = function(data) {
          try {
            if (typeof data === 'string' && (data.includes('bot.exec_device.switch') || data.includes('"linkId":6427'))) {
              window.__bfWsSent6427 += 1;
            }
          } catch {}
          return _origWsSend.call(this, data);
        };
        window.bfHost = {
          apiBaseUrl: ${JSON.stringify(proxyOrigin)},
          wsUrl: ${JSON.stringify(proxyWsUrl)},
          authToken: ${JSON.stringify(primary.token)},
          hostPlatform: 'ios',
          formFactor: 'phone',
          isControlOnly: true,
          primaryDeviceName: 'Primary-B1'
        };
      `,
    });

    // Navigate in Compact viewport (390x844) first so CompactShell mounts & we open B1-Dual-Bot deterministically
    await cdp.send('Emulation.setDeviceMetricsOverride', { width: 390, height: 844, deviceScaleFactor: 2, mobile: true });
    console.error('[B1] 3 nodes online & Chrome connected, navigating to proxy');
    await cdp.send('Page.navigate', { url: proxyOrigin });

    await cdp.waitFor(
      `Boolean(document.querySelector('[data-testid="phone-shell"]') && document.querySelector('[data-testid="phone-nav-bots"]'))`,
      { timeoutMs: 20_000, label: 'CompactShell mounted with hydrated real core data' },
    );
    console.error('[B1] CompactShell mounted, opening bot conv');
    await cdp.click('[data-testid="phone-nav-bots"]');
    await cdp.waitFor(`Boolean(document.querySelector('[data-testid="phone-bot-row-${botId}"] .ph-bot-main'))`, { timeoutMs: 10_000, label: 'bot row visible' });
    await cdp.click(`[data-testid="phone-bot-row-${botId}"] .ph-bot-main`);
    await cdp.waitFor(`Boolean(document.querySelector('[data-testid="phone-chat-host-pill"]'))`, { timeoutMs: 10_000, label: 'compact chat opened' });

    async function setLayout(layout) {
      proxyControl.currentLayout = layout;
      if (layout === 'wide') {
        await cdp.send('Emulation.setDeviceMetricsOverride', { width: 1180, height: 760, deviceScaleFactor: 2, mobile: false });
        await cdp.waitFor(`Boolean(document.querySelector('[data-testid="composer-model-trigger"]'))`, { timeoutMs: 10_000, label: 'wide composer-model-trigger' });
      } else {
        await cdp.send('Emulation.setDeviceMetricsOverride', { width: 390, height: 844, deviceScaleFactor: 2, mobile: true });
        await cdp.waitFor(`Boolean(document.querySelector('[data-testid="phone-chat-host-pill"]'))`, { timeoutMs: 10_000, label: 'compact phone-chat-host-pill' });
      }
      await sleep(200);
    }

    async function openExecPicker(layout) {
      if (layout === 'wide') {
        const listOpen = await cdp.eval(`Boolean(document.querySelector('[data-testid="composer-exec-device-list"]'))`);
        if (!listOpen) {
          const toggleVis = await cdp.eval(`Boolean(document.querySelector('[data-testid="composer-exec-device-toggle"]'))`);
          if (!toggleVis) {
            await cdp.click('[data-testid="composer-model-trigger"]');
          }
          await cdp.click('[data-testid="composer-exec-device-toggle"]');
        }
      } else {
        const listOpen = await cdp.eval(`Boolean(document.querySelector('[data-testid="composer-exec-device-list"]'))`);
        if (!listOpen) {
          await cdp.click('[data-testid="phone-chat-host-pill"]');
        }
      }
      await cdp.waitFor(`Boolean(document.querySelector('[data-testid="composer-exec-device-list"]'))`, { timeoutMs: 8_000, label: `${layout} exec device list open` });
    }

    async function closeExecPicker(layout) {
      const listOpen = await cdp.eval(`Boolean(document.querySelector('[data-testid="composer-exec-device-list"]'))`);
      if (!listOpen) return;
      if (layout === 'wide') {
        await cdp.click('[data-testid="composer-model-trigger"]');
      } else {
        await cdp.click('[data-testid="phone-chat-host-pill"]');
      }
      await sleep(150);
    }

    async function triggerBusyTurn(holdMs, label) {
      const r = await primary.rpc('chat.msg.send', 5910, {
        conv_id: convId,
        text: `[HOLD_MS=${holdMs}] ${label}`,
        delivery_mode: 'auto',
        client_msg_id: `b1-${label}-${crypto.randomBytes(3).toString('hex')}`,
        sender_type: 'human',
        target_bot_id: botId,
      });
      assert.equal(r.json.ok, true);
      await waitForCondition(() => isTurnActive(primary, convId), 8_000, `busy turn ${label}`);
      await sleep(250);
    }

    async function waitIdle(label) {
      await waitForCondition(async () => !(await isTurnActive(primary, convId)), 12_000, `idle ${label}`);
      await sleep(200);
    }

    async function ensureBoundToPrimary() {
      const snap = await getBotSnap(primary, botId);
      if (snap.execDeviceId !== primary.deviceId) {
        const back = await primary.rpc('bot.exec_device.switch', 6427, {
          bot_id: botId, target_device_id: primary.deviceId, mode: 'reject', expected_bind_epoch: snap.bindEpoch,
        });
        assert.equal(back.json.ok, true, `restore primary failed: ${JSON.stringify(back.json)}`);
        await waitForCondition(async () => (await getBotSnap(primary, botId)).execDeviceId === primary.deviceId, 5_000, 'restored primary');
        await sleep(300);
      }
    }

    async function runAllSixBranchesInLayout(layout, offlineNodeRef) {
      const otherLayout = layout === 'wide' ? 'compact' : 'wide';
      await setLayout(layout);
      await ensureBoundToPrimary();
      const layoutReport = { layout, branches: {} };

      // -----------------------------------------------------------------------
      // M08-b: Idle UI click Primary -> Follower (+1 epoch) + Dual-View Sync Proof!
      // -----------------------------------------------------------------------
      const beforeB = await getBotSnap(primary, botId);
      await openExecPicker(layout);
      await cdp.click(`[data-testid="composer-exec-device-item-${follower.deviceId}"]`);
      const afterB = await waitForCondition(async () => {
        const s = await getBotSnap(primary, botId);
        return s.execDeviceId === follower.deviceId && s.bindEpoch === beforeB.bindEpoch + 1 ? s : null;
      }, 8_000, `${layout} M08-b committed`);
      // Synchronized dual-view check: switch to OTHER layout without reload and verify label reflects Follower-B1!
      await setLayout(otherLayout);
      const otherLabel = otherLayout === 'compact'
        ? await cdp.waitFor(
            `(() => { const t = document.querySelector('[data-testid="phone-chat-host-pill"]')?.textContent || ''; return t.includes('Follower-B1') ? t : null; })()`,
            { timeoutMs: 8_000, label: 'compact pill synchronized to Follower-B1' },
          )
        : await (async () => {
            await openExecPicker('wide');
            const t = await cdp.waitFor(
              `(() => { const el = document.querySelector('[data-testid="composer-exec-device-toggle"] .bf-cmp-dev-acc-cur'); return el && el.textContent.includes('Follower-B1') ? el.textContent : null; })()`,
              { timeoutMs: 8_000, label: 'wide exec label synchronized to Follower-B1' },
            );
            await closeExecPicker('wide');
            return t;
          })();
      await setLayout(layout);
      layoutReport.branches.M08_b = {
        status: 'PASS',
        epochBefore: beforeB.bindEpoch,
        epochAfter: afterB.bindEpoch,
        syncedOtherLayout: otherLayout,
        syncedLabel: String(otherLabel).trim(),
      };

      // Switch back to Primary via UI click so busy turns run on Primary
      await openExecPicker(layout);
      await cdp.click(`[data-testid="composer-exec-device-item-${primary.deviceId}"]`);
      await waitForCondition(async () => (await getBotSnap(primary, botId)).execDeviceId === primary.deviceId, 8_000, `${layout} back to Primary`);
      await sleep(250);

      // -----------------------------------------------------------------------
      // M08-a: Busy UI Cancel -> 0 outbound 6427 HTTP & WS frames, binding & turn unchanged
      // -----------------------------------------------------------------------
      const beforeA = await getBotSnap(primary, botId);
      await triggerBusyTurn(2500, `${layout}-m08a`);
      const http6427BeforeA = wireCapture.filter((w) => w.linkId === 6427 || w.method === 'bot.exec_device.switch').length;
      const ws6427BeforeA = Number(await cdp.eval('window.__bfWsSent6427 || 0'));
      await openExecPicker(layout);
      await cdp.click(`[data-testid="composer-exec-device-item-${follower.deviceId}"]`);
      await cdp.waitFor(`Boolean(document.querySelector('[data-testid="exec-switch-choice-cancel"]'))`, { timeoutMs: 8_000, label: `${layout} M08-a busy confirm` });
      await cdp.click('[data-testid="exec-switch-choice-cancel"]');
      await cdp.waitFor(`!document.querySelector('[data-testid="exec-switch-busy-confirm"]')`, { timeoutMs: 5_000, label: `${layout} M08-a confirm closed` });
      await sleep(200);
      const http6427AfterA = wireCapture.filter((w) => w.linkId === 6427 || w.method === 'bot.exec_device.switch').length;
      const ws6427AfterA = Number(await cdp.eval('window.__bfWsSent6427 || 0'));
      assert.equal(http6427AfterA - http6427BeforeA, 0, `${layout} M08-a Cancel MUST emit 0 HTTP 6427`);
      assert.equal(ws6427AfterA - ws6427BeforeA, 0, `${layout} M08-a Cancel MUST emit 0 WS 6427`);
      assert.equal(await isTurnActive(primary, convId), true, `${layout} M08-a turn must remain active`);
      await waitIdle(`${layout}-m08a`);
      const afterA = await getBotSnap(primary, botId);
      assert.equal(afterA.bindEpoch, beforeA.bindEpoch);
      layoutReport.branches.M08_a = { status: 'PASS', http6427Delta: 0, ws6427Delta: 0, epochUnchanged: afterA.bindEpoch };

      // -----------------------------------------------------------------------
      // M08-c: Busy UI Reject -> real -209022 on wire + visible UI error banner + turn preserved
      // -----------------------------------------------------------------------
      const beforeC = await getBotSnap(primary, botId);
      await triggerBusyTurn(2500, `${layout}-m08c`);
      await openExecPicker(layout);
      await cdp.click(`[data-testid="composer-exec-device-item-${follower.deviceId}"]`);
      await cdp.waitFor(`Boolean(document.querySelector('[data-testid="exec-switch-choice-reject"]'))`, { timeoutMs: 8_000, label: `${layout} M08-c busy confirm` });
      await cdp.click('[data-testid="exec-switch-choice-reject"]');
      const errTextC = await cdp.waitFor(
        `document.querySelector('[data-testid="composer-exec-device-error"]')?.textContent?.trim() || null`,
        { timeoutMs: 8_000, label: `${layout} M08-c visible error feedback` },
      );
      const last6427C = wireCapture.filter((w) => w.linkId === 6427 || w.method === 'bot.exec_device.switch').slice(-1)[0];
      assert.equal(last6427C?.response?.error?.code, -209022, `${layout} M08-c wire must be -209022, got ${JSON.stringify(last6427C)}`);
      assert.equal(await isTurnActive(primary, convId), true, `${layout} M08-c turn must stay alive`);
      await waitIdle(`${layout}-m08c`);
      const afterC = await getBotSnap(primary, botId);
      assert.equal(afterC.bindEpoch, beforeC.bindEpoch);
      layoutReport.branches.M08_c = { status: 'PASS', errorCode: -209022, uiErrorFeedback: errTextC };

      // -----------------------------------------------------------------------
      // M08-d: Busy UI wait_idle -> real state="pending" + visible UI notice -> auto-commits after turn idle
      // -----------------------------------------------------------------------
      const beforeD = await getBotSnap(primary, botId);
      await triggerBusyTurn(2400, `${layout}-m08d`);
      await openExecPicker(layout);
      await cdp.click(`[data-testid="composer-exec-device-item-${follower.deviceId}"]`);
      await cdp.waitFor(`Boolean(document.querySelector('[data-testid="exec-switch-choice-wait-idle"]'))`, { timeoutMs: 8_000, label: `${layout} M08-d busy confirm` });
      await cdp.click('[data-testid="exec-switch-choice-wait-idle"]');
      const noticeTextD = await cdp.waitFor(
        `document.querySelector('[data-testid="composer-exec-device-notice"]')?.textContent?.trim() || null`,
        { timeoutMs: 8_000, label: `${layout} M08-d visible pending notice` },
      );
      const last6427D = wireCapture.filter((w) => w.linkId === 6427 || w.method === 'bot.exec_device.switch').slice(-1)[0];
      assert.equal(last6427D?.response?.result?.state, 'pending', `${layout} M08-d wire must be pending, got ${JSON.stringify(last6427D)}`);
      const afterD = await waitForCondition(async () => {
        const s = await getBotSnap(primary, botId);
        return s.execDeviceId === follower.deviceId && s.bindEpoch === beforeD.bindEpoch + 1 ? s : null;
      }, 15_000, `${layout} M08-d auto-commit after turn finishes`);
      layoutReport.branches.M08_d = {
        status: 'PASS',
        wireState: 'pending',
        uiNoticeFeedback: noticeTextD,
        epochBefore: beforeD.bindEpoch,
        epochAfter: afterD.bindEpoch,
      };
      await closeExecPicker(layout);
      await ensureBoundToPrimary();

      // -----------------------------------------------------------------------
      // M08-e: Busy UI stop_now -> interrupts 5s turn immediately & commits (+1)
      // -----------------------------------------------------------------------
      const beforeE = await getBotSnap(primary, botId);
      await triggerBusyTurn(5000, `${layout}-m08e`);
      await openExecPicker(layout);
      await cdp.click(`[data-testid="composer-exec-device-item-${follower.deviceId}"]`);
      await cdp.waitFor(`Boolean(document.querySelector('[data-testid="exec-switch-choice-stop-now"]'))`, { timeoutMs: 8_000, label: `${layout} M08-e busy confirm` });
      const stopT0 = Date.now();
      await cdp.click('[data-testid="exec-switch-choice-stop-now"]');
      const afterE = await waitForCondition(async () => {
        const s = await getBotSnap(primary, botId);
        return s.execDeviceId === follower.deviceId && s.bindEpoch === beforeE.bindEpoch + 1 ? s : null;
      }, 6_000, `${layout} M08-e immediate commit`);
      const stopElapsedMs = Date.now() - stopT0;
      await sleep(350);
      assert.equal(await isTurnActive(primary, convId), false, `${layout} M08-e turn MUST be cancelled`);
      assert.ok(stopElapsedMs < 3500, `${layout} M08-e stop_now took too long (${stopElapsedMs}ms)`);
      layoutReport.branches.M08_e = {
        status: 'PASS',
        stopElapsedMs,
        turnCancelled: true,
        epochBefore: beforeE.bindEpoch,
        epochAfter: afterE.bindEpoch,
      };
      await closeExecPicker(layout);
      await ensureBoundToPrimary();

      // -----------------------------------------------------------------------
      // M08-f(1): Real UI Stale CAS (-209004) — pause server WS push briefly, bump epoch
      //           externally on Primary (+2), click Follower in Chrome UI -> core returns -209004
      //           -> UI renders error feedback & auto-refreshes!
      // -----------------------------------------------------------------------
      await openExecPicker(layout);
      proxyControl.holdServerWsPush = true;
      const beforeF1 = await getBotSnap(primary, botId);
      // External concurrent switch Primary->Follower->Primary bumps bind_epoch by +2 while UI still holds beforeF1.bindEpoch
      const ext1 = await primary.rpc('bot.exec_device.switch', 6427, { bot_id: botId, target_device_id: follower.deviceId, mode: 'reject', expected_bind_epoch: beforeF1.bindEpoch });
      assert.equal(ext1.json.ok, true, `ext1 failed: ${JSON.stringify(ext1.json)}`);
      const midF1 = await waitForCondition(async () => {
        const s = await getBotSnap(primary, botId);
        return s.execDeviceId === follower.deviceId && s.bindEpoch === beforeF1.bindEpoch + 1 ? s : null;
      }, 5_000, `${layout} ext1 persisted`);
      const ext2 = await primary.rpc('bot.exec_device.switch', 6427, { bot_id: botId, target_device_id: primary.deviceId, mode: 'reject', expected_bind_epoch: midF1.bindEpoch });
      assert.equal(ext2.json.ok, true, `ext2 failed: ${JSON.stringify(ext2.json)}`);
      await waitForCondition(async () => {
        const s = await getBotSnap(primary, botId);
        return s.execDeviceId === primary.deviceId && s.bindEpoch === beforeF1.bindEpoch + 2 ? s : null;
      }, 5_000, `${layout} ext2 persisted`);
      await cdp.click(`[data-testid="composer-exec-device-item-${follower.deviceId}"]`);
      const errTextF1 = await cdp.waitFor(
        `document.querySelector('[data-testid="composer-exec-device-error"]')?.textContent?.trim() || null`,
        { timeoutMs: 8_000, label: `${layout} M08-f(1) stale CAS UI error` },
      );
      proxyServer.flushHeldWs();
      const last6427F1 = wireCapture.filter((w) => w.linkId === 6427 || w.method === 'bot.exec_device.switch').slice(-1)[0];
      assert.equal(last6427F1?.response?.error?.code, -209004, `${layout} M08-f(1) wire must be -209004, got ${JSON.stringify(last6427F1)}`);
      const afterF1 = await getBotSnap(primary, botId);
      assert.equal(afterF1.bindEpoch, beforeF1.bindEpoch + 2, `${layout} M08-f(1) binding must stay unchanged`);
      layoutReport.branches.M08_f_stale_cas = { status: 'PASS', errorCode: -209004, uiErrorFeedback: errTextF1 };
      // Allow UI's automatic refreshCluster() from stale CAS recovery to settle before M08-f(2)
      await closeExecPicker(layout);
      await sleep(500);

      // -----------------------------------------------------------------------
      // M08-f(2): Real UI Registered Offline 3rd Node (-209007) — while OfflineNode is visible
      //           as online in open picker, pause WS push, cleanly SIGTERM OfflineNode (verified
      //           offline on Primary), click OfflineNode in Chrome UI -> core returns -209007
      //           -> UI renders error feedback & keeps binding unchanged!
      // -----------------------------------------------------------------------
      await openExecPicker(layout);
      await cdp.waitFor(
        `(() => { const b = document.querySelector('[data-testid="composer-exec-device-item-${offlineNodeRef.deviceId}"]'); return b && !b.disabled; })()`,
        { timeoutMs: 8_000, label: `${layout} OfflineNode button enabled before TOCTOU shutdown` },
      );
      proxyControl.holdServerWsPush = true;
      const beforeF2 = await getBotSnap(primary, botId);
      await offlineNodeRef.stopAndVerifyClean();
      await waitForCondition(async () => {
        const nl = await primary.rpc('dev.node.list', 6401, {});
        const o = (nl.json?.result?.nodes || []).find((n) => n.device_id === offlineNodeRef.deviceId);
        return o && o.online === false ? o : null;
      }, 15_000, `${layout} OfflineNode marked offline on Primary`);

      await cdp.click(`[data-testid="composer-exec-device-item-${offlineNodeRef.deviceId}"]`);
      const errTextF2 = await cdp.waitFor(
        `document.querySelector('[data-testid="composer-exec-device-error"]')?.textContent?.trim() || null`,
        { timeoutMs: 8_000, label: `${layout} M08-f(2) offline node UI error` },
      );
      proxyServer.flushHeldWs();
      const last6427F2 = wireCapture.filter((w) => w.linkId === 6427 || w.method === 'bot.exec_device.switch').slice(-1)[0];
      assert.equal(last6427F2?.response?.error?.code, -209007, `${layout} M08-f(2) wire must be -209007, got ${JSON.stringify(last6427F2)}`);
      const afterF2 = await getBotSnap(primary, botId);
      assert.equal(afterF2.bindEpoch, beforeF2.bindEpoch);
      layoutReport.branches.M08_f_offline_node = { status: 'PASS', errorCode: -209007, uiErrorFeedback: errTextF2 };
      await closeExecPicker(layout);

      return layoutReport;
    }

    // Run ALL 6 branches in WIDE (1180x760)
    console.error('[B1] starting WIDE all-6');
    const wideReport = await runAllSixBranchesInLayout('wide', offlineNode);
    console.log('B1_WIDE_ALL6 PASS', JSON.stringify(wideReport.branches));

    // Re-start OfflineNode cleanly using same dataDir so Compact layout ALSO tests genuine TOCTOU registered offline -209007!
    console.error('[B1] restarting OfflineNode for COMPACT all-6');
    offlineNode = await startCoreNode(coreBin, runDir, 'offline_node_2', {
      dataDir: offlineBoot.dataDir,
      syncSeeds: `127.0.0.1:${primary.httpPort}`,
    });
    nodes.push(offlineNode);
    await waitForCondition(async () => {
      const nl = await primary.rpc('dev.node.list', 6401, {});
      return (nl.json?.result?.nodes || []).some((n) => n.device_id === offlineNode.deviceId && n.online === true);
    }, 15_000, 'OfflineNode back online for Compact M08-f(2)');
    assert.equal((await offlineNode.rpc('tool.diag.harness', 5712, { vendor: 'deepseek', custom_path: acpBin, force: true })).json.ok, true);
    assert.equal((await offlineNode.rpc('dev.node.update', 6403, { device_id: offlineNode.deviceId, name: 'Offline-B1' })).json.ok, true);
    await waitForCondition(async () => {
      const nl = await primary.rpc('dev.node.list', 6401, {});
      return (nl.json?.result?.nodes || []).some((n) => n.device_id === offlineNode.deviceId && n.online === true && n.can_run_bot === true);
    }, 15_000, 'OfflineNode can_run_bot=true for Compact M08-f(2)');
    // Wait for Chrome UI clusterStore to refresh & mark OfflineNode online again
    await setLayout('compact');
    await openExecPicker('compact');
    await cdp.eval(`window.dispatchEvent(new Event('focus'))`);
    await closeExecPicker('compact');
    await sleep(600);

    // Run ALL 6 branches in COMPACT (390x844)
    const compactReport = await runAllSixBranchesInLayout('compact', offlineNode);
    console.log('B1_COMPACT_ALL6 PASS', JSON.stringify(compactReport.branches));

    assert.equal(cdp.pageErrors.length, 0, `Chrome page errors: ${JSON.stringify(cdp.pageErrors)}`);

    await cdp.close();
    cdp = null;
    chromeChild.kill('SIGTERM');
    chromeChild = null;
    await proxyServer.close();
    proxyServer = null;

    await follower.stopAndVerifyClean();
    await primary.stopAndVerifyClean();

    const finalReport = {
      schema: 'bf.t3.b1_6427_dual_layout_cdp.v1',
      chromeBin: CHROME_BIN,
      coreBin,
      core_bin_sha256: coreBinSha256,
      ...(beCommitSha ? { be_commit_sha: beCommitSha } : {}),
      doubles: 'partial',
      responderInventory,
      layouts: { wide: wideReport, compact: compactReport },
      chromePageErrors: 0,
      capturedWireFrames: wireCapture.length,
      leakedBytesZeroVerifiedNodes: 3,
    };

    if (outDir) {
      fs.mkdirSync(outDir, { recursive: true });
      const metaHeader = {
        record_type: 'provenance',
        schema: finalReport.schema,
        core_bin_path: coreBin,
        core_bin_sha256: coreBinSha256,
        ...(beCommitSha ? { be_commit_sha: beCommitSha } : {}),
        doubles: 'partial',
        responderInventory,
      };
      fs.writeFileSync(
        path.join(outDir, 't3_b1_dual_layout_6427_wire.jsonl'),
        [JSON.stringify(metaHeader), ...wireCapture.map((w) => JSON.stringify(w))].join('\n') + '\n',
        'utf8',
      );
      fs.writeFileSync(
        path.join(outDir, 't3_b1_dual_layout_6427_report.json'),
        JSON.stringify(finalReport, null, 2) + '\n',
        'utf8',
      );
    }

    console.log(
      `T3_CORE_B1_6427_DUAL_LAYOUT_CDP PASS ${JSON.stringify({
        core_bin_sha256: coreBinSha256,
        doubles: 'partial',
        wideBranchesPass: Object.keys(wideReport.branches).length,
        compactBranchesPass: Object.keys(compactReport.branches).length,
        capturedWireFrames: wireCapture.length,
        chromePageErrors: 0,
        leakedBytesZeroVerifiedNodes: 3,
      })}`,
    );
  } catch (err) {
    console.error('[B1] CAUGHT ERROR:', err);
    if (chromeChild) chromeChild.kill('SIGKILL');
    if (cdp) await Promise.race([cdp.close().catch(() => undefined), sleep(1000)]);
    if (proxyServer) await Promise.race([proxyServer.close().catch(() => undefined), sleep(1000)]);
    for (const n of nodes) await n.forceKill();
    throw err;
  } finally {
    fs.rmSync(runDir, { recursive: true, force: true });
  }
}

main().catch((err) => {
  console.error('T3_CORE_B1_6427_DUAL_LAYOUT_CDP FAIL:', err);
  process.exit(1);
});

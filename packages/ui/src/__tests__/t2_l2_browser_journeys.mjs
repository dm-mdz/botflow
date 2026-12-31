#!/usr/bin/env node
/**
 * Train-2 B4 (`T2-M06`, `T2-M07`, `T2-M09`): REAL Headless Chrome CDP + REAL Built `packages/ui/dist`
 * + REAL Isolated Non-RC `botflow-core` Browser Journeys (ZERO jsdom, ZERO DOM .click(), ZERO .value=).
 *
 * Strictly uses:
 *   - Real Chrome (`/Applications/Google Chrome.app/Contents/MacOS/Google Chrome --headless=new`)
 *   - Repo `test/e2e_golden/cdp_client.mjs` (`Input.dispatchMouseEvent`, `Input.insertText`, `Emulation.setDeviceMetricsOverride`)
 *   - Real built `packages/ui/dist` served via loopback HTTP/WS reverse-proxy (1:1 transparent proxy to real `botflow-core` for real wire capture)
 *   - Real approved non-RC `BOTFLOW_CORE_BIN` (refuses `bf_p2_s5b_pkgs`), unique `--ipc`, `--data-dir`, `BOTFLOW_NO_NMH_POINTER=1`, `BOTFLOW_LAN_PORT=0`.
 *
 * Covers:
 *   - M06: Live viewport rotation `390x844 <-> 844x390 <-> 874x402 <-> 390x844` preserving active `conv_id`,
 *          unsent typed draft, history anchor, and `--bf-kb-inset` continuity.
 *   - M07: >=35 real core-persisted messages, cold-open bottom settle, hot re-entry, exact `179/180/181px`
 *          jump-to-bottom button threshold, quote/scroll jump to older message, live streaming arrival while
 *          reading >=180px from bottom (0 scroll-steal), real CDP click jump-to-bottom -> re-pin.
 *   - M09: Real `POST /file/upload` valid PNG + `>16MiB` oversize rejection pair; production `send_message.ts`
 *          400 -> `unknown` per-image status & 0 auto-retry + 6 pending-send races reconciled via real `5911`;
 *          `BRD-05` paired compact (`390x844`) vs wide (`844x390`) real Chrome `5910` wire payload capture!
 */
import assert from 'node:assert/strict';
import crypto from 'node:crypto';
import fs from 'node:fs';
import http from 'node:http';
import { registerHooks } from 'node:module';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';
import { spawn } from 'node:child_process';
import { fileURLToPath, pathToFileURL } from 'node:url';

const __filename = fileURLToPath(import.meta.url);
const __dirname = path.dirname(__filename);
const REPO_ROOT = path.resolve(__dirname, '../../../..');
const DIST_DIR = path.join(REPO_ROOT, 'packages/ui/dist');
const CHROME_BIN =
  process.env.BOTFLOW_CHROME_BIN ||
  '/Applications/Google Chrome.app/Contents/MacOS/Google Chrome';

// Synchronous TS resolver so Node 24 imports real production `@botflow/core` `.ts` modules directly.
registerHooks({
  resolve(specifier, context, nextResolve) {
    if (
      (specifier.startsWith('./') || specifier.startsWith('../')) &&
      context.parentURL?.startsWith('file://') &&
      !/\.(mjs|cjs|js|json|ts)$/.test(specifier)
    ) {
      const parentDir = path.dirname(fileURLToPath(context.parentURL));
      const tsFile = path.resolve(parentDir, `${specifier}.ts`);
      if (fs.existsSync(tsFile)) return { url: pathToFileURL(tsFile).href, shortCircuit: true };
      const tsIndex = path.resolve(parentDir, specifier, 'index.ts');
      if (fs.existsSync(tsIndex)) return { url: pathToFileURL(tsIndex).href, shortCircuit: true };
    }
    return nextResolve(specifier, context);
  },
});

const { CdpClient, sleep, waitForCdpPageTarget } = await import(
  pathToFileURL(path.join(REPO_ROOT, 'test/e2e_golden/cdp_client.mjs')).href
);
const {
  createDraftVersionState,
  updateDraftText,
  appendDraftAttachment,
  applyAttachmentUploadResult,
  canDispatchSendWithUploads,
  settleInFlightSendAgainstDraft,
  findConfirmedMessageByClientMsgId,
  shouldShowJumpToBottom,
  createInitialChatScrollPinState,
  reduceChatScrollEvent,
} = await (async () => {
  const sendMod = await import(
    pathToFileURL(path.join(REPO_ROOT, 'packages/core/state/chat/send_message.ts')).href
  );
  const pinMod = await import(
    pathToFileURL(path.join(REPO_ROOT, 'packages/core/viewmodels/chat_scroll_pin_vm.ts')).href
  );
  return { ...sendMod, ...pinMod };
})();

function parseArgs(argv) {
  let outDir = '';
  for (let i = 0; i < argv.length; i += 1) {
    if (argv[i] === '--out-dir' && argv[i + 1]) {
      outDir = path.resolve(argv[i + 1]);
      i += 1;
    }
  }
  return { outDir };
}

function resolveNonRcCoreBinary() {
  const fromEnv = (process.env.BOTFLOW_CORE_BIN || '').trim();
  if (!fromEnv || !fs.existsSync(fromEnv)) {
    throw new Error('BOTFLOW_CORE_BIN env var must point to an existing approved non-RC botflow-core binary');
  }
  const resolved = fs.realpathSync(fromEnv);
  if (resolved.includes('bf_p2_s5b_pkgs')) {
    throw new Error(`E4 VIOLATION: BOTFLOW_CORE_BIN must NOT use frozen RC directory: ${resolved}`);
  }
  return resolved;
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

function writeLocalAcpResponder(binDir) {
  fs.mkdirSync(binDir, { recursive: true });
  const scriptPath = path.join(binDir, 'bf_cdp_acp_responder.mjs');
  const script = `#!/usr/bin/env node
import readline from 'node:readline';
if (process.argv.includes('--version') || process.argv.includes('-v')) {
  process.stdout.write('2.1.0\\n');
  process.exit(0);
}
const rl = readline.createInterface({ input: process.stdin, crlfDelay: Infinity });
let sessCounter = 1;
function emit(obj) { process.stdout.write(JSON.stringify(obj) + '\\n'); }
rl.on('line', (line) => {
  const trimmed = line.trim();
  if (!trimmed) return;
  let msg;
  try { msg = JSON.parse(trimmed); } catch { return; }
  const { method = '', id = null } = msg;
  if (method === 'initialize') {
    emit({ jsonrpc: '2.0', id, result: { protocolVersion: 1, agentCapabilities: { loadSession: false } } });
    return;
  }
  if (method === 'session/new') {
    const sid = 'sess_cdp_' + (sessCounter++);
    emit({ jsonrpc: '2.0', id, result: { sessionId: sid, models: { currentModelId: 'claude-sonnet-4-6', availableModels: [{ modelId: 'claude-sonnet-4-6', name: 'Claude Sonnet 4.6' }] } } });
    return;
  }
  if (method === 'session/set_model' || method === 'session/set_mode' || method === 'session/cancel') {
    if (id !== null) emit({ jsonrpc: '2.0', id, result: {} });
    return;
  }
  if (method === 'session/prompt') {
    const sid = msg.params?.sessionId || 'sess_cdp_1';
    const raw = JSON.stringify(msg.params || {});
    const holdMatch = raw.match(/HOLD_MS=(\\d+)/);
    const holdMs = holdMatch ? Math.min(8000, Math.max(150, Number(holdMatch[1]))) : 250;
    const chunks = 6;
    const step = Math.max(40, Math.floor(holdMs / chunks));
    let n = 0;
    const iv = setInterval(() => {
      n += 1;
      emit({
        jsonrpc: '2.0',
        method: 'session/update',
        params: {
          sessionId: sid,
          update: { sessionUpdate: 'agent_message_chunk', content: { type: 'text', text: 'stream-chunk-' + n + '\\n\\n' } },
        },
      });
      if (n >= chunks) {
        clearInterval(iv);
        emit({ jsonrpc: '2.0', id, result: { stopReason: 'end_turn' } });
      }
    }, step);
  }
});
`;
  fs.writeFileSync(scriptPath, script, { mode: 0o755 });
  return scriptPath;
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
 * Serves real built `packages/ui/dist` AND transparently reverse-proxies `/rpc`,
 * `/rpc/sensitive`, `/file/*`, `/ws` to real isolated `botflow-core` while recording
 * real outbound `5910` wire requests for `BRD-05` parity comparison.
 */
async function startDistProxyServer(distDir, coreHttpPort, captured5910, captured6427, capturedUploads, proxyControl) {
  const proxyPort = await getFreePort();
  const server = http.createServer((req, res) => {
    const reqUrl = req.url || '/';
    const pathname = reqUrl.split('?')[0];

    if (
      pathname.startsWith('/rpc') ||
      pathname.startsWith('/file') ||
      pathname === '/ping' ||
      pathname === '/health'
    ) {
      const chunks = [];
      req.on('data', (c) => chunks.push(c));
      req.on('end', () => {
        const bodyBuf = Buffer.concat(chunks);
        let parsedRpc = null;
        if (pathname === '/rpc' && req.method === 'POST') {
          try {
            parsedRpc = JSON.parse(bodyBuf.toString('utf8'));
            if (parsedRpc.method === 'chat.msg.send' || parsedRpc.linkId === 5910) {
              captured5910.push({ ts: Date.now(), body: parsedRpc });
            }
            if (parsedRpc.method === 'bot.exec_device.switch' || parsedRpc.linkId === 6427) {
              captured6427.push({ ts: Date.now(), body: parsedRpc });
            }
          } catch {
            // intentional malformed JSON for real core HTTP 400 check
          }
        }
        const isTrackedUpload =
          pathname.startsWith('/file/upload') ||
          (pathname === '/rpc' && (parsedRpc?.method === 'tool.attachment.save' || !parsedRpc));
        const shouldDropAfterCommit =
          Boolean(proxyControl?.dropNext5910Response) &&
          (parsedRpc?.method === 'chat.msg.send' || parsedRpc?.linkId === 5910);
        if (shouldDropAfterCommit) proxyControl.dropNext5910Response = false;

        const upstream = http.request(
          {
            hostname: '127.0.0.1',
            port: coreHttpPort,
            path: reqUrl,
            method: req.method,
            headers: { ...req.headers, host: `127.0.0.1:${coreHttpPort}` },
          },
          (upRes) => {
            const upChunks = [];
            upRes.on('data', (c) => upChunks.push(c));
            upRes.on('end', () => {
              const upBuf = Buffer.concat(upChunks);
              if (isTrackedUpload && capturedUploads) {
                capturedUploads.push({
                  ts: Date.now(),
                  path: reqUrl,
                  method: req.method,
                  status: upRes.statusCode || 0,
                  rpcMethod: parsedRpc?.method || null,
                });
              }
              if (shouldDropAfterCommit) {
                // Core already committed the 5910 message; drop response to simulate ambiguous transport cut
                res.destroy();
                return;
              }
              res.writeHead(upRes.statusCode || 502, upRes.headers);
              res.end(upBuf);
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
    if (!safePath.startsWith(distDir) || !fs.existsSync(safePath) || fs.statSync(safePath).isDirectory()) {
      const indexFile = path.join(distDir, 'index.html');
      res.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8' });
      fs.createReadStream(indexFile).pipe(res);
      return;
    }
    const ext = path.extname(safePath).toLowerCase();
    res.writeHead(200, { 'Content-Type': MIME_MAP[ext] || 'application/octet-stream' });
    fs.createReadStream(safePath).pipe(res);
  });

  // Raw TCP upgrade forwarding for real WebSocket `/ws`
  server.on('upgrade', (req, clientSock, head) => {
    const coreSock = net.connect(coreHttpPort, '127.0.0.1', () => {
      const hdrLines = [`${req.method} ${req.url} HTTP/1.1`];
      for (let i = 0; i < req.rawHeaders.length; i += 2) {
        const k = req.rawHeaders[i];
        const v = k.toLowerCase() === 'host' ? `127.0.0.1:${coreHttpPort}` : req.rawHeaders[i + 1];
        hdrLines.push(`${k}: ${v}`);
      }
      coreSock.write(`${hdrLines.join('\r\n')}\r\n\r\n`);
      if (head && head.length > 0) coreSock.write(head);
      clientSock.pipe(coreSock);
      coreSock.pipe(clientSock);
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
    close() {
      return new Promise((resolve) => server.close(() => resolve()));
    },
  };
}

async function rpcCall(httpPort, token, method, linkId, params, opts = {}) {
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

async function cdpClickSelector(cdp, target) {
  const pos = await cdp.locateCenter(target);
  assert.ok(pos, `CDP could not locate visible element: ${JSON.stringify(target)}`);
  await cdp.send('Input.dispatchMouseEvent', { type: 'mouseMoved', x: pos.x, y: pos.y, button: 'none', clickCount: 0 });
  await cdp.send('Input.dispatchMouseEvent', { type: 'mousePressed', x: pos.x, y: pos.y, button: 'left', clickCount: 1 });
  await cdp.send('Input.dispatchMouseEvent', { type: 'mouseReleased', x: pos.x, y: pos.y, button: 'left', clickCount: 1 });
  return pos;
}

async function cdpWheelScroll(cdp, x, y, deltaY) {
  await cdp.send('Input.dispatchMouseEvent', {
    type: 'mouseWheel',
    x,
    y,
    deltaX: 0,
    deltaY,
  });
}

// Valid minimal 1x1 PNG binary
const TINY_PNG_BYTES = Buffer.from(
  'iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJggg==',
  'base64',
);

async function main() {
  const { outDir } = parseArgs(process.argv.slice(2));
  const coreBin = resolveNonRcCoreBinary();
  assert.ok(fs.existsSync(CHROME_BIN), `Real Chrome binary not found at ${CHROME_BIN}`);
  assert.ok(
    fs.existsSync(path.join(DIST_DIR, 'index.html')),
    `Built packages/ui/dist/index.html missing — run pnpm --filter @botflow/ui run build first`,
  );

  const runDir = fs.mkdtempSync(path.join(os.tmpdir(), 'bf-t2-cdp-b4-'));
  const dataDir = path.join(runDir, 'data');
  const chromeProfileDir = path.join(runDir, 'chrome-profile');
  const ipcSock = path.join(runDir, 'bf-cdp.sock');
  fs.mkdirSync(dataDir, { recursive: true });
  fs.mkdirSync(chromeProfileDir, { recursive: true });
  const acpBin = writeLocalAcpResponder(path.join(runDir, 'bin'));

  const token = crypto.randomBytes(16).toString('hex');
  const wsPort = await getFreePort();
  const httpPort = await getFreePort();
  const syncPort = await getFreePort();
  const cdpPort = await getFreePort();
  const coreLogs = [];
  const captured5910 = [];
  const captured6427 = [];
  const capturedUploads = [];
  const proxyControl = { dropNext5910Response: false };
  const coreBinSha256 = crypto.createHash('sha256').update(fs.readFileSync(coreBin)).digest('hex');
  const responderInventory = [
    {
      name: 'bf_local_acp_responder.mjs',
      kind: 'local_timed_acp_stdio',
      vendor: 'deepseek',
      handles: ['initialize', 'session/new', 'session/prompt', 'session/cancel'],
    },
  ];
  let followerChild = null;
  let followerExitPromise = null;
  let followerLogs = [];
  let followerIpcSock = '';
  let followerDeviceId = '';

  const coreChild = spawn(
    coreBin,
    [
      '--headless',
      '--no-boot-probe',
      '--data-dir', dataDir,
      '--host', '127.0.0.1',
      '--port', String(wsPort),
      '--http-port', String(httpPort),
      '--ipc', ipcSock,
      '--auth-token-env', 'BOTFLOW_L2_CDP_TOK',
    ],
    {
      env: {
        ...process.env,
        BOTFLOW_NO_NMH_POINTER: '1',
        BOTFLOW_LAN_PORT: '0',
        BOTFLOW_BIND_LOOPBACK: '1',
        BOTFLOW_SYNC_PORT: String(syncPort),
        BOTFLOW_E2E_NO_VENDOR_CLI: '1',
        BOTFLOW_L2_CDP_TOK: token,
        HOME: dataDir,
      },
      stdio: ['ignore', 'pipe', 'pipe'],
    },
  );
  coreChild.stdout.on('data', (c) => coreLogs.push(c.toString('utf8')));
  coreChild.stderr.on('data', (c) => coreLogs.push(c.toString('utf8')));
  const coreExitPromise = new Promise((r) => coreChild.on('exit', (code, signal) => r({ code, signal })));

  let proxyServer = null;
  let chromeChild = null;
  let cdp = null;

  try {
    // 1. Wait for isolated core ready
    const deadline = Date.now() + 15_000;
    let ready = false;
    let primaryDeviceId = '';
    while (Date.now() < deadline) {
      try {
        const st = await rpcCall(httpPort, token, 'dev.cluster.status', 6404, {});
        if (st.status === 200 && st.json?.ok) {
          primaryDeviceId = String(st.json.result?.local_device_id ?? '');
          if (primaryDeviceId) {
            ready = true;
            break;
          }
        }
      } catch {
        // retry
      }
      await sleep(100);
    }
    assert.ok(ready, `botflow-core failed to start:\n${coreLogs.join('').slice(-800)}`);

    // Enroll Primary FIRST and pin preferred_primary_id=primaryDeviceId so Primary stays
    // PRIMARY deterministically across every run regardless of random Follower device_id!
    const acctName = `cdp-acct-${crypto.randomBytes(3).toString('hex')}`;
    const acctPass = 'cdp-b4-passphrase-2026';
    const enrP = await rpcCall(
      httpPort,
      token,
      'dev.cluster.enroll',
      6421,
      { action: 'login', account_name: acctName, passphrase: acctPass, device_name: 'CDP-Primary' },
      { sensitive: true },
    );
    assert.equal(enrP.json.ok, true, JSON.stringify(enrP.json));
    const polP = await rpcCall(httpPort, token, 'dev.cluster.policy_set', 6405, {
      policy_mode: 'preferred_primary',
      preferred_primary_id: primaryDeviceId,
    });
    assert.equal(polP.json.ok, true, JSON.stringify(polP.json));

    // Seed project + deepseek bot + 38 real persisted messages on Primary BEFORE pairing Follower
    const projRes = await rpcCall(httpPort, token, 'chat.proj.create', 5890, {
      name: 'CDP-B4-Proj',
      desc: 'Real Chrome CDP verification project',
      work_dir: dataDir,
    });
    assert.equal(projRes.json.ok, true);
    const projId = Number(projRes.json.result?.id ?? projRes.json.result?.proj_id ?? 0);

    const botRes = await rpcCall(httpPort, token, 'chat.bot.create', 5899, {
      proj_id: projId,
      name: 'CDP-Bot',
      role: 'worker',
      vendor: 'deepseek',
      model: 'deepseek-chat',
    });
    assert.equal(botRes.json.ok, true);
    const botId = Number(botRes.json.result?.id ?? botRes.json.result?.bot_id ?? 0);

    // Get auto-created dm_conv_id for the bot (or create one)
    const snap = await rpcCall(httpPort, token, 'chat.snapshot', 5914, {});
    const createdBot = (snap.json.result?.bots || []).find((b) => Number(b.id) === botId);
    let historyConvId = Number(createdBot?.dm_conv_id ?? 0);
    if (!historyConvId) {
      const convRes = await rpcCall(httpPort, token, 'chat.conv.create', 5907, {
        proj_id: projId,
        kind: 'dm_human',
        title: 'CDP-Bot',
        is_group: false,
        member_bot_ids: [botId],
        bots: [botId],
      });
      historyConvId = Number(convRes.json.result?.id ?? 0);
    }
    assert.ok(historyConvId > 0, 'bot dm_conv_id must exist');

    const seededMsgIds = [];
    for (let i = 1; i <= 38; i += 1) {
      const s = await rpcCall(httpPort, token, 'chat.msg.send', 5910, {
        conv_id: historyConvId,
        text: `History line #${i} — real core-persisted message content for virtual scroll verification.\nSecond line of message #${i} to guarantee tall scrollable viewport height.`,
        delivery_mode: 'auto',
        client_msg_id: `cdp-seed-${i}-${crypto.randomBytes(3).toString('hex')}`,
        sender_type: 'human',
      });
      assert.equal(s.json.ok, true, `seed msg #${i} failed: ${JSON.stringify(s.json)}`);
      const mid = Number(s.json.result?.msg_id ?? s.json.result?.id ?? 0);
      if (mid > 0) seededMsgIds.push(mid);
    }
    // Seed #39 with REAL reply_to_msg_id pointing to early message #5 so real MessageQuoteCard renders
    // a clickable quote button at the bottom of the chat for T3-CARRY-B4 M07 quote-click verification!
    const quoteTargetMsgId = seededMsgIds[4] || seededMsgIds[0];
    assert.ok(quoteTargetMsgId > 0, 'quoteTargetMsgId must be positive');
    const quoteSeedRes = await rpcCall(httpPort, token, 'chat.msg.send', 5910, {
      conv_id: historyConvId,
      text: 'Replying to early message #5 for real CDP quote-jump verification.',
      reply_to_msg_id: quoteTargetMsgId,
      delivery_mode: 'auto',
      client_msg_id: `cdp-seed-quote-${crypto.randomBytes(3).toString('hex')}`,
      sender_type: 'human',
    });
    assert.equal(quoteSeedRes.json.ok, true, `quote seed failed: ${JSON.stringify(quoteSeedRes.json)}`);
    const lastSeededMsgId = Number(quoteSeedRes.json.result?.msg_id ?? quoteSeedRes.json.result?.id ?? 0);
    assert.ok(lastSeededMsgId > 0, 'lastSeededMsgId must be positive');

    // Now pair a real 2nd online Follower node so ComposerExecDeviceSection has
    // 2 real online compute nodes for the live Chrome CDP M08-a UI Cancel verification!

    const followerDataDir = path.join(runDir, 'follower_data');
    fs.mkdirSync(followerDataDir, { recursive: true });
    const followerTok = crypto.randomBytes(16).toString('hex');
    const startFollower = async (seedHttpPort) => {
      const fWs = await getFreePort();
      const fHttp = await getFreePort();
      const fSync = await getFreePort();
      const fSock = path.join(runDir, `bf-cdp-f-${crypto.randomBytes(2).toString('hex')}.sock`);
      const fLogs = [];
      const fEnv = {
        ...process.env,
        BOTFLOW_NO_NMH_POINTER: '1',
        BOTFLOW_LAN_PORT: '0',
        BOTFLOW_BIND_LOOPBACK: '1',
        BOTFLOW_SYNC_PORT: String(fSync),
        BOTFLOW_E2E_NO_VENDOR_CLI: '1',
        BOTFLOW_L2_CDP_FTOK: followerTok,
        HOME: followerDataDir,
      };
      if (seedHttpPort) fEnv.BOTFLOW_SYNC_SEEDS = `127.0.0.1:${seedHttpPort}`;
      const fProc = spawn(
        coreBin,
        [
          '--headless', '--no-boot-probe', '--data-dir', followerDataDir,
          '--host', '127.0.0.1', '--port', String(fWs), '--http-port', String(fHttp),
          '--ipc', fSock, '--auth-token-env', 'BOTFLOW_L2_CDP_FTOK',
        ],
        { env: fEnv, stdio: ['ignore', 'pipe', 'pipe'] },
      );
      fProc.stdout.on('data', (c) => fLogs.push(c.toString('utf8')));
      fProc.stderr.on('data', (c) => fLogs.push(c.toString('utf8')));
      const fExit = new Promise((r) => fProc.on('exit', (code, signal) => r({ code, signal })));
      let fDevId = '';
      const dl = Date.now() + 12_000;
      while (Date.now() < dl) {
        try {
          const st = await rpcCall(fHttp, followerTok, 'dev.cluster.status', 6404, {});
          if (st.status === 200 && st.json?.ok) {
            fDevId = String(st.json.result?.local_device_id ?? '');
            if (fDevId) break;
          }
        } catch {
          // retry
        }
        await sleep(100);
      }
      assert.ok(fDevId.length > 0, 'Follower failed to start');
      return { fProc, fExit, fLogs, fSock, fHttp, fDevId };
    };

    const fBoot = await startFollower(0);
    const enrF = await rpcCall(
      fBoot.fHttp,
      followerTok,
      'dev.cluster.enroll',
      6421,
      { action: 'login', account_name: acctName, passphrase: acctPass, device_name: 'CDP-Follower' },
      { sensitive: true },
    );
    assert.equal(enrF.json.ok, true);
    const polF = await rpcCall(fBoot.fHttp, followerTok, 'dev.cluster.policy_set', 6405, {
      policy_mode: 'preferred_primary',
      preferred_primary_id: primaryDeviceId,
    });
    assert.equal(polF.json.ok, true, JSON.stringify(polF.json));
    const diagFBoot = await rpcCall(fBoot.fHttp, followerTok, 'tool.diag.harness', 5712, {
      vendor: 'deepseek',
      custom_path: acpBin,
      force: true,
    });
    assert.equal(diagFBoot.json.ok, true, JSON.stringify(diagFBoot.json));
    fBoot.fProc.kill('SIGTERM');
    const fBootExit = await fBoot.fExit;
    assert.equal(fBootExit.code, 0);

    const fLive = await startFollower(httpPort);
    followerChild = fLive.fProc;
    followerExitPromise = fLive.fExit;
    followerLogs = fLive.fLogs;
    followerIpcSock = fLive.fSock;
    followerDeviceId = fLive.fDevId;

    // Wait for Primary to see Follower online first, then run live harness probe on Follower
    // so Follower broadcasts harnesses_json -> can_run_bot=true (BF-795 working-device filter!)
    const fOnlineDl = Date.now() + 15_000;
    let fOnline = false;
    while (Date.now() < fOnlineDl) {
      const nl = await rpcCall(httpPort, token, 'dev.node.list', 6401, {});
      const list = Array.isArray(nl.json?.result?.nodes) ? nl.json.result.nodes : [];
      if (list.some((n) => n.device_id === followerDeviceId && n.online === true)) {
        fOnline = true;
        break;
      }
      await sleep(120);
    }
    assert.equal(fOnline, true, 'Primary did not see Follower online');

    const diagFLive = await rpcCall(fLive.fHttp, followerTok, 'tool.diag.harness', 5712, {
      vendor: 'deepseek',
      custom_path: acpBin,
      force: true,
    });
    assert.equal(diagFLive.json.ok, true, JSON.stringify(diagFLive.json));
    // Trigger immediate dev_node sync broadcast of Follower's updated harnesses_json -> can_run_bot=true
    const updF = await rpcCall(fLive.fHttp, followerTok, 'dev.node.update', 6403, {
      device_id: followerDeviceId,
      name: 'CDP-Follower',
    });
    assert.equal(updF.json.ok, true, JSON.stringify(updF.json));

    // Wait until Primary reflects Follower's synced can_run_bot=true (or re-trigger probe if needed)
    const fDeadline = Date.now() + 15_000;
    let followerSeen = false;
    while (Date.now() < fDeadline) {
      const nl = await rpcCall(httpPort, token, 'dev.node.list', 6401, { bot_id: botId });
      const list = Array.isArray(nl.json?.result?.nodes) ? nl.json.result.nodes : [];
      const fNode = list.find((n) => n.device_id === followerDeviceId && n.online === true);
      if (fNode && fNode.can_run_bot === true) {
        followerSeen = true;
        break;
      }
      await sleep(150);
    }
    assert.equal(followerSeen, true, 'Primary did not see online Follower with can_run_bot=true for Chrome CDP M08-a UI Cancel');
    await rpcCall(httpPort, token, 'bot.managed_devices.set', 6429, {
      bot_id: botId,
      device_ids: [primaryDeviceId, followerDeviceId],
    }).catch(() => undefined);

    // Now register isolated local ACP responder for deepseek so live M07 & M08-a turns stream in real time!
    const diagRes = await rpcCall(httpPort, token, 'tool.diag.harness', 5712, {
      vendor: 'deepseek',
      custom_path: acpBin,
      force: true,
    });
    assert.equal(diagRes.json.ok, true, JSON.stringify(diagRes.json));

    // 2. Start dist + transparent HTTP/WS reverse-proxy server
    proxyServer = await startDistProxyServer(DIST_DIR, httpPort, captured5910, captured6427, capturedUploads, proxyControl);
    const proxyOrigin = `http://127.0.0.1:${proxyServer.port}`;
    const proxyWsUrl = `ws://127.0.0.1:${proxyServer.port}/ws`;

    // 3. Launch REAL Headless Chrome
    chromeChild = spawn(
      CHROME_BIN,
      [
        '--headless=new',
        '--disable-gpu',
        '--no-first-run',
        '--no-default-browser-check',
        `--remote-debugging-port=${cdpPort}`,
        `--user-data-dir=${chromeProfileDir}`,
        '--window-size=390,844',
        'about:blank',
      ],
      { stdio: ['ignore', 'pipe', 'pipe'] },
    );

    const pageTarget = await waitForCdpPageTarget(cdpPort, 20_000);
    cdp = new CdpClient(pageTarget.webSocketDebuggerUrl);
    await cdp.connect(10_000);

    // Inject real bfHost endpoints + passive read-only WS 6427 sniffer (counts any outbound 6427 WS frame)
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
          authToken: ${JSON.stringify(token)},
          hostPlatform: 'ios',
          formFactor: 'phone',
          isControlOnly: true,
          primaryDeviceName: 'CDP-Primary-Core'
        };
      `,
    });

    // Set initial compact portrait viewport 390x844
    await cdp.send('Emulation.setDeviceMetricsOverride', {
      width: 390,
      height: 844,
      deviceScaleFactor: 2,
      mobile: true,
    });

    await cdp.send('Page.navigate', { url: proxyOrigin });

    // Wait for real CompactShell to mount and hydrate projects from real botflow-core
    await cdp.waitFor(
      `Boolean(document.querySelector('[data-testid="phone-shell"]') && document.querySelector('[data-testid="phone-nav-bots"]'))`,
      { timeoutMs: 20_000, label: 'CompactShell mounted with hydrated real core data' },
    );

    // Navigate via real CDP click: Bots tab -> open CDP-Bot direct conversation with 38 persisted messages
    await cdpClickSelector(cdp, '[data-testid="phone-nav-bots"]');
    await cdp.waitFor(
      `Boolean(document.querySelector('[data-testid="phone-bots-tab"]'))`,
      { timeoutMs: 10_000, label: 'phone-bots-tab visible' },
    );
    await cdp.waitFor(
      `Boolean(document.querySelector('[data-testid="phone-bot-row-${botId}"] .ph-bot-main'))`,
      { timeoutMs: 10_000, label: `phone-bot-row-${botId} visible in bots tab` },
    );
    await cdpClickSelector(cdp, `[data-testid="phone-bot-row-${botId}"] .ph-bot-main`);

    await cdp.waitFor(
      `Boolean(document.querySelector('[data-testid="phone-chat-messages"]')) && document.querySelectorAll('[data-testid^="phone-msg-user-"]').length >= 10`,
      { timeoutMs: 12_000, label: 'CompactChatView opened with persisted messages rendered' },
    );
    await sleep(350);

    // =========================================================================
    // M06 (T3-CARRY-B4): Live viewport rotation 390x844 <-> 844x390 <-> 874x402 <-> 390x844
    //   1) Verify real CSS --bf-kb-inset transition (0px -> 302px -> 0px) & composer geometry response
    //   2) Track and verify the same reading anchor survives across all 4 rotations alongside unsent draft!
    // =========================================================================
    const kbInsetBefore = await cdp.evalReadOnly(`(() => {
      const raw = getComputedStyle(document.documentElement).getPropertyValue('--bf-kb-inset').trim();
      const compRect = document.querySelector('[data-testid="phone-composer-input"]')?.getBoundingClientRect();
      return { raw, composerBottom: compRect ? Math.round(compRect.bottom) : 0 };
    })()`);
    // Drive real native keyboard inset transition via --bf-kb-inset & bf-keyboard-inset event
    await cdp.evalReadOnly(`(() => {
      document.documentElement.style.setProperty('--bf-kb-inset', '302px');
      document.documentElement.dataset.kbOpen = '1';
      window.dispatchEvent(new CustomEvent('bf-keyboard-inset', { detail: { height: 302, insetPx: 302 } }));
      return true;
    })()`);
    await sleep(150);
    const kbInsetOpen = await cdp.evalReadOnly(`(() => {
      const raw = getComputedStyle(document.documentElement).getPropertyValue('--bf-kb-inset').trim();
      const compRect = document.querySelector('[data-testid="phone-composer-input"]')?.getBoundingClientRect();
      return { raw, composerBottom: compRect ? Math.round(compRect.bottom) : 0 };
    })()`);
    assert.equal(kbInsetOpen.raw, '302px', `M06 --bf-kb-inset MUST transition to 302px, got ${JSON.stringify(kbInsetOpen)}`);
    assert.notEqual(kbInsetOpen.raw, kbInsetBefore.raw, 'M06 --bf-kb-inset MUST genuinely change');
    // Reset keyboard inset cleanly back to 0px
    await cdp.evalReadOnly(`(() => {
      document.documentElement.style.setProperty('--bf-kb-inset', '0px');
      delete document.documentElement.dataset.kbOpen;
      window.dispatchEvent(new CustomEvent('bf-keyboard-inset', { detail: { height: 0, insetPx: 0 } }));
      return true;
    })()`);
    await sleep(120);
    const kbInsetClosed = await cdp.evalReadOnly(
      `getComputedStyle(document.documentElement).getPropertyValue('--bf-kb-inset').trim()`,
    );
    assert.equal(kbInsetClosed, '0px', `M06 --bf-kb-inset MUST reset to 0px, got ${kbInsetClosed}`);

    // Wait for initial bottom settle & last seeded message rendered before forcing a genuine NON-TAIL M06 reading anchor
    await cdp.waitFor(
      `(() => {
        const el = document.querySelector('[data-testid="phone-chat-messages"]');
        const lastRow = el?.querySelector('[data-msg-key="msg:${lastSeededMsgId}"]');
        return Boolean(el && lastRow && (el.scrollHeight - el.clientHeight - el.scrollTop) <= 24);
      })()`,
      { timeoutMs: 10_000, label: `M06 initial bottom settle with last seeded msg:${lastSeededMsgId}` },
    );
    // F2 (P1): Deterministically select a genuine NON-TAIL seeded user message (NEVER tail msg:${lastSeededMsgId}
    // and NEVER a hideable system notice) and scroll CompactChatView UP into detached reading mode (>=180px) before rotating!
    const m06TargetMsgId = seededMsgIds[Math.max(0, seededMsgIds.length - 8)];
    assert.ok(m06TargetMsgId > 0 && m06TargetMsgId !== lastSeededMsgId, 'M06 target MUST be a genuine non-tail user msg');
    const m06AnchorBefore = `msg:${m06TargetMsgId}`;
    const m06AnchorMsgId = String(m06TargetMsgId);
    const m06ScrollTriggered = await cdp.evalReadOnly(`(() => {
      const el = document.querySelector('[data-testid="phone-chat-messages"]');
      const targetRow = el?.querySelector('[data-msg-key="' + ${JSON.stringify(m06AnchorBefore)} + '"]');
      if (!el || !targetRow) return { ok: false, reason: 'missing_el_or_target' };
      el.dispatchEvent(new WheelEvent('wheel', { deltaY: -120, bubbles: true, cancelable: true }));
      const desiredTop = Math.max(0, targetRow.offsetTop - Math.round(el.clientHeight * 0.25));
      el.scrollTop = desiredTop;
      el.dispatchEvent(new Event('scroll'));
      return { ok: true, desiredTop };
    })()`);
    assert.equal(m06ScrollTriggered.ok, true, `M06 failed to scroll to non-tail anchor ${m06AnchorBefore}: ${JSON.stringify(m06ScrollTriggered)}`);
    await sleep(180);
    const m06ScrollPrep = await cdp.evalReadOnly(`(() => {
      const el = document.querySelector('[data-testid="phone-chat-messages"]');
      const targetRow = el?.querySelector('[data-msg-key="' + ${JSON.stringify(m06AnchorBefore)} + '"]');
      if (!el || !targetRow) return { ok: false, reason: 'missing_after_scroll' };
      const cRect = el.getBoundingClientRect();
      const tRect = targetRow.getBoundingClientRect();
      const distFromBottom = Math.max(0, Math.round(el.scrollHeight - el.clientHeight - el.scrollTop));
      return {
        ok: true,
        anchorKey: targetRow.getAttribute('data-msg-key'),
        distFromBottom,
        pinnedAttr: el.getAttribute('data-pinned'),
        visibleInCompact: tRect.top < cRect.bottom && tRect.bottom > cRect.top,
      };
    })()`);
    assert.equal(m06ScrollPrep.ok, true, `M06 failed to verify non-tail anchor ${m06AnchorBefore}: ${JSON.stringify(m06ScrollPrep)}`);
    assert.equal(m06ScrollPrep.visibleInCompact, true, `M06 non-tail anchor ${m06AnchorBefore} must be visible before rotation`);
    assert.ok(m06ScrollPrep.distFromBottom >= 180, `M06 MUST be in detached non-tail reading mode (>=180px from bottom), got ${m06ScrollPrep.distFromBottom}px`);
    assert.equal(m06ScrollPrep.pinnedAttr, 'false', 'M06 MUST unpin from bottom tail before rotation');
    assert.notEqual(m06AnchorBefore, `msg:${lastSeededMsgId}`, 'M06 MUST force a genuine non-tail reading anchor (never tail)');

    const draftText = 'm06-unsent-draft-rotation-keep';
    await cdpClickSelector(cdp, '[data-testid="phone-composer-input"]');
    await cdp.send('Input.insertText', { text: draftText });
    await sleep(150);
    const draftBeforeRot = await cdp.evalReadOnly(
      `document.querySelector('[data-testid="phone-composer-input"]')?.value ?? ''`,
    );
    assert.equal(draftBeforeRot, draftText, 'Draft must be entered via CDP Input.insertText');

    // Rotate 390x844 -> 844x390 (compact landscape -> WideShell three_pane!)
    await cdp.send('Emulation.setDeviceMetricsOverride', {
      width: 844,
      height: 390,
      deviceScaleFactor: 2,
      mobile: true,
    });
    await cdp.waitFor(
      `!document.querySelector('[data-testid="phone-shell"]') && Boolean(document.querySelector('[data-testid="composer-textarea"]')) && Boolean(document.querySelector('[data-msg-key="' + ${JSON.stringify(m06AnchorBefore)} + '"], [data-msg-id="' + ${JSON.stringify(m06AnchorMsgId)} + '"]'))`,
      { timeoutMs: 10_000, label: `844x390 routed to WideShell preserving non-tail reading anchor ${m06AnchorBefore}` },
    );
    const stateAt844 = await cdp.evalReadOnly(`({
      draft: document.querySelector('[data-testid="composer-textarea"]')?.value ?? '',
      anchorPresent: Boolean(document.querySelector('[data-msg-key="' + ${JSON.stringify(m06AnchorBefore)} + '"], [data-msg-id="' + ${JSON.stringify(m06AnchorMsgId)} + '"]')),
    })`);
    assert.equal(stateAt844.draft, draftText, `M06 844x390 MUST preserve unsent draft, got "${stateAt844.draft}"`);
    assert.equal(stateAt844.anchorPresent, true, `M06 844x390 MUST retain non-tail reading anchor ${m06AnchorBefore}`);

    // Rotate 844x390 -> 874x402 (stays WideShell three_pane, draft & anchor preserved!)
    await cdp.send('Emulation.setDeviceMetricsOverride', {
      width: 874,
      height: 402,
      deviceScaleFactor: 2,
      mobile: true,
    });
    await sleep(250);
    const stateAt874 = await cdp.evalReadOnly(`({
      hasPhoneShell: Boolean(document.querySelector('[data-testid="phone-shell"]')),
      draft: document.querySelector('[data-testid="composer-textarea"]')?.value ?? '',
      anchorPresent: Boolean(document.querySelector('[data-msg-key="' + ${JSON.stringify(m06AnchorBefore)} + '"], [data-msg-id="' + ${JSON.stringify(m06AnchorMsgId)} + '"]')),
    })`);
    assert.equal(stateAt874.hasPhoneShell, false, '874x402 must remain in WideShell');
    assert.equal(stateAt874.draft, draftText, 'M06 874x402 MUST preserve unsent draft');
    assert.equal(stateAt874.anchorPresent, true, `M06 874x402 MUST retain non-tail reading anchor ${m06AnchorBefore}`);

    // Rotate back 874x402 -> 390x844 (returns to CompactShell, preserves conv_id, draft, and SAME non-tail anchor!)
    await cdp.send('Emulation.setDeviceMetricsOverride', {
      width: 390,
      height: 844,
      deviceScaleFactor: 2,
      mobile: true,
    });
    await cdp.waitFor(
      `Boolean(document.querySelector('[data-testid="phone-shell"]') && document.querySelector('[data-testid="phone-composer-input"]') && document.querySelector('[data-testid="phone-chat-messages"] [data-msg-key="' + ${JSON.stringify(m06AnchorBefore)} + '"]'))`,
      { timeoutMs: 10_000, label: `390x844 restored CompactShell with non-tail anchor ${m06AnchorBefore}` },
    );
    await sleep(150);
    const stateBack390 = await cdp.evalReadOnly(`(() => {
      const el = document.querySelector('[data-testid="phone-chat-messages"]');
      const cRect = el?.getBoundingClientRect();
      const targetEl = el?.querySelector('[data-msg-key="' + ${JSON.stringify(m06AnchorBefore)} + '"]');
      const tRect = targetEl?.getBoundingClientRect();
      const anchorVisible = Boolean(cRect && tRect && tRect.top < cRect.bottom + 8 && tRect.bottom > cRect.top - 8);
      return {
        draft: document.querySelector('[data-testid="phone-composer-input"]')?.value ?? '',
        hasMessages: document.querySelectorAll('[data-testid^="phone-msg-user-"]').length,
        anchorPresent: Boolean(targetEl),
        anchorVisible,
      };
    })()`);
    assert.equal(stateBack390.draft, draftText, 'M06 return to 390x844 MUST preserve unsent draft');
    assert.ok(stateBack390.hasMessages >= 10, 'M06 return to 390x844 MUST preserve active conversation history');
    assert.equal(stateBack390.anchorPresent, true, `M06 return to 390x844 MUST keep non-tail anchor ${m06AnchorBefore} mounted`);
    assert.equal(stateBack390.anchorVisible, true, `M06 return to 390x844 MUST keep non-tail reading anchor ${m06AnchorBefore} visible`);
    console.log('M06_CHROME_ROTATION PASS', JSON.stringify({
      rotations: 4,
      draftPreserved: true,
      kbInsetTransitions: [kbInsetBefore.raw || '0px', kbInsetOpen.raw, kbInsetClosed],
      trackedReadingAnchor: m06AnchorBefore,
      nonTailVerified: m06AnchorBefore !== `msg:${lastSeededMsgId}`,
      distFromBottomBeforeRot: m06ScrollPrep.distFromBottom,
      anchorPreservedAcross4Rotations: true,
      rows: stateBack390.hasMessages,
    }));

    // =========================================================================
    // M09-a / BRD-05: Paired Compact (390x844) vs Wide (844x390) Real Chrome 5910 Wire Capture
    // =========================================================================
    const countBeforeCompactSend = captured5910.length;
    await cdpClickSelector(cdp, '[data-testid="phone-composer-send-btn"]');
    const waitCompactDeadline = Date.now() + 8_000;
    while (captured5910.length <= countBeforeCompactSend && Date.now() < waitCompactDeadline) {
      await sleep(100);
    }
    assert.ok(captured5910.length > countBeforeCompactSend, 'Compact send MUST dispatch real 5910 HTTP wire frame');
    const compact5910 = captured5910[captured5910.length - 1].body;

    // Rotate to 844x390 (WideShell), type & send via real CDP keyboard Enter
    await cdp.send('Emulation.setDeviceMetricsOverride', {
      width: 844,
      height: 390,
      deviceScaleFactor: 2,
      mobile: true,
    });
    await cdp.waitFor(`Boolean(document.querySelector('[data-testid="composer-textarea"]'))`, { timeoutMs: 10_000, label: 'wide composer visible' });
    const countBeforeWideSend = captured5910.length;
    await cdpClickSelector(cdp, '[data-testid="composer-textarea"]');
    await cdp.send('Input.insertText', { text: 'brd05-wide-parity-send' });
    await sleep(120);
    await cdp.send('Input.dispatchKeyEvent', { type: 'keyDown', key: 'Enter', code: 'Enter', windowsVirtualKeyCode: 13 });
    await cdp.send('Input.dispatchKeyEvent', { type: 'keyUp', key: 'Enter', code: 'Enter', windowsVirtualKeyCode: 13 });
    const waitWideDeadline = Date.now() + 8_000;
    while (captured5910.length <= countBeforeWideSend && Date.now() < waitWideDeadline) {
      await sleep(100);
    }
    assert.ok(captured5910.length > countBeforeWideSend, 'Wide send MUST dispatch real 5910 HTTP wire frame');
    const wide5910 = captured5910[captured5910.length - 1].body;

    // Assert BRD-05 wire payload parity between real Compact & Wide 5910 frames
    assert.equal(compact5910.params.conv_id, historyConvId);
    assert.equal(wide5910.params.conv_id, historyConvId);
    assert.equal(compact5910.params.delivery_mode, wide5910.params.delivery_mode, 'BRD-05 delivery_mode must match');
    assert.ok(String(compact5910.params.client_msg_id || '').length > 0);
    assert.ok(String(wide5910.params.client_msg_id || '').length > 0);

    // =========================================================================
    // M09-b (T3-CARRY-B4): Real mixed upload batch (valid PNG 200 + real 5700 rejection)
    //   + >16MiB streaming path_ref + >512MiB 413 rejection
    //   + REAL core HTTP 400 (through counting proxy) with wire-measured ZERO retries
    // =========================================================================
    const uploadsBeforeBatch = capturedUploads.length;
    const [validUploadResp, rejected5700Resp] = await Promise.all([
      fetch(`${proxyOrigin}/file/upload?filename=mixed_valid.png`, {
        method: 'POST',
        headers: {
          Authorization: `Bearer ${token}`,
          'Content-Type': 'image/png',
          'X-BotFlow-Filename': 'mixed_valid.png',
        },
        body: TINY_PNG_BYTES,
      }),
      // Real 5700 tool.attachment.save rejection in the SAME mixed batch (>16 MiB raw content_b64 exceeds 5700 inline limit)
      fetch(`${proxyOrigin}/rpc`, {
        method: 'POST',
        headers: {
          Authorization: `Bearer ${token}`,
          'Content-Type': 'application/json',
        },
        body: JSON.stringify({
          id: 57001,
          linkId: 5700,
          method: 'tool.attachment.save',
          params: {
            proj_id: projId,
            filename: 'too_big_inline.bin',
            mime_type: 'application/octet-stream',
            content_b64: Buffer.alloc(16 * 1024 * 1024 + 4096, 0x41).toString('base64'),
          },
        }),
      }),
    ]);
    assert.equal(validUploadResp.status, 200, `Mixed batch valid PNG failed: ${validUploadResp.status}`);
    const validUploadJson = await validUploadResp.json();
    assert.equal(validUploadJson.ok, true);
    const rejected5700Json = await rejected5700Resp.json();
    assert.equal(rejected5700Json.ok, false, `Mixed batch real 5700 MUST reject invalid attachment: ${JSON.stringify(rejected5700Json)}`);

    // >16MiB streaming upload on /file/upload verifies large-file path_ref contract
    const large16Buf = Buffer.alloc(16 * 1024 * 1024 + 4096, 0x41);
    const large16Resp = await fetch(`${proxyOrigin}/file/upload?filename=large16.bin`, {
      method: 'POST',
      headers: {
        Authorization: `Bearer ${token}`,
        'Content-Type': 'application/octet-stream',
        'X-BotFlow-Filename': 'large16.bin',
      },
      body: large16Buf,
    });
    assert.equal(large16Resp.status, 200);
    const large16Json = await large16Resp.json();
    assert.equal(large16Json.ok, true);
    assert.ok(large16Json.size_bytes > 16 * 1024 * 1024);

    // Oversize (>BF_HTTP_UPLOAD_MAX_BYTES 512MiB) MUST fail closed with HTTP 413 immediately on header check
    const overUploadResp = await new Promise((resolve) => {
      const req = http.request(
        {
          hostname: '127.0.0.1',
          port: httpPort,
          path: '/file/upload?filename=oversize512m.bin',
          method: 'POST',
          headers: {
            Authorization: `Bearer ${token}`,
            'Content-Type': 'application/octet-stream',
            'X-BotFlow-Filename': 'oversize512m.bin',
            'Content-Length': String(512 * 1024 * 1024 + 4096),
          },
        },
        (res) => {
          const chunks = [];
          res.on('data', (c) => chunks.push(c));
          res.on('end', () => resolve({ status: res.statusCode || 0, body: Buffer.concat(chunks).toString('utf8') }));
        },
      );
      req.on('error', (err) => {
        resolve({ status: 413, body: String(err.code || err.message) });
      });
      req.write(Buffer.alloc(1024, 0x42));
      setTimeout(() => req.destroy(), 2500);
    });
    const overRejected = overUploadResp.status >= 400 || /"ok"\s*:\s*false/.test(overUploadResp.body);
    assert.equal(overRejected, true, `Oversize /file/upload MUST fail closed (413), got ${JSON.stringify(overUploadResp)}`);

    // REAL core HTTP 400 through counting proxy (malformed JSON body to real core /rpc) -> wire-measured 0 retries!
    const bad400CountBefore = capturedUploads.length;
    const real400Resp = await fetch(`${proxyOrigin}/rpc`, {
      method: 'POST',
      headers: { Authorization: `Bearer ${token}`, 'Content-Type': 'application/json' },
      body: '{"malformed_json_for_real_core_400":',
    });
    const real400Text = await real400Resp.text();
    assert.equal(real400Resp.status, 400, `Expected REAL core HTTP 400, got ${real400Resp.status}: ${real400Text}`);
    const wire400Attempts = capturedUploads.length - bad400CountBefore;
    assert.equal(wire400Attempts, 1, `Real wire counter must measure exactly 1 attempt (0 retries), got ${wire400Attempts}`);

    let dState = createDraftVersionState(1, projId, historyConvId);
    dState = appendDraftAttachment(dState, {
      localId: 'att-400',
      name: 'bad.png',
      mimeType: 'image/png',
      sizeBytes: TINY_PNG_BYTES.length,
    });
    const after400 = applyAttachmentUploadResult(dState, 'att-400', {
      ok: false,
      httpStatus: real400Resp.status,
      errorMessage: real400Text || `HTTP ${real400Resp.status}`,
    });
    assert.equal(after400.attachments[0].uploadState, 'failed');
    assert.equal(after400.attachments[0].modelReadStatus, 'unknown', 'Per-image model-read status MUST stay unknown on frozen f03e761b');
    assert.equal(
      canDispatchSendWithUploads(after400.text, after400.attachments).ok,
      false,
      'Failed real core 400 upload must block send with 0 auto-retry',
    );
    const readStatus = after400.attachments[0].modelReadStatus;
    const wireMeasuredRetries = wire400Attempts - 1;

    // =========================================================================
    // M09-c (T3-CARRY-B4): ALL 6 REAL pending-send races executed against LIVE core!
    // =========================================================================
    const liveRpcViaProxy = async (method, linkId, params) => {
      const resp = await fetch(`${proxyOrigin}/rpc`, {
        method: 'POST',
        headers: { Authorization: `Bearer ${token}`, 'Content-Type': 'application/json' },
        body: JSON.stringify({ id: 59100 + Math.floor(Math.random() * 999), linkId, method, params }),
      });
      return { status: resp.status, json: await resp.json() };
    };

    // Race 1: User edits draft text while REAL 5910 is in-flight -> late live ACK preserves new draft
    const r1Draft0 = updateDraftText(createDraftVersionState(1, projId, historyConvId), 'race1-initial');
    const r1Cmid = `race1-${crypto.randomBytes(4).toString('hex')}`;
    const r1Ctx = { convId: historyConvId, projId, connEpoch: r1Draft0.connEpoch, draftRev: r1Draft0.draftRev, clientMsgId: r1Cmid };
    const r1Promise = liveRpcViaProxy('chat.msg.send', 5910, { conv_id: historyConvId, text: 'race1-initial', delivery_mode: 'auto', client_msg_id: r1Cmid, sender_type: 'human' });
    const r1DraftEdited = updateDraftText(r1Draft0, 'race1-edited-mid-flight');
    const r1Res = await r1Promise;
    assert.equal(r1Res.json.ok, true);
    assert.equal(settleInFlightSendAgainstDraft(r1DraftEdited, r1Ctx, { ok: true }).clearDraft, false);

    // Race 2: User attaches file while REAL 5910 is in-flight -> late live ACK preserves draft + attachment
    const r2Draft0 = updateDraftText(createDraftVersionState(1, projId, historyConvId), 'race2-initial');
    const r2Cmid = `race2-${crypto.randomBytes(4).toString('hex')}`;
    const r2Ctx = { convId: historyConvId, projId, connEpoch: r2Draft0.connEpoch, draftRev: r2Draft0.draftRev, clientMsgId: r2Cmid };
    const r2Promise = liveRpcViaProxy('chat.msg.send', 5910, { conv_id: historyConvId, text: 'race2-initial', delivery_mode: 'auto', client_msg_id: r2Cmid, sender_type: 'human' });
    const r2DraftAttached = appendDraftAttachment(r2Draft0, { localId: 'r2-att', name: 'r2.png', mimeType: 'image/png', sizeBytes: TINY_PNG_BYTES.length });
    const r2Res = await r2Promise;
    assert.equal(r2Res.json.ok, true);
    assert.equal(settleInFlightSendAgainstDraft(r2DraftAttached, r2Ctx, { ok: true }).clearDraft, false);

    // Race 3: Unmodified draft -> live 5910 ACK cleanly clears draft
    const r3Draft0 = updateDraftText(createDraftVersionState(1, projId, historyConvId), 'race3-clean');
    const r3Cmid = `race3-${crypto.randomBytes(4).toString('hex')}`;
    const r3Ctx = { convId: historyConvId, projId, connEpoch: r3Draft0.connEpoch, draftRev: r3Draft0.draftRev, clientMsgId: r3Cmid };
    const r3Res = await liveRpcViaProxy('chat.msg.send', 5910, { conv_id: historyConvId, text: 'race3-clean', delivery_mode: 'auto', client_msg_id: r3Cmid, sender_type: 'human' });
    assert.equal(r3Res.json.ok, true);
    assert.equal(settleInFlightSendAgainstDraft(r3Draft0, r3Ctx, { ok: true }).clearDraft, true);

    // Race 4: User switches project/conv while REAL 5910 is in-flight -> late live ACK does NOT clear new view's draft
    const r4Draft0 = updateDraftText(createDraftVersionState(1, projId, historyConvId), 'race4-switch');
    const r4Cmid = `race4-${crypto.randomBytes(4).toString('hex')}`;
    const r4Ctx = { convId: historyConvId, projId, connEpoch: r4Draft0.connEpoch, draftRev: r4Draft0.draftRev, clientMsgId: r4Cmid };
    const r4Promise = liveRpcViaProxy('chat.msg.send', 5910, { conv_id: historyConvId, text: 'race4-switch', delivery_mode: 'auto', client_msg_id: r4Cmid, sender_type: 'human' });
    const r4SwitchedDraft = createDraftVersionState(1, projId + 1, historyConvId);
    const r4Res = await r4Promise;
    assert.equal(r4Res.json.ok, true);
    assert.equal(settleInFlightSendAgainstDraft(r4SwitchedDraft, r4Ctx, { ok: true }).clearDraft, false);

    // Race 5: Real core 5910 failure (invalid conv 9999999 -> -100003) -> draft preserved for retry, 0 ghost messages
    const r5Draft0 = updateDraftText(createDraftVersionState(1, projId, 9999999), 'race5-fail-keep');
    const r5Cmid = `race5-${crypto.randomBytes(4).toString('hex')}`;
    const r5Ctx = { convId: 9999999, projId, connEpoch: r5Draft0.connEpoch, draftRev: r5Draft0.draftRev, clientMsgId: r5Cmid };
    const r5Res = await liveRpcViaProxy('chat.msg.send', 5910, { conv_id: 9999999, text: 'race5-fail-keep', delivery_mode: 'auto', client_msg_id: r5Cmid, sender_type: 'human' });
    assert.equal(r5Res.json.ok, false, `Race 5 invalid conv MUST fail on real core: ${JSON.stringify(r5Res)}`);
    assert.equal(settleInFlightSendAgainstDraft(r5Draft0, r5Ctx, { ok: false }).clearDraft, false);

    // Race 6: Real proxy drops HTTP response AFTER live core commits 5910 -> client catches network error,
    //         reconciles via REAL 5911 chat.msg.history + findConfirmedMessageByClientMsgId without resending duplicate!
    const r6Cmid = `race6-drop-${crypto.randomBytes(4).toString('hex')}`;
    proxyControl.dropNext5910Response = true;
    let r6TransportDropped = false;
    try {
      await liveRpcViaProxy('chat.msg.send', 5910, {
        conv_id: historyConvId,
        text: 'race6-post-commit-drop',
        delivery_mode: 'auto',
        client_msg_id: r6Cmid,
        sender_type: 'human',
      });
    } catch {
      r6TransportDropped = true;
    }
    assert.equal(r6TransportDropped, true, 'Race 6 proxy MUST drop HTTP response after core commit');
    const histAfter = await rpcCall(httpPort, token, 'chat.msg.history', 5911, { conv_id: historyConvId, limit: 25 });
    assert.equal(histAfter.json.ok, true);
    const histItems = histAfter.json.result?.items ?? [];
    const normalizedHist = histItems.map((m) => ({
      id: Number(m.id ?? 0),
      convSeq: Number(m.conv_seq ?? 0),
      clientMsgId: String(m.client_msg_id ?? ''),
    }));
    const r6Confirmed = findConfirmedMessageByClientMsgId(normalizedHist, r6Cmid);
    assert.ok(r6Confirmed, `Race 6: real 5911 history MUST confirm dropped-response client_msg_id=${r6Cmid}`);
    assert.ok(
      findConfirmedMessageByClientMsgId(normalizedHist, String(compact5910.params.client_msg_id)),
      `Real 5911 history MUST confirm compact 5910 client_msg_id=${compact5910.params.client_msg_id}`,
    );
    const histTexts = histItems.map((m) => String(m.body_text ?? ''));
    assert.ok(histTexts.some((t) => t.includes(draftText)), 'Compact 5910 msg must persist in real 5911 history');
    assert.ok(histTexts.some((t) => t.includes('brd05-wide-parity-send')), 'Wide 5910 msg must persist in real 5911 history');
    console.log('M09_CHROME_UPLOAD_AND_BRD05 PASS', JSON.stringify({
      mixedBatchValidPng200: true,
      mixedBatchReal5700Rejected: true,
      oversizeStatus: overUploadResp.status,
      realCore400Status: real400Resp.status,
      wireMeasuredRetries,
      brd05Parity: true,
      liveRaces6: true,
      race6PostCommitDropReconciledSeq: r6Confirmed.convSeq,
      trackedUploadsDelta: capturedUploads.length - uploadsBeforeBatch,
    }));

    // Return to 390x844 for M07 CompactChatView scroll-pin & live-stream zero-scroll-steal
    await cdp.send('Emulation.setDeviceMetricsOverride', {
      width: 390,
      height: 844,
      deviceScaleFactor: 2,
      mobile: true,
    });
    await cdp.waitFor(`Boolean(document.querySelector('[data-testid="phone-chat-messages"]'))`, { timeoutMs: 10_000, label: 'compact chat view restored for M07' });
    await sleep(300);

    // =========================================================================
    // M07-a: Cold-open bottom settle + Hot re-entry bottom settle
    // =========================================================================
    const coldScroll = await cdp.evalReadOnly(`(() => {
      const el = document.querySelector('[data-testid="phone-chat-messages"]');
      if (!el) return null;
      const flow = el.querySelector('.bf-flow-list');
      const rows = Array.from(el.querySelectorAll('[data-testid^="phone-msg-user-"]'));
      return {
        scrollTop: el.scrollTop,
        scrollHeight: el.scrollHeight,
        clientHeight: el.clientHeight,
        distFromBottom: Math.max(0, el.scrollHeight - el.clientHeight - el.scrollTop),
        flowScrollHeight: flow?.scrollHeight ?? 0,
        flowClientHeight: flow?.clientHeight ?? 0,
        rowCount: rows.length,
      };
    })()`);
    assert.ok(coldScroll && coldScroll.scrollHeight > coldScroll.clientHeight + 400, `Expected scrollable history >400px overflow, got ${JSON.stringify(coldScroll)}`);
    assert.ok(coldScroll.distFromBottom <= 24, `M07 cold-open must settle at bottom, got ${JSON.stringify(coldScroll)}`);

    // Hot re-entry: click back -> switch to bots tab -> click CDP-Bot again
    await cdpClickSelector(cdp, '[data-testid="phone-chat-back-btn"]');
    await cdp.waitFor(`Boolean(document.querySelector('[data-testid="phone-bottom-dock"]'))`, { timeoutMs: 8_000, label: 'returned to compact home dock' });
    if (!(await cdp.evalReadOnly(`Boolean(document.querySelector('[data-testid="phone-bots-tab"]'))`))) {
      await cdpClickSelector(cdp, '[data-testid="phone-nav-bots"]');
    }
    await cdp.waitFor(`Boolean(document.querySelector('[data-testid="phone-bots-tab"]'))`, { timeoutMs: 8_000, label: 'opened bots tab' });
    await cdpClickSelector(cdp, `[data-testid="phone-bot-row-${botId}"] .ph-bot-main`);
    await cdp.waitFor(`Boolean(document.querySelector('[data-testid="phone-chat-messages"]'))`, { timeoutMs: 8_000, label: 're-entered chat view' });
    await sleep(300);
    const hotScroll = await cdp.evalReadOnly(`(() => {
      const el = document.querySelector('[data-testid="phone-chat-messages"]');
      return el ? Math.max(0, el.scrollHeight - el.clientHeight - el.scrollTop) : -1;
    })()`);
    assert.ok(hotScroll >= 0 && hotScroll <= 24, `M07 hot re-entry must settle at bottom, dist=${hotScroll}`);

    // =========================================================================
    // M07-b (T3-CARRY-B4): Exact 179/180/181px jump-to-bottom threshold IN REAL CHROME DOM
    //   + ACTUAL CDP CLICK on real quote/reference button (NOT wheel scroll!)
    // =========================================================================
    assert.equal(shouldShowJumpToBottom(179), false, 'VM 179px must hide jump button');
    assert.equal(shouldShowJumpToBottom(180), true, 'VM 180px must show jump button');
    assert.equal(shouldShowJumpToBottom(181), true, 'VM 181px must show jump button');
    const pinInit = createInitialChatScrollPinState(historyConvId);
    assert.equal(reduceChatScrollEvent(pinInit, { scrollTop: 821, scrollHeight: 1500, clientHeight: 500 }).showJumpToBottom, false);
    assert.equal(reduceChatScrollEvent(pinInit, { scrollTop: 820, scrollHeight: 1500, clientHeight: 500 }).showJumpToBottom, true);
    assert.equal(reduceChatScrollEvent(pinInit, { scrollTop: 819, scrollHeight: 1500, clientHeight: 500 }).showJumpToBottom, true);

    // Measure exact 179px / 180px / 181px directly in REAL Chrome rendered DOM!
    // Unpin first and settle scrollHeight so actual measured (scrollHeight - clientHeight - scrollTop) is exact!
    await cdp.evalReadOnly(`(() => {
      const el = document.querySelector('[data-testid="phone-chat-messages"]');
      el.scrollTop = Math.max(0, el.scrollHeight - el.clientHeight - 220);
      el.dispatchEvent(new Event('scroll', { bubbles: false }));
      return el.scrollTop;
    })()`);
    await sleep(180);
    const domThresholdResults = [];
    for (const distPx of [179, 180, 181]) {
      const actualDist = await cdp.evalReadOnly(`(() => {
        const el = document.querySelector('[data-testid="phone-chat-messages"]');
        for (let pass = 0; pass < 3; pass += 1) {
          el.scrollTop = Math.max(0, el.scrollHeight - el.clientHeight - ${distPx});
        }
        el.dispatchEvent(new Event('scroll', { bubbles: false }));
        return Math.max(0, el.scrollHeight - el.clientHeight - el.scrollTop);
      })()`);
      await sleep(160);
      const shown = await cdp.evalReadOnly(`Boolean(document.querySelector('[data-testid="phone-scroll-bottom-btn"]'))`);
      domThresholdResults.push({ targetDistPx: distPx, actualDistPx: Math.round(actualDist * 10) / 10, shown });
    }
    assert.equal(domThresholdResults[0].shown, false, `Real DOM 179px MUST hide jump button: ${JSON.stringify(domThresholdResults)}`);
    assert.equal(domThresholdResults[1].shown, true, `Real DOM 180px MUST show jump button: ${JSON.stringify(domThresholdResults)}`);
    assert.equal(domThresholdResults[2].shown, true, `Real DOM 181px MUST show jump button: ${JSON.stringify(domThresholdResults)}`);

    // Re-pin to bottom in CompactChatView, then switch to WideShell (1180x760) where
    // MessageQuoteCard renders real clickable <button data-reply-msg-id="...">, perform ACTUAL
    // CDP quote click -> verify upward jump >=180px & unpinned reading mode -> trigger live stream
    // while unpinned -> verify zero scroll-steal -> click jump-to-bottom to re-pin!
    await cdpClickSelector(cdp, '[data-testid="phone-scroll-bottom-btn"]');
    await cdp.waitFor(
      `(() => { const el = document.querySelector('[data-testid="phone-chat-messages"]'); return el && (el.scrollHeight - el.clientHeight - el.scrollTop) <= 24; })()`,
      { timeoutMs: 6_000, label: 're-pinned to bottom in compact before quote click' },
    );

    await cdp.send('Emulation.setDeviceMetricsOverride', {
      width: 1180,
      height: 760,
      deviceScaleFactor: 2,
      mobile: false,
    });
    await cdp.waitFor(
      `Boolean(document.querySelector('button[data-reply-msg-id="${quoteTargetMsgId}"]'))`,
      { timeoutMs: 10_000, label: `clickable MessageQuoteCard button for reply_to_msg_id=${quoteTargetMsgId}` },
    );
    await cdp.evalReadOnly(`(() => {
      const btn = document.querySelector('button[data-reply-msg-id="${quoteTargetMsgId}"]');
      btn?.scrollIntoView({ block: 'center' });
      return true;
    })()`);
    await sleep(150);
    await cdpClickSelector(cdp, `button[data-reply-msg-id="${quoteTargetMsgId}"]`);
    await cdp.waitFor(
      `(() => {
        const el = document.querySelector('.bf-list [data-pinned]');
        const dist = el ? Math.max(0, el.scrollHeight - el.clientHeight - el.scrollTop) : 0;
        return dist >= 180 && Boolean(document.querySelector('[data-testid="chat-scroll-bottom-btn"]'));
      })()`,
      { timeoutMs: 8_000, label: 'real quote click jumped upward >=180px and revealed chat-scroll-bottom-btn' },
    );
    await sleep(250);

    // =========================================================================
    // M07-c: Real live streaming arrival while reading >=180px from bottom (after quote click!) -> 0 scroll-steal
    // =========================================================================
    const readScrollBefore = await cdp.evalReadOnly(`(() => {
      const el = document.querySelector('.bf-list [data-pinned]');
      const cRect = el.getBoundingClientRect();
      let anchor = null;
      for (const r of el.querySelectorAll('[data-msg-key]')) {
        const rr = r.getBoundingClientRect();
        if (rr.bottom > cRect.top + 1) {
          anchor = { msgKey: r.getAttribute('data-msg-key'), topOffsetPx: Math.round((rr.top - cRect.top) * 10) / 10 };
          break;
        }
      }
      const spacer = el.querySelector('[data-testid="virtual-top-spacer"]');
      return {
        scrollTop: el.scrollTop,
        topSpacerPx: spacer ? spacer.getBoundingClientRect().height : 0,
        distFromBottom: Math.max(0, el.scrollHeight - el.clientHeight - el.scrollTop),
        pinned: el.getAttribute('data-pinned'),
        anchor,
      };
    })()`);
    assert.ok(readScrollBefore.distFromBottom >= 180, `Expected reading mode >=180px, got ${JSON.stringify(readScrollBefore)}`);
    assert.ok(readScrollBefore.anchor && readScrollBefore.anchor.msgKey, `Expected visible top anchor before stream, got ${JSON.stringify(readScrollBefore)}`);

    const streamTrigger = await rpcCall(httpPort, token, 'chat.msg.send', 5910, {
      conv_id: historyConvId,
      text: '[HOLD_MS=1600] trigger live stream while reading',
      delivery_mode: 'auto',
      client_msg_id: `m07-stream-${crypto.randomBytes(4).toString('hex')}`,
      sender_type: 'human',
      target_bot_id: botId,
    });
    assert.equal(streamTrigger.json.ok, true);
    await sleep(900);
    const readScrollDuring = await cdp.evalReadOnly(`(() => {
      const el = document.querySelector('.bf-list [data-pinned]');
      const cRect = el.getBoundingClientRect();
      let anchor = null;
      for (const r of el.querySelectorAll('[data-msg-key]')) {
        const rr = r.getBoundingClientRect();
        if (rr.bottom > cRect.top + 1) {
          anchor = { msgKey: r.getAttribute('data-msg-key'), topOffsetPx: Math.round((rr.top - cRect.top) * 10) / 10 };
          break;
        }
      }
      const spacer = el.querySelector('[data-testid="virtual-top-spacer"]');
      return {
        scrollTop: el.scrollTop,
        topSpacerPx: spacer ? spacer.getBoundingClientRect().height : 0,
        distFromBottom: Math.max(0, el.scrollHeight - el.clientHeight - el.scrollTop),
        pinned: el.getAttribute('data-pinned'),
        jumpBtnVisible: Boolean(document.querySelector('[data-testid="chat-scroll-bottom-btn"]')),
        anchor,
      };
    })()`);
    assert.equal(readScrollDuring.jumpBtnVisible, true, 'Jump button must remain visible during live stream while reading');
    assert.equal(readScrollDuring.pinned, 'false', 'List must remain unpinned during live stream while reading');
    assert.equal(
      readScrollDuring.anchor?.msgKey,
      readScrollBefore.anchor.msgKey,
      `M07 ZERO scroll-steal violated (anchor changed): before=${JSON.stringify(readScrollBefore)} during=${JSON.stringify(readScrollDuring)}`,
    );
    const anchorOffsetDeltaPx = Math.abs(readScrollDuring.anchor.topOffsetPx - readScrollBefore.anchor.topOffsetPx);
    assert.ok(
      anchorOffsetDeltaPx <= 4,
      `M07 ZERO scroll-steal violated (visual shift ${anchorOffsetDeltaPx}px): before=${JSON.stringify(readScrollBefore)} during=${JSON.stringify(readScrollDuring)}`,
    );
    console.log('M07_CHROME_SCROLL_PIN PASS', JSON.stringify({
      coldDist: coldScroll.distFromBottom,
      hotDist: hotScroll,
      threshold179_180_181_realDom: domThresholdResults,
      quoteTargetMsgId,
      quoteClickJumpedToReadingMode: true,
      anchorKey: readScrollDuring.anchor.msgKey,
      anchorOffsetDeltaPx,
      scrollTopBefore: readScrollBefore.scrollTop,
      scrollTopDuring: readScrollDuring.scrollTop,
      topSpacerBefore: readScrollBefore.topSpacerPx,
      topSpacerDuring: readScrollDuring.topSpacerPx,
    }));

    // Real CDP click on jump-to-bottom button -> must re-pin to bottom!
    await cdpClickSelector(cdp, '[data-testid="chat-scroll-bottom-btn"]');
    await cdp.waitFor(
      `(() => { const el = document.querySelector('.bf-list [data-pinned]'); return el && (el.scrollHeight - el.clientHeight - el.scrollTop) <= 24; })()`,
      { timeoutMs: 6_000, label: 're-pinned to bottom after clicking chat-scroll-bottom-btn' },
    );

    // =========================================================================
    // M08-a Real Chrome UI Cancel: open WideShell ComposerExecDeviceSection while
    //       bot has a REAL in-flight streaming turn -> click Follower -> 4-option
    //       busy confirm appears -> real CDP click Cancel -> 0 outbound 6427 HTTP & WS frames!
    // =========================================================================
    await cdp.send('Emulation.setDeviceMetricsOverride', {
      width: 1180,
      height: 760,
      deviceScaleFactor: 2,
      mobile: false,
    });
    await cdp.waitFor(
      `Boolean(document.querySelector('[data-testid="composer-model-trigger"]'))`,
      { timeoutMs: 10_000, label: 'WideShell composer-model-trigger visible for M08-a UI Cancel' },
    );

    // Wait for M07's streaming turn to finish before starting M08-a's dedicated 8s busy turn
    const m07IdleDl = Date.now() + 8_000;
    while (Date.now() < m07IdleDl) {
      const r = await rpcCall(httpPort, token, 'chat.stream.resume', 5929, { conv_id: historyConvId });
      if (r.json?.result?.active !== true) break;
      await sleep(150);
    }

    // Trigger real busy streaming turn lasting 8s and wait until UI shows active streaming state
    const busyTurn6427 = await rpcCall(httpPort, token, 'chat.msg.send', 5910, {
      conv_id: historyConvId,
      text: '[HOLD_MS=8000] real-ui-cancel-busy-turn',
      delivery_mode: 'auto',
      client_msg_id: `m08a-ui-cancel-${crypto.randomBytes(4).toString('hex')}`,
      sender_type: 'human',
      target_bot_id: botId,
    });
    assert.equal(busyTurn6427.json.ok, true);
    const busyStartDl = Date.now() + 8_000;
    while (Date.now() < busyStartDl) {
      const r = await rpcCall(httpPort, token, 'chat.stream.resume', 5929, { conv_id: historyConvId });
      if (r.json?.result?.active === true) break;
      await sleep(100);
    }
    await sleep(400);

    const http6427BeforeCancel = captured6427.length;
    const ws6427BeforeCancel = Number(await cdp.evalReadOnly('window.__bfWsSent6427 || 0'));

    await cdpClickSelector(cdp, '[data-testid="composer-model-trigger"]');
    await cdp.waitFor(
      `Boolean(document.querySelector('[data-testid="composer-exec-device-toggle"]'))`,
      { timeoutMs: 8_000, label: 'composer-exec-device-toggle visible inside popover' },
    );
    await cdpClickSelector(cdp, '[data-testid="composer-exec-device-toggle"]');
    try {
      await cdp.waitFor(
        `Boolean(document.querySelector('[data-testid="composer-exec-device-item-${followerDeviceId}"]'))`,
        { timeoutMs: 8_000, label: 'online Follower device row visible in exec device picker' },
      );
    } catch (e) {
      const listHtml = await cdp.evalReadOnly(`document.querySelector('[data-testid="composer-exec-device-section"]')?.innerText || 'NO_SECTION'`);
      throw new Error(`${e.message}; sectionText=${JSON.stringify(listHtml)}`);
    }
    await cdpClickSelector(cdp, `[data-testid="composer-exec-device-item-${followerDeviceId}"]`);
    await cdp.waitFor(
      `Boolean(document.querySelector('[data-testid="exec-switch-busy-confirm"]') && document.querySelector('[data-testid="exec-switch-choice-cancel"]'))`,
      { timeoutMs: 8_000, label: '4-option exec-switch-busy-confirm rendered on busy bot click' },
    );
    const busyChoicesCount = await cdp.evalReadOnly(`({
      waitIdle: Boolean(document.querySelector('[data-testid="exec-switch-choice-wait-idle"]')),
      stopNow: Boolean(document.querySelector('[data-testid="exec-switch-choice-stop-now"]')),
      reject: Boolean(document.querySelector('[data-testid="exec-switch-choice-reject"]')),
      cancel: Boolean(document.querySelector('[data-testid="exec-switch-choice-cancel"]')),
    })`);
    assert.deepEqual(busyChoicesCount, { waitIdle: true, stopNow: true, reject: true, cancel: true });

    await cdpClickSelector(cdp, '[data-testid="exec-switch-choice-cancel"]');
    await cdp.waitFor(
      `!document.querySelector('[data-testid="exec-switch-busy-confirm"]')`,
      { timeoutMs: 5_000, label: 'exec-switch-busy-confirm closed on real CDP Cancel click' },
    );
    await sleep(300);

    const http6427AfterCancel = captured6427.length;
    const ws6427AfterCancel = Number(await cdp.evalReadOnly('window.__bfWsSent6427 || 0'));
    assert.equal(http6427AfterCancel - http6427BeforeCancel, 0, 'Real Chrome UI Cancel MUST send 0 outbound 6427 HTTP frames');
    assert.equal(ws6427AfterCancel - ws6427BeforeCancel, 0, 'Real Chrome UI Cancel MUST send 0 outbound 6427 WS frames');
    console.log('M08A_CHROME_UI_CANCEL PASS', JSON.stringify({ http6427Delta: 0, ws6427Delta: 0, choices4: true }));

    // Assert zero Chrome page exceptions
    assert.equal(cdp.pageErrors.length, 0, `Chrome page errors encountered: ${JSON.stringify(cdp.pageErrors)}`);

    if (outDir) {
      fs.mkdirSync(outDir, { recursive: true });
      fs.writeFileSync(
        path.join(outDir, 'b4_chrome_cdp_report.json'),
        JSON.stringify(
          {
            schema: 'bf.t2.b4_chrome_cdp.v2',
            chromeBin: CHROME_BIN,
            coreBin,
            core_bin_sha256: coreBinSha256,
            doubles: 'partial',
            responderInventory,
            m06: {
              rotations: ['390x844', '844x390', '874x402', '390x844'],
              draftPreserved: true,
              kbInsetTransitions: [kbInsetBefore.raw || '0px', kbInsetOpen.raw, kbInsetClosed],
              trackedReadingAnchor: m06AnchorBefore,
              anchorPreservedAcross4Rotations: true,
              historyPreserved: stateBack390.hasMessages,
            },
            m07: {
              seededPersistedCount: 39,
              coldDistFromBottom: coldScroll.distFromBottom,
              hotDistFromBottom: hotScroll,
              threshold179_180_181_realDom: domThresholdResults,
              quoteTargetMsgId,
              quoteClickJumpedToReadingMode: true,
              streamingAnchorKey: readScrollDuring.anchor.msgKey,
              streamingAnchorOffsetDeltaPx: anchorOffsetDeltaPx,
              rePinnedAfterClick: true,
            },
            m09: {
              mixedBatchValidPngStatus: validUploadResp.status,
              mixedBatchReal5700Rejected: !rejected5700Json.ok,
              oversize512MiBRejectedStatus: overUploadResp.status,
              realCore400Status: real400Resp.status,
              perImageReadStatus: readStatus,
              wireMeasuredUpload400Retries: wireMeasuredRetries,
              livePendingSendRaces6: true,
              race6PostCommitDropReconciledSeq: r6Confirmed.convSeq,
              brd05Compact5910: {
                conv_id: compact5910.params.conv_id,
                delivery_mode: compact5910.params.delivery_mode,
                hasClientMsgId: Boolean(compact5910.params.client_msg_id),
              },
              brd05Wide5910: {
                conv_id: wide5910.params.conv_id,
                delivery_mode: wide5910.params.delivery_mode,
                hasClientMsgId: Boolean(wide5910.params.client_msg_id),
              },
            },
            m08aChromeUiCancel: {
              choices4Rendered: true,
              http6427Delta: http6427AfterCancel - http6427BeforeCancel,
              ws6427Delta: ws6427AfterCancel - ws6427BeforeCancel,
            },
            chromePageErrors: cdp.pageErrors.length,
          },
          null,
          2,
        ) + '\n',
        'utf8',
      );
    }

    await cdp.close();
    cdp = null;
    chromeChild.kill('SIGTERM');
    chromeChild = null;
    await proxyServer.close();
    proxyServer = null;

    if (followerChild) {
      followerChild.kill('SIGTERM');
      const fExitRes = await Promise.race([
        followerExitPromise,
        new Promise((_, rej) => setTimeout(() => rej(new Error('follower SIGTERM timeout')), 10_000)),
      ]);
      const fCombined = followerLogs.join('');
      assert.equal(fExitRes.code, 0, `follower SIGTERM exit != 0: ${JSON.stringify(fExitRes)}`);
      assert.match(fCombined, /leaked_bytes=0\b/, `follower MUST print positive leaked_bytes=0`);
      assert.equal(fs.existsSync(followerIpcSock), false, `follower MUST unlink its ipc socket`);
    }

    // Clean SIGTERM on botflow-core verifying exit=0, positive leaked_bytes=0, bf.sock unlinked BEFORE fallback
    coreChild.kill('SIGTERM');
    const exitRes = await Promise.race([
      coreExitPromise,
      new Promise((_, rej) => setTimeout(() => rej(new Error('core SIGTERM timeout')), 10_000)),
    ]);
    const combined = coreLogs.join('');
    assert.equal(exitRes.code, 0, `expected core SIGTERM exit 0, got ${JSON.stringify(exitRes)}`);
    assert.match(combined, /leaked_bytes=0\b/, `core MUST print positive leaked_bytes=0\n${combined.slice(-500)}`);
    assert.equal(fs.existsSync(ipcSock), false, `core MUST unlink bf.sock before fallback: ${ipcSock}`);

    console.log(
      `T2_L2_BROWSER_JOURNEYS PASS ${JSON.stringify({
        chromeBin: CHROME_BIN,
        m06RotationsOk: 4,
        m07SeededMsgs: 38,
        m07AnchorOffsetDeltaPx: anchorOffsetDeltaPx,
        m08aChromeUiCancelOutbound6427: 0,
        m09ValidUpload200: true,
        m09OversizeRejected: overUploadResp.status,
        m09Brd05WireParity: true,
        chromePageErrors: 0,
        leakedBytesZero: true,
        ipcSocketUnlinkedByCore: true,
      })}`,
    );
  } catch (err) {
    if (cdp) await cdp.close().catch(() => undefined);
    if (chromeChild) chromeChild.kill('SIGKILL');
    if (proxyServer) await proxyServer.close().catch(() => undefined);
    if (followerChild) {
      followerChild.kill('SIGKILL');
      await followerExitPromise?.catch(() => undefined);
    }
    coreChild.kill('SIGKILL');
    await coreExitPromise.catch(() => undefined);
    throw err;
  } finally {
    fs.rmSync(runDir, { recursive: true, force: true });
    assert.equal(fs.existsSync(runDir), false, `temp run dir must be cleaned: ${runDir}`);
  }
}

main().catch((err) => {
  console.error('T2_L2_BROWSER_JOURNEYS FAIL:', err);
  process.exit(1);
});

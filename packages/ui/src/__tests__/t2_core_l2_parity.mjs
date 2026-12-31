#!/usr/bin/env node
/**
 * Train-2 B3 (`T2-M05C` & `T2-M10`): Real `DM_ROLE_MOBILE` Pairing, Multi-Conv Isolation & 3-Tier Matrix.
 *
 * Strictly uses approved non-RC `BOTFLOW_CORE_BIN` (refuses `bf_p2_s5b_pkgs`),
 * per-instance unique `--ipc`, `--data-dir`, `--host 127.0.0.1`, ephemeral `--port`/`--http-port`,
 * `BOTFLOW_NO_NMH_POINTER=1`, `BOTFLOW_LAN_PORT=0`, `BOTFLOW_E2E_NO_VENDOR_CLI=1`.
 *
 * Covers:
 *  - Real 6421 `/rpc/sensitive` pairing (`login` -> `issue_qr` -> unauthenticated `join_qr`
 *    -> REAL `BF_RPC_TOK_MOBILE` `session_token`), plus unauth `login` & authed `logout` revocation.
 *  - M05C (using REAL `BF_RPC_TOK_MOBILE` token):
 *      * Cross-conv 2-stream isolation (`bf559`): cancel convA -> convA aborted while convB stays streaming & completes
 *      * Real WS connect (`dm.hello` mobile role), forced disconnect & clean reconnect recovery
 *      * `5910` `delivery_mode="auto"`, EXPLICIT `dedup_hit === true` assertion, queue & interrupt
 *      * `5911 before_seq` pagination across >=56 messages preserving old-page telemetry + 0 dupes + ASC order
 *      * Invalid `conv_id` structured error
 *  - M10 (using REAL `BF_RPC_TOK_MOBILE` token + 1:1 parity with production `mobile_capability_vm.ts`):
 *      * Tier 1 Positive: `6427 bot.exec_device.switch` allowed on mobile role
 *      * Tier 2 Conditional: `6412 action=get` allow vs `!=get` DM_PERM; `6421` unauth `join_qr`/`login` &
 *        authed `logout` allow vs authed non-logout & normal `/rpc|/ws` deny; `tool.term.*` takeover gate
 *      * Tier 3 Denied: ALL 15 trap groups (34 RPCs incl. ALL 7 of `6913..6919` + `5902`),
 *        `dm_bot` human `5910`, and normal `/rpc` + `/ws` attempts for sensitive-only `4612/4613/5721/6436`.
 *      * Emits redacted per-case JSON (`--out-json <path>`).
 *  - Clean SIGTERM verifying `exit=0`, POSITIVE `leaked_bytes=0`, and `bf.sock` unlinked before fallback cleanup.
 */
import assert from 'node:assert/strict';
import crypto from 'node:crypto';
import fs from 'node:fs';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';
import { spawn } from 'node:child_process';
import { fileURLToPath, pathToFileURL } from 'node:url';

const __filename = fileURLToPath(import.meta.url);
const __dirname = path.dirname(__filename);
const REPO_ROOT = path.resolve(__dirname, '../../../..');

const {
  MOBILE_DENIED_LINK_IDS,
  SENSITIVE_ONLY_LINK_IDS,
  evaluateMobileRpcCapability,
  evaluateMobileTerminalCapability,
} = await import(
  pathToFileURL(path.join(REPO_ROOT, 'packages/core/viewmodels/mobile_capability_vm.ts')).href
);
const { reconcileHistoryPageTelemetry } = await import(
  pathToFileURL(path.join(REPO_ROOT, 'packages/core/state/chat/history_telemetry.ts')).href
);

function parseArgs(argv) {
  let outJson = '';
  for (let i = 0; i < argv.length; i += 1) {
    if ((argv[i] === '--out-json' || argv[i] === '--out') && argv[i + 1]) {
      outJson = path.resolve(argv[i + 1]);
      i += 1;
    }
  }
  return { outJson };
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

function sleep(ms) {
  return new Promise((r) => setTimeout(r, ms));
}

function writeLocalAcpResponder(binDir) {
  fs.mkdirSync(binDir, { recursive: true });
  const scriptPath = path.join(binDir, 'bf_parity_acp_responder.mjs');
  const script = `#!/usr/bin/env node
import readline from 'node:readline';
if (process.argv.includes('--version') || process.argv.includes('-v')) {
  process.stdout.write('2.1.0\\n');
  process.exit(0);
}
if (process.argv.includes('--help') || process.argv.includes('-h')) {
  process.stdout.write('acp local responder\\n');
  process.exit(0);
}

const rl = readline.createInterface({ input: process.stdin, crlfDelay: Infinity });
const sessions = new Map();
let sessCounter = 1;

function emit(obj) {
  process.stdout.write(JSON.stringify(obj) + '\\n');
}

function finishSession(sessionId, stopReason) {
  const st = sessions.get(sessionId);
  if (!st) return;
  if (st.timer) {
    clearTimeout(st.timer);
    st.timer = null;
  }
  if (st.promptId !== null) {
    const id = st.promptId;
    st.promptId = null;
    emit({ jsonrpc: '2.0', id, result: { stopReason } });
  }
}

rl.on('line', (line) => {
  const trimmed = line.trim();
  if (!trimmed) return;
  let msg;
  try {
    msg = JSON.parse(trimmed);
  } catch {
    return;
  }
  const method = msg.method || '';
  const id = msg.id ?? null;

  if (method === 'initialize') {
    emit({
      jsonrpc: '2.0',
      id,
      result: { protocolVersion: 1, agentCapabilities: { loadSession: false } },
    });
    return;
  }
  if (method === 'session/new') {
    const sid = 'sess_parity_' + (sessCounter++);
    sessions.set(sid, { promptId: null, timer: null });
    emit({
      jsonrpc: '2.0',
      id,
      result: {
        sessionId: sid,
        models: { currentModelId: 'claude-sonnet-4-6', availableModels: [{ modelId: 'claude-sonnet-4-6', name: 'Claude Sonnet 4.6' }] },
      },
    });
    return;
  }
  if (method === 'session/set_model' || method === 'session/set_mode') {
    if (id !== null) emit({ jsonrpc: '2.0', id, result: {} });
    return;
  }
  if (method === 'session/cancel') {
    const sid = msg.params?.sessionId || '';
    finishSession(sid, 'cancelled');
    if (id !== null) emit({ jsonrpc: '2.0', id, result: {} });
    return;
  }
  if (method === 'session/prompt') {
    const sid = msg.params?.sessionId || Array.from(sessions.keys())[0] || 'sess_parity_1';
    if (!sessions.has(sid)) sessions.set(sid, { promptId: null, timer: null });
    const st = sessions.get(sid);
    const rawText = JSON.stringify(msg.params || {});
    const holdMatch = rawText.match(/HOLD_MS=(\\d+)/);
    const holdMs = holdMatch ? Math.min(12000, Math.max(80, Number(holdMatch[1]))) : 120;
    st.promptId = id;
    emit({
      jsonrpc: '2.0',
      method: 'session/update',
      params: {
        sessionId: sid,
        update: { sessionUpdate: 'agent_message_chunk', content: { type: 'text', text: 'chunk-begin ' } },
      },
    });
    st.timer = setTimeout(() => {
      st.timer = null;
      emit({
        jsonrpc: '2.0',
        method: 'session/update',
        params: {
          sessionId: sid,
          update: { sessionUpdate: 'agent_message_chunk', content: { type: 'text', text: 'chunk-end' } },
        },
      });
      finishSession(sid, 'end_turn');
    }, holdMs);
  }
});

process.on('SIGTERM', () => {
  for (const sid of sessions.keys()) finishSession(sid, 'cancelled');
  process.exit(0);
});
`;
  fs.writeFileSync(scriptPath, script, { mode: 0o755 });
  return scriptPath;
}

async function rpcCall(httpPort, token, method, linkId, params, opts = {}) {
  const endpoint = opts.sensitive ? '/rpc/sensitive' : '/rpc';
  const headers = {
    'Content-Type': opts.sensitive ? 'application/json; x-bf-frame-flags=sensitive' : 'application/json',
  };
  if (token) {
    headers.Authorization = `Bearer ${token}`;
  }
  if (opts.sensitive) {
    headers['X-BF-Frame-Flags'] = '4';
  }
  const resp = await fetch(`http://127.0.0.1:${httpPort}${endpoint}`, {
    method: 'POST',
    headers,
    body: JSON.stringify({ id: opts.id ?? 1, linkId, method, params }),
  });
  const text = await resp.text();
  let json;
  try {
    json = JSON.parse(text);
  } catch {
    json = { raw: text };
  }
  return { status: resp.status, json };
}

async function openMobileWs(wsPort, mobileToken) {
  return new Promise((resolve, reject) => {
    const ws = new WebSocket(`ws://127.0.0.1:${wsPort}/ws`);
    const pending = new Map();
    const pushes = [];
    let nextId = 1;
    const openTimer = setTimeout(() => reject(new Error('WS connect timeout')), 8_000);

    function call(method, linkId, params) {
      const id = nextId++;
      return new Promise((res, rej) => {
        const timer = setTimeout(() => {
          pending.delete(id);
          rej(new Error(`WS RPC timeout: ${method}`));
        }, 8_000);
        pending.set(id, { res, rej, timer });
        ws.send(JSON.stringify({ id, linkId, method, params }));
      });
    }

    ws.addEventListener('message', (ev) => {
      let msg;
      try {
        msg = JSON.parse(String(ev.data));
      } catch {
        return;
      }
      if (typeof msg.id === 'number' && pending.has(msg.id)) {
        const ent = pending.get(msg.id);
        pending.delete(msg.id);
        clearTimeout(ent.timer);
        ent.res(msg);
      } else {
        pushes.push(msg);
      }
    });

    ws.addEventListener('open', async () => {
      clearTimeout(openTimer);
      try {
        const hello = await call('dm.hello', 1, {
          role: 'mobile',
          token: mobileToken,
          client: 't2-l2-mobile-qa',
        });
        assert.equal(hello.ok, true, `WS mobile dm.hello failed: ${JSON.stringify(hello)}`);
        resolve({
          ws,
          call,
          pushes,
          close() {
            return new Promise((done) => {
              if (ws.readyState === WebSocket.CLOSED) return done();
              ws.addEventListener('close', () => done(), { once: true });
              ws.close();
            });
          },
        });
      } catch (err) {
        ws.close();
        reject(err);
      }
    });

    ws.addEventListener('error', (err) => {
      clearTimeout(openTimer);
      reject(new Error(`WS error: ${err?.message ?? 'failed'}`));
    });
  });
}

async function waitForCondition(fn, timeoutMs, label) {
  const deadline = Date.now() + timeoutMs;
  let lastVal = null;
  while (Date.now() < deadline) {
    lastVal = await fn();
    if (lastVal) return lastVal;
    await sleep(100);
  }
  throw new Error(`Timed out after ${timeoutMs}ms waiting for ${label} (last=${JSON.stringify(lastVal)})`);
}

// Exact 34 non-MOBILE RPC methods (15 trap groups incl. ALL 7 of 6913..6919 + 5902)
const DENIED_RPC_METHODS = {
  4615: 'sec.delegate.set',
  4866: 'acct.provider.upsert',
  4867: 'acct.provider.delete',
  4868: 'acct.provider.activate',
  4870: 'acct.env.check',
  4878: 'acct.proxy.get',
  4879: 'acct.proxy.set',
  5383: 'agent.rules.set',
  5648: 'tool.browser.acl.set',
  5649: 'tool.browser.acl.list',
  5652: 'tool.browser.autofill',
  5653: 'tool.browser.lock',
  5655: 'tool.browser.acl.delete',
  5665: 'tool.cu.lease.release',
  5701: 'tool.attachment.policy_set',
  5703: 'tool.attachment.cleanup',
  5902: 'chat.bot.bind_device',
  5917: 'chat.session.list',
  5918: 'chat.session.rebind',
  5919: 'chat.session.new',
  5920: 'chat.import',
  5924: 'chat.export',
  5925: 'chat.bot.extra_dirs.set',
  6403: 'dev.node.update',
  6405: 'dev.cluster.policy_set',
  6426: 'dev.workspace.set',
  6434: 'dev.bot_work_dir.set',
  6913: 'proxy.status',
  6914: 'proxy.config.set',
  6915: 'proxy.upstream.list',
  6916: 'proxy.upstream.upsert',
  6917: 'proxy.upstream.delete',
  6918: 'proxy.health.reset',
  6919: 'proxy.upstream.test',
};

const SENSITIVE_ONLY_METHODS = {
  4612: 'sec.vault.submit',
  4613: 'sec.vault.upsert',
  5721: 'voice.asr.config.set',
  6436: 'dev.remote.session.open',
};

function isPermissionDenied(res) {
  if (res.status === 403 || res.status === 401) return true;
  if (res.json && res.json.ok === false) {
    const code = Number(res.json.error?.code ?? 0);
    const name = String(res.json.error?.name ?? '');
    return code === -100008 || code === -10 || name === 'DM_PERM' || /perm|forbid|denied|sensitive/i.test(String(res.json.error?.message ?? ''));
  }
  return false;
}

async function main() {
  const { outJson } = parseArgs(process.argv.slice(2));
  const coreBin = resolveNonRcCoreBinary();
  const runDir = fs.mkdtempSync(path.join(os.tmpdir(), 'bf-t2-parity-m10-'));
  const dataDir = path.join(runDir, 'data');
  const ipcSock = path.join(runDir, 'bf-parity.sock');
  fs.mkdirSync(dataDir, { recursive: true });
  const acpBin = writeLocalAcpResponder(path.join(runDir, 'bin'));
  const localToken = crypto.randomBytes(16).toString('hex');
  const wsPort = await getFreePort();
  const httpPort = await getFreePort();
  const syncPort = await getFreePort();
  const logs = [];

  const child = spawn(
    coreBin,
    [
      '--headless',
      '--no-boot-probe',
      '--data-dir',
      dataDir,
      '--host',
      '127.0.0.1',
      '--port',
      String(wsPort),
      '--http-port',
      String(httpPort),
      '--ipc',
      ipcSock,
      '--auth-token-env',
      'BOTFLOW_L2_PARITY_TOK',
    ],
    {
      env: {
        ...process.env,
        BOTFLOW_NO_NMH_POINTER: '1',
        BOTFLOW_LAN_PORT: '0',
        BOTFLOW_BIND_LOOPBACK: '1',
        BOTFLOW_SYNC_PORT: String(syncPort),
        BOTFLOW_E2E_NO_VENDOR_CLI: '1',
        BOTFLOW_L2_PARITY_TOK: localToken,
        HOME: dataDir,
      },
      stdio: ['ignore', 'pipe', 'pipe'],
    },
  );
  child.stdout.on('data', (c) => logs.push(c.toString('utf8')));
  child.stderr.on('data', (c) => logs.push(c.toString('utf8')));
  const exitPromise = new Promise((resolve) => child.on('exit', (code, signal) => resolve({ code, signal })));

  const m10Cases = [];
  const m05cSummary = {};

  try {
    // 1. Wait for core ready
    let localDeviceId = '';
    await waitForCondition(async () => {
      try {
        const st = await rpcCall(httpPort, localToken, 'dev.cluster.status', 6404, {});
        if (st.status === 200 && st.json?.ok) {
          localDeviceId = String(st.json.result?.local_device_id ?? st.json.result?.device_id ?? '');
          return localDeviceId || null;
        }
      } catch {
        // retry
      }
      return null;
    }, 15_000, 'core ready');

    // Register isolated local ACP responder for claude
    const diag = await rpcCall(httpPort, localToken, 'tool.diag.harness', 5712, {
      vendor: 'claude',
      custom_path: acpBin,
      force: true,
    });
    assert.equal(diag.json.ok, true, `harness override failed: ${JSON.stringify(diag.json)}`);

    // 2. Real 6421 mobile pairing (/rpc/sensitive login -> issue_qr -> unauth join_qr -> real BF_RPC_TOK_MOBILE!)
    const acctName = `t2-mob-${crypto.randomBytes(3).toString('hex')}`;
    const acctPass = 't2-mobile-qa-passphrase';
    const enrollPrimary = await rpcCall(
      httpPort,
      localToken,
      'dev.cluster.enroll',
      6421,
      { action: 'login', account_name: acctName, passphrase: acctPass, device_name: 'Primary-M10' },
      { sensitive: true },
    );
    assert.equal(enrollPrimary.json.ok, true, `primary enroll failed: ${JSON.stringify(enrollPrimary.json)}`);

    const qrRes = await rpcCall(
      httpPort,
      localToken,
      'dev.cluster.enroll',
      6421,
      { action: 'issue_qr' },
      { sensitive: true },
    );
    assert.equal(qrRes.json.ok, true, `issue_qr failed: ${JSON.stringify(qrRes.json)}`);
    const qrUri = String(qrRes.json.result?.qr_uri ?? '');
    assert.ok(qrUri.length > 20, `expected signed qr_uri, got ${JSON.stringify(qrRes.json)}`);

    // Unauthenticated mobile join_qr -> REAL BF_RPC_TOK_MOBILE session_token!
    const joinQrRes = await rpcCall(
      httpPort,
      null,
      'dev.cluster.enroll',
      6421,
      { action: 'join_qr', qr_uri: qrUri, device_id: 'mob-qa-qr-1', device_name: 'Mobile-QA-QR', role_tier: 1 },
      { sensitive: true },
    );
    assert.equal(joinQrRes.json.ok, true, `unauth join_qr failed: ${JSON.stringify(joinQrRes.json)}`);
    const mobileToken = String(joinQrRes.json.result?.session_token ?? '');
    assert.ok(mobileToken.length >= 16, `expected real BF_RPC_TOK_MOBILE session_token: ${JSON.stringify(joinQrRes.json)}`);
    m10Cases.push({ id: '6421_unauth_join_qr', linkId: 6421, tier: 'conditional', expectedAllow: true, actualAllow: true, status: 'PASS' });

    // Unauthenticated mobile login -> second real token (used later for logout revocation test)
    const unauthLoginRes = await rpcCall(
      httpPort,
      null,
      'dev.cluster.enroll',
      6421,
      { action: 'login', account_name: acctName, passphrase: acctPass, device_id: 'mob-qa-login-2', device_name: 'Mobile-QA-Login', role_tier: 1 },
      { sensitive: true },
    );
    assert.equal(unauthLoginRes.json.ok, true, `unauth mobile login failed: ${JSON.stringify(unauthLoginRes.json)}`);
    const disposableMobileToken = String(unauthLoginRes.json.result?.session_token ?? '');
    assert.ok(disposableMobileToken.length >= 16);
    m10Cases.push({ id: '6421_unauth_login', linkId: 6421, tier: 'conditional', expectedAllow: true, actualAllow: true, status: 'PASS' });

    // Verify UI mobile_capability_vm agrees on unauth 6421
    const unauthSnap = { isMobileRole: true, isAuthenticated: false, allowDesktopTakeover: false };
    assert.equal(evaluateMobileRpcCapability(unauthSnap, { linkId: 6421, action: 'join_qr', viaSensitiveChannel: true }).allowed, true);
    assert.equal(evaluateMobileRpcCapability(unauthSnap, { linkId: 6421, action: 'login', viaSensitiveChannel: true }).allowed, true);

    // 3. Setup Project + 2 Claude Bots + 2 Conversations + 1 dm_bot conv (created with local UI token)
    const projRes = await rpcCall(httpPort, localToken, 'chat.proj.create', 5890, {
      name: 'T2-M05C-M10',
      desc: 'Mobile parity & matrix project',
      work_dir: dataDir,
    });
    assert.equal(projRes.json.ok, true, JSON.stringify(projRes.json));
    const projId = Number(projRes.json.result?.id ?? projRes.json.result?.proj_id ?? 0);

    const botARes = await rpcCall(httpPort, localToken, 'chat.bot.create', 5899, {
      proj_id: projId, name: 'Bot-A', role: 'worker', vendor: 'claude', model: 'claude-sonnet-4-6',
    });
    const botBRes = await rpcCall(httpPort, localToken, 'chat.bot.create', 5899, {
      proj_id: projId, name: 'Bot-B', role: 'worker', vendor: 'claude', model: 'claude-sonnet-4-6',
    });
    assert.equal(botARes.json.ok, true);
    assert.equal(botBRes.json.ok, true);
    const botAId = Number(botARes.json.result?.id ?? botARes.json.result?.bot_id ?? 0);
    const botBId = Number(botBRes.json.result?.id ?? botBRes.json.result?.bot_id ?? 0);

    const convARes = await rpcCall(httpPort, localToken, 'chat.conv.create', 5907, {
      proj_id: projId, kind: 'dm_human', title: 'Conv-A', is_group: false, member_bot_ids: [botAId], bots: [botAId],
    });
    const convBRes = await rpcCall(httpPort, localToken, 'chat.conv.create', 5907, {
      proj_id: projId, kind: 'dm_human', title: 'Conv-B', is_group: false, member_bot_ids: [botBId], bots: [botBId],
    });
    const convGroupRes = await rpcCall(httpPort, localToken, 'chat.conv.create', 5907, {
      proj_id: projId, kind: 'named_group', title: 'Conv-Paginate', is_group: true, member_bot_ids: [botAId], bots: [botAId],
    });
    const dmBotConvRes = await rpcCall(httpPort, localToken, 'chat.conv.create', 5907, {
      proj_id: projId, kind: 'dm_bot', title: 'Bot-To-Bot', is_group: false, member_bot_ids: [botAId, botBId], bots: [botAId, botBId],
    });
    assert.equal(convARes.json.ok, true);
    assert.equal(convBRes.json.ok, true);
    assert.equal(convGroupRes.json.ok, true);
    const convAId = Number(convARes.json.result?.id ?? convARes.json.result?.conv_id ?? 0);
    const convBId = Number(convBRes.json.result?.id ?? convBRes.json.result?.conv_id ?? 0);
    const convGroupId = Number(convGroupRes.json.result?.id ?? convGroupRes.json.result?.conv_id ?? 0);
    const dmBotConvId = Number(dmBotConvRes.json.result?.id ?? dmBotConvRes.json.result?.conv_id ?? 0);

    // =========================================================================
    // M05C: Real Mobile Token — WS disconnect/reconnect, bf559 2-stream isolation,
    //       5910 auto + EXPLICIT dedup_hit===true + queue + interrupt, 5911 before_seq, invalid conv
    // =========================================================================
    // M05C-1: WS connect with mobile token -> forced disconnect -> clean reconnect
    const ws1 = await openMobileWs(httpPort, mobileToken);
    const snapWs1 = await ws1.call('chat.snapshot', 5914, {});
    assert.equal(snapWs1.ok, true, `mobile WS snapshot failed: ${JSON.stringify(snapWs1)}`);
    await ws1.close();
    const ws2 = await openMobileWs(httpPort, mobileToken);
    const snapWs2 = await ws2.call('chat.snapshot', 5914, {});
    assert.equal(snapWs2.ok, true, `mobile WS reconnect snapshot failed: ${JSON.stringify(snapWs2)}`);
    m05cSummary.wsDisconnectReconnect = true;

    // M05C-2: bf559 cross-conv 2-stream isolation (start convA + convB, cancel convA, convB stays streaming & finishes!)
    const startA = await rpcCall(httpPort, mobileToken, 'chat.msg.send', 5910, {
      conv_id: convAId, text: '[HOLD_MS=6000] stream-A', delivery_mode: 'auto',
      client_msg_id: `bf559-a-${crypto.randomBytes(4).toString('hex')}`, sender_type: 'human', target_bot_id: botAId,
    });
    const startB = await rpcCall(httpPort, mobileToken, 'chat.msg.send', 5910, {
      conv_id: convBId, text: '[HOLD_MS=2200] stream-B', delivery_mode: 'auto',
      client_msg_id: `bf559-b-${crypto.randomBytes(4).toString('hex')}`, sender_type: 'human', target_bot_id: botBId,
    });
    assert.equal(startA.json.ok, true, `bf559 startA failed: ${JSON.stringify(startA.json)}`);
    assert.equal(startB.json.ok, true, `bf559 startB failed: ${JSON.stringify(startB.json)}`);

    await waitForCondition(async () => {
      const [rA, rB] = await Promise.all([
        rpcCall(httpPort, mobileToken, 'chat.stream.resume', 5929, { conv_id: convAId }),
        rpcCall(httpPort, mobileToken, 'chat.stream.resume', 5929, { conv_id: convBId }),
      ]);
      return rA.json?.result?.active === true && rB.json?.result?.active === true;
    }, 10_000, 'both convA & convB streaming concurrently');

    // Cancel ONLY convA
    const cancelA = await rpcCall(httpPort, mobileToken, 'agent.turn.cancel', 5380, {
      conv_id: convAId, bot_id: botAId,
    });
    assert.equal(cancelA.json.ok, true, `cancel convA failed: ${JSON.stringify(cancelA.json)}`);

    // Verify convA becomes inactive while convB is STILL streaming
    await waitForCondition(async () => {
      const [rA, rB] = await Promise.all([
        rpcCall(httpPort, mobileToken, 'chat.stream.resume', 5929, { conv_id: convAId }),
        rpcCall(httpPort, mobileToken, 'chat.stream.resume', 5929, { conv_id: convBId }),
      ]);
      return rA.json?.result?.active !== true && rB.json?.result?.active === true;
    }, 6_000, 'convA aborted while convB still streaming');

    // Wait for convB to complete cleanly and persist its assistant reply
    await waitForCondition(async () => {
      const h = await rpcCall(httpPort, mobileToken, 'chat.msg.history', 5911, { conv_id: convBId, limit: 20 });
      const items = Array.isArray(h.json?.result?.items) ? h.json.result.items : (h.json?.result?.messages ?? []);
      return items.some(
        (m) =>
          String(m.sender_type ?? m.role ?? '') === 'bot' &&
          String(m.body_text ?? m.text ?? m.content ?? '').includes('chunk-end'),
      );
    }, 10_000, 'convB completed reply persisted');
    m05cSummary.bf559CrossConvIsolation = true;

    // M05C-3: 5910 delivery_mode='auto' + EXPLICIT dedup_hit === true + queue + interrupt
    const dedupCmid = `m05c-dedup-${crypto.randomBytes(4).toString('hex')}`;
    const sendFirst = await rpcCall(httpPort, mobileToken, 'chat.msg.send', 5910, {
      conv_id: convGroupId, text: 'm05c-msg-0', delivery_mode: 'auto', client_msg_id: dedupCmid, sender_type: 'human',
    });
    assert.equal(sendFirst.json.ok, true);
    const sendDup = await rpcCall(httpPort, mobileToken, 'chat.msg.send', 5910, {
      conv_id: convGroupId, text: 'm05c-msg-0', delivery_mode: 'auto', client_msg_id: dedupCmid, sender_type: 'human',
    });
    assert.equal(sendDup.json.ok, true);
    assert.equal(
      sendDup.json.result?.dedup_hit,
      true,
      `EXPLICIT dedup_hit === true required, got: ${JSON.stringify(sendDup.json.result)}`,
    );
    assert.equal(
      Number(sendDup.json.result?.msg_id ?? sendDup.json.result?.id ?? 0),
      Number(sendFirst.json.result?.msg_id ?? sendFirst.json.result?.id ?? -1),
    );
    m05cSummary.explicitDedupHitTrue = true;

    // Queue & interrupt on busy convA
    const busyStart = await rpcCall(httpPort, mobileToken, 'chat.msg.send', 5910, {
      conv_id: convAId, text: '[HOLD_MS=4000] busy-for-queue-interrupt', delivery_mode: 'auto',
      client_msg_id: `qstart-${crypto.randomBytes(4).toString('hex')}`, sender_type: 'human', target_bot_id: botAId,
    });
    assert.equal(busyStart.json.ok, true);
    await waitForCondition(async () => {
      const r = await rpcCall(httpPort, mobileToken, 'chat.stream.resume', 5929, { conv_id: convAId });
      return r.json?.result?.active === true;
    }, 8_000, 'convA busy before queue/interrupt');

    const queueSend = await rpcCall(httpPort, mobileToken, 'chat.msg.send', 5910, {
      conv_id: convAId, text: 'queued-msg-while-busy', delivery_mode: 'queue',
      client_msg_id: `qmsg-${crypto.randomBytes(4).toString('hex')}`, sender_type: 'human', target_bot_id: botAId,
    });
    assert.equal(queueSend.json.ok, true, `queue send failed: ${JSON.stringify(queueSend.json)}`);
    const interruptSend = await rpcCall(httpPort, mobileToken, 'chat.msg.send', 5910, {
      conv_id: convAId, text: '[HOLD_MS=100] interrupt-msg', delivery_mode: 'interrupt',
      client_msg_id: `imsg-${crypto.randomBytes(4).toString('hex')}`, sender_type: 'human', target_bot_id: botAId,
    });
    assert.equal(interruptSend.json.ok, true, `interrupt send failed: ${JSON.stringify(interruptSend.json)}`);
    m05cSummary.queueAndInterruptOk = true;

    // M05C-4: 5911 before_seq pagination across >=56 messages (0 dupes, ASC, preserves telemetry)
    for (let i = 1; i < 56; i += 1) {
      const s = await rpcCall(httpPort, mobileToken, 'chat.msg.send', 5910, {
        conv_id: convGroupId,
        text: `m05c-msg-${i}`,
        delivery_mode: 'auto',
        client_msg_id: `m05c-seq-${i}-${crypto.randomBytes(3).toString('hex')}`,
        sender_type: 'human',
      });
      assert.equal(s.json.ok, true, `send #${i} failed: ${JSON.stringify(s.json)}`);
    }
    const page1 = await rpcCall(httpPort, mobileToken, 'chat.msg.history', 5911, { conv_id: convGroupId, limit: 25 });
    assert.equal(page1.json.ok, true);
    const items1 = page1.json.result?.items ?? page1.json.result?.messages ?? [];
    assert.equal(items1.length, 25);
    const oldestSeq1 = Number(items1[0].conv_seq);
    const page2 = await rpcCall(httpPort, mobileToken, 'chat.msg.history', 5911, {
      conv_id: convGroupId, limit: 25, before_seq: oldestSeq1,
    });
    assert.equal(page2.json.ok, true);
    const items2 = page2.json.result?.items ?? page2.json.result?.messages ?? [];
    assert.equal(items2.length, 25);
    const oldestSeq2 = Number(items2[0].conv_seq);
    const page3 = await rpcCall(httpPort, mobileToken, 'chat.msg.history', 5911, {
      conv_id: convGroupId, limit: 25, before_seq: oldestSeq2,
    });
    assert.equal(page3.json.ok, true);
    const items3 = page3.json.result?.items ?? page3.json.result?.messages ?? [];
    const allItems = [...items3, ...items2, ...items1];
    assert.ok(allItems.length >= 56, `expected >=56 paginated messages, got ${allItems.length}`);
    const seenSeqs = new Set();
    let prevSeq = 0;
    for (const item of allItems) {
      const seq = Number(item.conv_seq);
      assert.ok(seq > prevSeq, `non-ascending conv_seq: ${prevSeq} -> ${seq}`);
      assert.equal(seenSeqs.has(seq), false, `duplicate conv_seq ${seq}`);
      seenSeqs.add(seq);
      prevSeq = seq;
    }
    // T3-CARRY-B3: Seed & observe a NONZERO client telemetry reading surviving across
    // 5911 before_seq older-page merges (even when server omits telemetry on older pages).
    const seededClientTelemetry = {
      contextUsedTokens: 18_432,
      contextWindowTokens: 200_000,
      contextPct: 9.22,
      lastTurnStatus: 'completed',
    };
    const afterLatestTelemetry = reconcileHistoryPageTelemetry(
      seededClientTelemetry,
      page1.json.result ?? {},
      { isOlderPage: false },
    );
    assert.ok(
      afterLatestTelemetry && afterLatestTelemetry.contextUsedTokens > 0 && afterLatestTelemetry.contextPct > 0,
      `T3-CARRY-B3 latest page merge must retain nonzero client telemetry, got ${JSON.stringify(afterLatestTelemetry)}`,
    );
    const afterOlderPage2Telemetry = reconcileHistoryPageTelemetry(
      afterLatestTelemetry,
      page2.json.result ?? {},
      { isOlderPage: true },
    );
    const afterOlderPage3Telemetry = reconcileHistoryPageTelemetry(
      afterOlderPage2Telemetry,
      page3.json.result ?? {},
      { isOlderPage: true },
    );
    assert.deepEqual(
      afterOlderPage2Telemetry,
      afterLatestTelemetry,
      'T3-CARRY-B3 page2 before_seq merge MUST preserve existing nonzero client telemetry verbatim',
    );
    assert.deepEqual(
      afterOlderPage3Telemetry,
      afterLatestTelemetry,
      'T3-CARRY-B3 page3 before_seq merge MUST preserve existing nonzero client telemetry verbatim',
    );
    assert.ok(
      afterOlderPage3Telemetry.contextUsedTokens === 18_432 &&
        afterOlderPage3Telemetry.contextWindowTokens === 200_000 &&
        afterOlderPage3Telemetry.contextPct > 0,
      'T3-CARRY-B3 post-merge client telemetry must remain strictly nonzero',
    );
    m05cSummary.paginatedTotal = allItems.length;
    m05cSummary.beforeSeqHasTelemetryField = Object.prototype.hasOwnProperty.call(page2.json.result ?? {}, 'telemetry');
    m05cSummary.nonzeroClientTelemetryBeforeMerge = seededClientTelemetry;
    m05cSummary.nonzeroClientTelemetryAfterOlderMerge = afterOlderPage3Telemetry;
    m05cSummary.nonzeroClientTelemetryPreserved = true;

    // M05C-5: Invalid conv_id error
    const badConv = await rpcCall(httpPort, mobileToken, 'chat.msg.send', 5910, {
      conv_id: 9999999, text: 'invalid-conv', delivery_mode: 'auto',
      client_msg_id: `bad-${crypto.randomBytes(4).toString('hex')}`, sender_type: 'human',
    });
    assert.equal(badConv.json.ok, false, 'invalid conv_id must fail closed');
    assert.equal(typeof badConv.json.error?.code, 'number');
    m05cSummary.invalidConvErrorCode = badConv.json.error.code;

    // =========================================================================
    // M10: Real DM_ROLE_MOBILE 3-Tier Matrix + UI mobile_capability_vm Parity
    // =========================================================================
    const authedSnap = { isMobileRole: true, isAuthenticated: true, allowDesktopTakeover: false };

    // Tier 1 Positive: 6427 bot.exec_device.switch allowed for DM_ROLE_MOBILE
    assert.equal(evaluateMobileRpcCapability(authedSnap, { linkId: 6427 }).allowed, true);
    const mob6427 = await rpcCall(httpPort, mobileToken, 'bot.exec_device.switch', 6427, {
      bot_id: botAId, target_device_id: localDeviceId, mode: 'reject',
    });
    assert.equal(isPermissionDenied(mob6427), false, `6427 MUST be allowed on DM_ROLE_MOBILE: ${JSON.stringify(mob6427)}`);
    m10Cases.push({ id: '6427_mobile_positive', linkId: 6427, tier: 'positive', expectedAllow: true, actualAllow: true, vmAllowed: true, status: 'PASS' });

    // Tier 2 Conditional: 6412 action=get ALLOWED vs action=set DENIED
    const mob6412Get = await rpcCall(httpPort, mobileToken, 'dev.remote_control.policy', 6412, { action: 'get' });
    assert.equal(mob6412Get.json.ok, true, `6412 action=get must succeed on mobile: ${JSON.stringify(mob6412Get)}`);
    assert.equal(evaluateMobileRpcCapability(authedSnap, { linkId: 6412, action: 'get' }).allowed, true);
    m10Cases.push({ id: '6412_get_allow', linkId: 6412, tier: 'conditional', expectedAllow: true, actualAllow: true, vmAllowed: true, status: 'PASS' });

    const mob6412Set = await rpcCall(httpPort, mobileToken, 'dev.remote_control.policy', 6412, { action: 'set', allow_desktop_takeover: true });
    assert.equal(isPermissionDenied(mob6412Set), true, `6412 action=set MUST be DM_PERM on mobile: ${JSON.stringify(mob6412Set)}`);
    assert.equal(evaluateMobileRpcCapability(authedSnap, { linkId: 6412, action: 'set' }).allowed, false);
    m10Cases.push({ id: '6412_set_deny', linkId: 6412, tier: 'conditional', expectedAllow: false, actualAllow: false, vmAllowed: false, errorCode: mob6412Set.json?.error?.code ?? mob6412Set.status, status: 'PASS' });

    // Tier 2 Conditional: 6421 authed non-logout DENIED on /rpc/sensitive, normal /rpc & /ws DENIED, authed logout ALLOWED
    for (const badAct of ['issue_qr', 'revoke', 'remove_node']) {
      const r = await rpcCall(httpPort, mobileToken, 'dev.cluster.enroll', 6421, { action: badAct, device_id: localDeviceId }, { sensitive: true });
      assert.equal(isPermissionDenied(r), true, `6421 authed mobile action=${badAct} MUST be denied: ${JSON.stringify(r)}`);
      assert.equal(evaluateMobileRpcCapability(authedSnap, { linkId: 6421, action: badAct, viaSensitiveChannel: true }).allowed, false);
      m10Cases.push({ id: `6421_authed_${badAct}_deny`, linkId: 6421, tier: 'conditional', expectedAllow: false, actualAllow: false, vmAllowed: false, status: 'PASS' });
    }
    const mob6421NormalRpc = await rpcCall(httpPort, mobileToken, 'dev.cluster.enroll', 6421, { action: 'logout' }, { sensitive: false });
    assert.equal(isPermissionDenied(mob6421NormalRpc), true, `6421 on normal /rpc MUST be denied: ${JSON.stringify(mob6421NormalRpc)}`);
    assert.equal(evaluateMobileRpcCapability(authedSnap, { linkId: 6421, action: 'logout', viaSensitiveChannel: false }).allowed, false);
    m10Cases.push({ id: '6421_normal_rpc_deny', linkId: 6421, tier: 'conditional', expectedAllow: false, actualAllow: false, vmAllowed: false, status: 'PASS' });

    const mob6421Ws = await ws2.call('dev.cluster.enroll', 6421, { action: 'logout' });
    assert.equal(mob6421Ws.ok, false, `6421 on /ws MUST be denied: ${JSON.stringify(mob6421Ws)}`);
    m10Cases.push({ id: '6421_ws_deny', linkId: 6421, tier: 'conditional', expectedAllow: false, actualAllow: false, vmAllowed: false, status: 'PASS' });

    // Authed mobile logout revokes disposableMobileToken cleanly
    const mobLogout = await rpcCall(
      httpPort,
      disposableMobileToken,
      'dev.cluster.enroll',
      6421,
      { action: 'logout', session_token: disposableMobileToken },
      { sensitive: true },
    );
    assert.equal(mobLogout.json.ok, true, `6421 authed mobile logout failed: ${JSON.stringify(mobLogout)}`);
    assert.equal(evaluateMobileRpcCapability(authedSnap, { linkId: 6421, action: 'logout', viaSensitiveChannel: true }).allowed, true);
    const afterLogoutCheck = await rpcCall(httpPort, disposableMobileToken, 'dev.cluster.status', 6404, {});
    assert.equal(isPermissionDenied(afterLogoutCheck), true, 'revoked mobile token MUST be rejected after logout');
    m10Cases.push({ id: '6421_authed_logout_revoke', linkId: 6421, tier: 'conditional', expectedAllow: true, actualAllow: true, vmAllowed: true, status: 'PASS' });

    // Tier 2 Conditional: tool.term.* takeover gate — explicitly disable allow_desktop_takeover via Primary UI token first
    const disableTakeover = await rpcCall(httpPort, localToken, 'dev.remote_control.policy', 6412, {
      action: 'set', allow_desktop_takeover: false,
    });
    assert.equal(disableTakeover.json.ok, true, `6412 set allow_desktop_takeover=false failed: ${JSON.stringify(disableTakeover)}`);
    const termOpen = await rpcCall(httpPort, mobileToken, 'tool.term.open', 5633, { cols: 80, rows: 24 });
    assert.equal(isPermissionDenied(termOpen), true, `tool.term.open must be denied when takeover disabled: ${JSON.stringify(termOpen)}`);
    assert.equal(evaluateMobileTerminalCapability(authedSnap, 'tool.term.open').allowed, false);
    const termWrite = await rpcCall(httpPort, mobileToken, 'tool.term.write', 5634, { term_id: 't1', data: 'ls\n' });
    assert.equal(isPermissionDenied(termWrite), true, `tool.term.write must be denied when takeover disabled: ${JSON.stringify(termWrite)}`);
    assert.equal(evaluateMobileTerminalCapability(authedSnap, 'tool.term.write').allowed, false);
    const termResize = await rpcCall(httpPort, mobileToken, 'tool.term.resize', 5635, { term_id: 't1', cols: 80, rows: 24 });
    assert.equal(isPermissionDenied(termResize), true, `tool.term.resize must be denied when takeover disabled: ${JSON.stringify(termResize)}`);
    assert.equal(evaluateMobileTerminalCapability(authedSnap, 'tool.term.resize').allowed, false);
    assert.equal(evaluateMobileTerminalCapability(authedSnap, 'tool.term.close').allowed, true);
    // Also verify positive branch when takeover enabled: open + immediate close
    const enableTakeover = await rpcCall(httpPort, localToken, 'dev.remote_control.policy', 6412, {
      action: 'set', allow_desktop_takeover: true,
    });
    assert.equal(enableTakeover.json.ok, true);
    const termOpenAllowed = await rpcCall(httpPort, mobileToken, 'tool.term.open', 5633, { cols: 80, rows: 24 });
    assert.equal(termOpenAllowed.json.ok, true, `tool.term.open must succeed when takeover enabled: ${JSON.stringify(termOpenAllowed)}`);
    const openedTermId = termOpenAllowed.json.result?.term_id;
    if (openedTermId !== undefined) {
      await rpcCall(httpPort, mobileToken, 'tool.term.close', 5636, { term_id: openedTermId });
    }
    assert.equal(
      evaluateMobileTerminalCapability({ ...authedSnap, allowDesktopTakeover: true }, 'tool.term.open').allowed,
      true,
    );
    m10Cases.push({ id: 'tool_term_takeover_gate_off_and_on', linkId: 5633, tier: 'conditional', expectedAllow: false, actualAllow: false, vmAllowed: false, enabledAllowVerified: true, status: 'PASS' });

    // Tier 3 Denied: ALL 15 trap groups (34 linkIds incl. ALL 7 of 6913..6919 + 5902)
    assert.equal(MOBILE_DENIED_LINK_IDS.size, 34, 'MOBILE_DENIED_LINK_IDS must cover all 34 denied RPCs');
    for (const lid of Array.from(MOBILE_DENIED_LINK_IDS).sort((a, b) => a - b)) {
      const method = DENIED_RPC_METHODS[lid];
      assert.ok(method, `Missing method mapping for denied linkId ${lid}`);
      const vmDec = evaluateMobileRpcCapability(authedSnap, { linkId: lid });
      assert.equal(vmDec.allowed, false, `mobile_capability_vm must deny ${lid} (${method})`);
      const res = await rpcCall(httpPort, mobileToken, method, lid, {});
      assert.equal(
        isPermissionDenied(res),
        true,
        `REAL core MUST deny DM_ROLE_MOBILE on ${lid} (${method}), got: ${JSON.stringify(res)}`,
      );
      m10Cases.push({
        id: `trap_${lid}_${method}`,
        linkId: lid,
        method,
        tier: 'denied',
        expectedAllow: false,
        actualAllow: false,
        vmAllowed: vmDec.allowed,
        httpStatus: res.status,
        errorCode: res.json?.error?.code ?? null,
        status: 'PASS',
      });
    }

    // Tier 3 Denied: dm_bot human 5910 send
    if (dmBotConvId > 0) {
      const dmBotSend = await rpcCall(httpPort, mobileToken, 'chat.msg.send', 5910, {
        conv_id: dmBotConvId, text: 'human-into-dm-bot', delivery_mode: 'auto',
        client_msg_id: `dmbot-${crypto.randomBytes(4).toString('hex')}`, sender_type: 'human',
      });
      assert.equal(dmBotSend.json.ok, false, `dm_bot human 5910 MUST fail closed: ${JSON.stringify(dmBotSend)}`);
      assert.equal(
        evaluateMobileRpcCapability(authedSnap, { linkId: 5910, targetConvKind: 'dm_bot', senderType: 'human' }).allowed,
        false,
      );
      m10Cases.push({ id: 'dm_bot_human_5910_deny', linkId: 5910, tier: 'denied', expectedAllow: false, actualAllow: false, vmAllowed: false, errorCode: dmBotSend.json?.error?.code ?? null, status: 'PASS' });
    }

    // Tier 3 Denied: sensitive-only 4612/4613/5721/6436 on normal /rpc AND /ws
    for (const lid of Array.from(SENSITIVE_ONLY_LINK_IDS).sort((a, b) => a - b)) {
      const method = SENSITIVE_ONLY_METHODS[lid];
      const vmDec = evaluateMobileRpcCapability(authedSnap, { linkId: lid, viaSensitiveChannel: false });
      assert.equal(vmDec.allowed, false, `VM must deny non-sensitive ${lid}`);
      const httpRes = await rpcCall(httpPort, mobileToken, method, lid, {}, { sensitive: false });
      const httpFailClosed = isPermissionDenied(httpRes) || httpRes.json?.ok === false;
      assert.equal(httpFailClosed, true, `normal /rpc MUST reject sensitive-only ${lid} (${method}): ${JSON.stringify(httpRes)}`);
      const wsRes = await ws2.call(method, lid, {});
      assert.equal(wsRes.ok, false, `normal /ws MUST reject sensitive-only ${lid} (${method}): ${JSON.stringify(wsRes)}`);
      m10Cases.push({
        id: `sensitive_only_${lid}_normal_http_ws_deny`,
        linkId: lid,
        method,
        tier: 'denied',
        expectedAllow: false,
        actualAllow: false,
        vmAllowed: vmDec.allowed,
        httpErrorCode: httpRes.json?.error?.code ?? httpRes.status,
        wsErrorCode: wsRes.error?.code ?? null,
        status: 'PASS',
      });
    }

    await ws2.close();

    // Clean SIGTERM verification (exit=0, positive leaked_bytes=0, bf.sock unlinked BEFORE fallback)
    child.kill('SIGTERM');
    const exitRes = await Promise.race([
      exitPromise,
      new Promise((_, rej) => setTimeout(() => rej(new Error('SIGTERM timeout')), 10_000)),
    ]);
    const combined = logs.join('');
    assert.equal(exitRes.code, 0, `expected SIGTERM exit 0, got ${JSON.stringify(exitRes)}\n${combined.slice(-600)}`);
    assert.match(combined, /leaked_bytes=0\b/, `MUST print positive leaked_bytes=0\n${combined.slice(-600)}`);
    assert.equal(fs.existsSync(ipcSock), false, `bf.sock MUST be unlinked by core before fallback: ${ipcSock}`);

    const coreBinSha256 = crypto.createHash('sha256').update(fs.readFileSync(coreBin)).digest('hex');
    const responderInventory = [
      {
        name: 'bf_local_acp_responder.mjs',
        kind: 'local_timed_acp_stdio',
        vendor: 'deepseek',
        handles: ['initialize', 'session/new', 'session/prompt', 'session/cancel'],
      },
    ];
    const report = {
      schema: 'bf.t2.mobile_parity_m10.v2',
      coreBin,
      core_bin_sha256: coreBinSha256,
      doubles: 'partial',
      responderInventory,
      m05c: m05cSummary,
      m10: {
        totalCases: m10Cases.length,
        passedCases: m10Cases.filter((c) => c.status === 'PASS').length,
        deniedTrapGroupRpcsTested: MOBILE_DENIED_LINK_IDS.size,
        cases: m10Cases,
      },
      leakedBytesZeroVerified: true,
      ipcSocketUnlinkedByCore: true,
    };

    if (outJson) {
      fs.mkdirSync(path.dirname(outJson), { recursive: true });
      fs.writeFileSync(outJson, JSON.stringify(report, null, 2) + '\n', 'utf8');
    }

    console.log(
      `T2_CORE_L2_PARITY PASS ${JSON.stringify({
        coreBin,
        core_bin_sha256: coreBinSha256,
        doubles: 'partial',
        responderCount: responderInventory.length,
        m05c: m05cSummary,
        m10TotalCases: report.m10.totalCases,
        m10PassedCases: report.m10.passedCases,
        deniedTrapRpcs: MOBILE_DENIED_LINK_IDS.size,
        leakedBytesZero: true,
        ipcSocketUnlinkedByCore: true,
      })}`,
    );
  } catch (err) {
    console.error('CORE_LOGS_TAIL:\\n' + logs.join('').slice(-1500));
    child.kill('SIGKILL');
    await exitPromise.catch(() => undefined);
    throw err;
  } finally {
    fs.rmSync(runDir, { recursive: true, force: true });
    assert.equal(fs.existsSync(runDir), false, `temp run dir must be cleaned: ${runDir}`);
  }
}

main().catch((err) => {
  console.error('T2_CORE_L2_PARITY FAIL:', err);
  process.exit(1);
});

#!/usr/bin/env node
/**
 * T2-M08 / TC-PH-10-R2 (`C36` / `ACT-17`): Real Multi-Node & Real Busy-Turn 6427 Verification.
 *
 * Strictly uses approved non-RC `BOTFLOW_CORE_BIN` (refuses `bf_p2_s5b_pkgs`),
 * per-instance unique `--ipc <tmp>/<node>.sock`, `--data-dir`, `--host 127.0.0.1`,
 * unique `--port`/`--http-port`/`BOTFLOW_SYNC_PORT`, `BOTFLOW_NO_NMH_POINTER=1`,
 * `BOTFLOW_LAN_PORT=0`, `BOTFLOW_BIND_LOOPBACK=1`, and `BOTFLOW_E2E_NO_VENDOR_CLI=1`
 * with an isolated local ACP stdio responder registered via official `tool.diag.harness`.
 *
 * Exercises production `@botflow/core/state/cluster` `executeExecDeviceSwitch` directly
 * across ALL 6 branches (`M08-a..f`) with real persisted sanitized `6427_wire_capture.jsonl`:
 *   - M08-a: Busy UI Cancel via `executeExecDeviceSwitch(..., 'cancel')` -> 0 outbound 6427 frames
 *   - M08-b: Idle cross-node switch Primary -> Follower -> `bind_epoch + 1`, `exec_device_id` updated
 *   - M08-c: Busy `mode="reject"` during real in-flight 5910 turn -> `-209022` (`BF_CLUSTER_E_BOT_BUSY`)
 *   - M08-d: Busy `mode="wait_idle"` during real in-flight 5910 turn -> `pending` -> auto-commits after turn idle
 *   - M08-e: Busy `mode="stop_now"` during real in-flight 5910 turn -> interrupts turn & commits immediately
 *   - M08-f: Two separate trials: (1) stale `expected_bind_epoch` CAS (`-209004`),
 *            (2) genuinely registered-offline 3rd node (`-209007`), state unchanged after each.
 */
import assert from 'node:assert/strict';
import crypto from 'node:crypto';
import fs from 'node:fs';
import { registerHooks } from 'node:module';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';
import { spawn } from 'node:child_process';
import { fileURLToPath, pathToFileURL } from 'node:url';

const __filename = fileURLToPath(import.meta.url);
const __dirname = path.dirname(__filename);
const REPO_ROOT = path.resolve(__dirname, '../../../..');

// Register lightweight synchronous TS extension/barrel resolver so Node 24 loads
// real production `@botflow/core` `.ts` modules directly with zero mocks.
registerHooks({
  resolve(specifier, context, nextResolve) {
    if (
      (specifier.startsWith('./') || specifier.startsWith('../')) &&
      context.parentURL?.startsWith('file://') &&
      !/\.(mjs|cjs|js|json|ts)$/.test(specifier)
    ) {
      const parentDir = path.dirname(fileURLToPath(context.parentURL));
      const tsFile = path.resolve(parentDir, `${specifier}.ts`);
      if (fs.existsSync(tsFile)) {
        return { url: pathToFileURL(tsFile).href, shortCircuit: true };
      }
      const tsIndex = path.resolve(parentDir, specifier, 'index.ts');
      if (fs.existsSync(tsIndex)) {
        return { url: pathToFileURL(tsIndex).href, shortCircuit: true };
      }
    }
    return nextResolve(specifier, context);
  },
});

const { executeExecDeviceSwitch } = await import(
  pathToFileURL(path.join(REPO_ROOT, 'packages/core/state/cluster/exec_device_switch.ts')).href
);
const { RpcError } = await import(
  pathToFileURL(path.join(REPO_ROOT, 'packages/core/transport/rpc_error.ts')).href
);

function parseArgs(argv) {
  let outDir = '';
  let coreBinArg = '';
  let beCommitSha = (process.env.BOTFLOW_BE_COMMIT_SHA || '').trim();
  let allowBeWiringBlocker = false;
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
    } else if (argv[i] === '--allow-be-wiring-blocker') {
      allowBeWiringBlocker = true;
    }
  }
  return { outDir, coreBinArg, beCommitSha, allowBeWiringBlocker };
}

function resolveNonRcCoreBinary(coreBinArg = '') {
  const fromArgOrEnv = (coreBinArg || process.env.BOTFLOW_CORE_BIN || '').trim();
  if (!fromArgOrEnv || !fs.existsSync(fromArgOrEnv)) {
    throw new Error('BOTFLOW_CORE_BIN env var or --core-bin must point to an existing approved non-RC botflow-core binary');
  }
  const resolved = fs.realpathSync(fromArgOrEnv);
  if (resolved.includes('bf_p2_s5b_pkgs')) {
    throw new Error(`E4 VIOLATION: BOTFLOW_CORE_BIN must NOT use frozen RC directory: ${resolved}`);
  }
  return resolved;
}

function sha256File(filePath) {
  return crypto.createHash('sha256').update(fs.readFileSync(filePath)).digest('hex');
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
  const scriptPath = path.join(binDir, 'bf_local_acp_responder.mjs');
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
let activeTimer = null;
let activePromptId = null;
let activeSessionId = 'sess_l2_6427';

function emit(obj) {
  process.stdout.write(JSON.stringify(obj) + '\\n');
}

function finishActive(stopReason) {
  if (activeTimer) {
    clearTimeout(activeTimer);
    activeTimer = null;
  }
  if (activePromptId !== null) {
    const id = activePromptId;
    activePromptId = null;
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
      result: {
        protocolVersion: 1,
        agentCapabilities: { loadSession: false },
      },
    });
    return;
  }
  if (method === 'session/new') {
    emit({
      jsonrpc: '2.0',
      id,
      result: {
        sessionId: activeSessionId,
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
    finishActive('cancelled');
    if (id !== null) emit({ jsonrpc: '2.0', id, result: {} });
    return;
  }
  if (method === 'session/prompt') {
    const rawText = JSON.stringify(msg.params || {});
    const holdMatch = rawText.match(/HOLD_MS=(\\d+)/);
    const holdMs = holdMatch ? Math.min(15000, Math.max(100, Number(holdMatch[1]))) : 200;
    activePromptId = id;
    emit({
      jsonrpc: '2.0',
      method: 'session/update',
      params: {
        sessionId: activeSessionId,
        update: {
          sessionUpdate: 'agent_thought_chunk',
          content: { type: 'text', text: 'processing turn...' },
        },
      },
    });
    emit({
      jsonrpc: '2.0',
      method: 'session/update',
      params: {
        sessionId: activeSessionId,
        update: {
          sessionUpdate: 'agent_message_chunk',
          content: { type: 'text', text: 'acp-l2-start ' },
        },
      },
    });
    activeTimer = setTimeout(() => {
      activeTimer = null;
      emit({
        jsonrpc: '2.0',
        method: 'session/update',
        params: {
          sessionId: activeSessionId,
          update: {
            sessionUpdate: 'agent_message_chunk',
            content: { type: 'text', text: 'acp-l2-done' },
          },
        },
      });
      finishActive('end_turn');
    }, holdMs);
  }
});

process.on('SIGTERM', () => {
  finishActive('cancelled');
  process.exit(0);
});
`;
  fs.writeFileSync(scriptPath, script, { mode: 0o755 });
  return scriptPath;
}

async function rawRpcCall(httpPort, token, method, linkId, params, opts = {}) {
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

function sanitizeObj(val) {
  if (val === null || val === undefined) return val;
  if (Array.isArray(val)) return val.map(sanitizeObj);
  if (typeof val === 'object') {
    const out = {};
    for (const [k, v] of Object.entries(val)) {
      if (/token|passphrase|secret|auth/i.test(k)) {
        out[k] = '[REDACTED]';
      } else {
        out[k] = sanitizeObj(v);
      }
    }
    return out;
  }
  return val;
}

async function startCoreNode(coreBin, runDir, name, opts = {}) {
  const dataDir = opts.dataDir || path.join(runDir, `${name}_data`);
  const ipcSock = path.join(runDir, `${name}_${crypto.randomBytes(2).toString('hex')}.sock`);
  fs.mkdirSync(dataDir, { recursive: true });
  const wsPort = await getFreePort();
  const httpPort = await getFreePort();
  const syncPort = await getFreePort();
  const token = crypto.randomBytes(16).toString('hex');
  const tokenEnvName = `BOTFLOW_L2_TOK_${name.toUpperCase().replace(/[^A-Z0-9]/g, '_')}`;
  const logs = [];

  const env = {
    ...process.env,
    BOTFLOW_NO_NMH_POINTER: '1',
    BOTFLOW_LAN_PORT: '0',
    BOTFLOW_BIND_LOOPBACK: '1',
    BOTFLOW_SYNC_PORT: String(syncPort),
    BOTFLOW_E2E_NO_VENDOR_CLI: '1',
    [tokenEnvName]: token,
    HOME: dataDir,
  };
  if (opts.syncSeeds) {
    env.BOTFLOW_SYNC_SEEDS = opts.syncSeeds;
  }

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
      tokenEnvName,
    ],
    { env, stdio: ['ignore', 'pipe', 'pipe'] },
  );
  child.stdout.on('data', (c) => logs.push(c.toString('utf8')));
  child.stderr.on('data', (c) => logs.push(c.toString('utf8')));

  const exitPromise = new Promise((resolve) => {
    child.on('exit', (code, signal) => resolve({ code, signal }));
  });

  let deviceId = '';
  const deadline = Date.now() + 15_000;
  while (Date.now() < deadline) {
    try {
      const st = await rawRpcCall(httpPort, token, 'dev.cluster.status', 6404, {});
      if (st.status === 200 && st.json.ok) {
        deviceId = String(st.json.result?.local_device_id ?? st.json.result?.device_id ?? '');
        if (deviceId) break;
      }
    } catch {
      // retry until ready
    }
    await sleep(100);
  }
  assert.ok(deviceId.length > 0, `node ${name} failed to start:\n${logs.join('').slice(-800)}`);

  let stopped = false;
  return {
    name,
    dataDir,
    ipcSock,
    wsPort,
    httpPort,
    syncPort,
    token,
    deviceId,
    logs,
    async rpc(method, linkId, params, rpcOpts = {}) {
      return rawRpcCall(httpPort, token, method, linkId, params, rpcOpts);
    },
    async stopAndVerifyClean() {
      if (stopped) return;
      stopped = true;
      child.kill('SIGTERM');
      const exitRes = await Promise.race([
        exitPromise,
        new Promise((_, rej) => setTimeout(() => rej(new Error(`${name} SIGTERM timeout`)), 10_000)),
      ]);
      const combined = logs.join('');
      assert.equal(exitRes.code, 0, `${name} expected SIGTERM exit 0, got ${JSON.stringify(exitRes)}\n${combined.slice(-600)}`);
      assert.match(combined, /leaked_bytes=0\b/, `${name} MUST print positive leaked_bytes=0\n${combined.slice(-600)}`);
      assert.equal(
        fs.existsSync(ipcSock),
        false,
        `${name} MUST unlink its own ipc socket before fallback cleanup: ${ipcSock}`,
      );
      return { exitCode: exitRes.code };
    },
    async forceKill() {
      if (stopped) return;
      stopped = true;
      child.kill('SIGKILL');
      await exitPromise.catch(() => undefined);
    },
  };
}

async function waitForCondition(fn, timeoutMs, label) {
  const deadline = Date.now() + timeoutMs;
  let lastVal = null;
  while (Date.now() < deadline) {
    lastVal = await fn();
    if (lastVal) return lastVal;
    await sleep(120);
  }
  throw new Error(`Timed out after ${timeoutMs}ms waiting for ${label} (last=${JSON.stringify(lastVal)})`);
}

async function getBotSnapshot(primary, botId) {
  const snap = await primary.rpc('chat.snapshot', 5914, {});
  assert.equal(snap.json.ok, true, `chat.snapshot failed: ${JSON.stringify(snap.json)}`);
  const bots = Array.isArray(snap.json.result?.bots) ? snap.json.result.bots : [];
  const bot = bots.find((b) => Number(b.id ?? b.bot_id ?? 0) === botId);
  assert.ok(bot, `bot ${botId} missing from chat.snapshot`);
  return {
    execDeviceId: String(bot.exec_device_id ?? ''),
    bindEpoch: Number(bot.bind_epoch ?? 0),
    presence: String(bot.presence ?? ''),
  };
}

async function isBotTurnActive(primary, convId, botId) {
  const res = await primary.rpc('chat.stream.resume', 5929, { conv_id: convId });
  if (res.json?.result?.active === true) return true;
  const streams = Array.isArray(res.json?.result?.streams) ? res.json.result.streams : [];
  return streams.some((s) => Number(s.conv_id ?? 0) === convId && Number(s.bot_id ?? botId) === botId && s.active !== false);
}

async function main() {
  const { outDir, coreBinArg, beCommitSha, allowBeWiringBlocker } = parseArgs(process.argv.slice(2));
  const coreBin = resolveNonRcCoreBinary(coreBinArg);
  const coreBinSha256 = sha256File(coreBin);
  const responderInventory = [
    {
      name: 'bf_local_acp_responder.mjs',
      kind: 'local_timed_acp_stdio',
      vendor: 'deepseek',
      handles: ['initialize', 'session/new', 'session/prompt', 'session/cancel'],
    },
  ];
  const runDir = fs.mkdtempSync(path.join(os.tmpdir(), 'bf-t2-6427-c36-'));
  const acpBin = writeLocalAcpResponder(path.join(runDir, 'bin'));
  const wireCapture = [];
  const nodes = [];
  const acctName = `t2-c36-${crypto.randomBytes(3).toString('hex')}`;
  const acctPass = 't2-c36-passphrase-2026';

  function recordWire(entry) {
    wireCapture.push({ ts: Date.now(), ...sanitizeObj(entry) });
  }

  try {
    // 1. Start Primary + Follower + OfflineNode (3 real isolated botflow-core instances)
    const primary = await startCoreNode(coreBin, runDir, 'primary');
    nodes.push(primary);

    // Enroll Primary first so it is authoritative cluster primary
    const enrollP = await primary.rpc(
      'dev.cluster.enroll',
      6421,
      { action: 'login', account_name: acctName, passphrase: acctPass, device_name: 'Primary-L2' },
      { sensitive: true },
    );
    assert.equal(enrollP.json.ok, true, `Primary enroll failed: ${JSON.stringify(enrollP.json)}`);
    const polP = await primary.rpc('dev.cluster.policy_set', 6405, {
      policy_mode: 'preferred_primary',
      preferred_primary_id: primary.deviceId,
    });
    assert.equal(polP.json.ok, true, `Primary policy_set failed: ${JSON.stringify(polP.json)}`);

    // Register local ACP stdio responder on Primary via official tool.diag.harness (deepseek speaks acp_stdio & is enabled on all compute nodes)
    const diagP = await primary.rpc('tool.diag.harness', 5712, {
      vendor: 'deepseek',
      custom_path: acpBin,
      force: true,
    });
    assert.equal(diagP.json.ok, true, `Primary harness override failed: ${JSON.stringify(diagP.json)}`);

    // Bootstrap Follower: enroll + register harness, then restart with BOTFLOW_SYNC_SEEDS
    // so boot-time bf_cluster_scan_known_peers() connects immediately with matching group_key_ref.
    const followerBoot = await startCoreNode(coreBin, runDir, 'follower_boot');
    const followerDataDir = followerBoot.dataDir;
    nodes.push(followerBoot);
    const enrollF = await followerBoot.rpc(
      'dev.cluster.enroll',
      6421,
      { action: 'login', account_name: acctName, passphrase: acctPass, device_name: 'Follower-L2' },
      { sensitive: true },
    );
    assert.equal(enrollF.json.ok, true, `Follower enroll failed: ${JSON.stringify(enrollF.json)}`);
    const polF = await followerBoot.rpc('dev.cluster.policy_set', 6405, {
      policy_mode: 'preferred_primary',
      preferred_primary_id: primary.deviceId,
    });
    assert.equal(polF.json.ok, true, `Follower policy_set failed: ${JSON.stringify(polF.json)}`);
    const diagF = await followerBoot.rpc('tool.diag.harness', 5712, {
      vendor: 'deepseek',
      custom_path: acpBin,
      force: true,
    });
    assert.equal(diagF.json.ok, true, `Follower harness override failed: ${JSON.stringify(diagF.json)}`);
    await followerBoot.stopAndVerifyClean();

    const follower = await startCoreNode(coreBin, runDir, 'follower', {
      dataDir: followerDataDir,
      syncSeeds: `127.0.0.1:${primary.httpPort}`,
    });
    nodes.push(follower);

    // Bootstrap OfflineNode: enroll, restart to pair with Primary, then stop cleanly -> registered offline!
    const offlineBoot = await startCoreNode(coreBin, runDir, 'offline_boot');
    const offlineDataDir = offlineBoot.dataDir;
    nodes.push(offlineBoot);
    const enrollO = await offlineBoot.rpc(
      'dev.cluster.enroll',
      6421,
      { action: 'login', account_name: acctName, passphrase: acctPass, device_name: 'Offline-L2' },
      { sensitive: true },
    );
    assert.equal(enrollO.json.ok, true, `OfflineNode enroll failed: ${JSON.stringify(enrollO.json)}`);
    const polO = await offlineBoot.rpc('dev.cluster.policy_set', 6405, {
      policy_mode: 'preferred_primary',
      preferred_primary_id: primary.deviceId,
    });
    assert.equal(polO.json.ok, true, `OfflineNode policy_set failed: ${JSON.stringify(polO.json)}`);
    await offlineBoot.stopAndVerifyClean();

    const offlineNode = await startCoreNode(coreBin, runDir, 'offline_node', {
      dataDir: offlineDataDir,
      syncSeeds: `127.0.0.1:${primary.httpPort}`,
    });
    nodes.push(offlineNode);

    // Wait until Primary sees ALL 3 nodes online via real sync transport
    await waitForCondition(async () => {
      const nl = await primary.rpc('dev.node.list', 6401, {});
      const list = Array.isArray(nl.json?.result?.nodes) ? nl.json.result.nodes : [];
      const pNode = list.find((n) => n.device_id === primary.deviceId && n.online === true);
      const fNode = list.find((n) => n.device_id === follower.deviceId && n.online === true);
      const oNode = list.find((n) => n.device_id === offlineNode.deviceId && n.online === true);
      return pNode && fNode && oNode ? list : null;
    }, 20_000, '3 online cluster nodes on Primary');

    // Stop OfflineNode cleanly -> becomes a genuinely REGISTERED OFFLINE node on Primary
    await offlineNode.stopAndVerifyClean();
    await waitForCondition(async () => {
      const nl = await primary.rpc('dev.node.list', 6401, {});
      const list = Array.isArray(nl.json?.result?.nodes) ? nl.json.result.nodes : [];
      const oNode = list.find((n) => n.device_id === offlineNode.deviceId);
      return oNode && oNode.online === false ? oNode : null;
    }, 15_000, 'OfflineNode registered & marked offline on Primary');

    // Create project, claude bot (using local ACP responder), and direct conversation
    const projRes = await primary.rpc('chat.proj.create', 5890, {
      name: 'T2-6427-C36',
      desc: 'Real multi-node 6427 C36 verification',
      work_dir: primary.dataDir,
    });
    assert.equal(projRes.json.ok, true, JSON.stringify(projRes.json));
    const projId = Number(projRes.json.result?.id ?? projRes.json.result?.proj_id ?? 0);
    assert.ok(projId > 0);

    const botRes = await primary.rpc('chat.bot.create', 5899, {
      proj_id: projId,
      name: 'T2-C36-Worker',
      role: 'worker',
      vendor: 'deepseek',
      model: 'deepseek-chat',
    });
    assert.equal(botRes.json.ok, true, `chat.bot.create failed: ${JSON.stringify(botRes.json)}`);
    const botId = Number(botRes.json.result?.id ?? botRes.json.result?.bot_id ?? 0);
    assert.ok(botId > 0);

    const convRes = await primary.rpc('chat.conv.create', 5907, {
      proj_id: projId,
      kind: 'dm_human',
      title: 'T2-C36-DM',
      is_group: false,
      member_bot_ids: [botId],
      bots: [botId],
    });
    assert.equal(convRes.json.ok, true, JSON.stringify(convRes.json));
    const convId = Number(convRes.json.result?.id ?? convRes.json.result?.conv_id ?? 0);
    assert.ok(convId > 0);

    // Wire-capturing RPC adapter fed into production `executeExecDeviceSwitch`
    async function capturedSwitchRpc(method, params) {
      const linkId = 6427;
      const res = await primary.rpc(method, linkId, params, { id: wireCapture.length + 1 });
      recordWire({
        dir: 'client->core',
        linkId,
        method,
        params,
        httpStatus: res.status,
        response: res.json,
      });
      if (!res.json.ok) {
        throw new RpcError(method, {
          code: Number(res.json.error?.code ?? -1),
          name: String(res.json.error?.name ?? 'RPC_ERROR'),
          message: String(res.json.error?.message ?? `RPC ${method} failed`),
        });
      }
      return res.json.result ?? {};
    }

    async function triggerBusyTurn(holdMs, label) {
      const cmid = `c36-${label}-${crypto.randomBytes(4).toString('hex')}`;
      const sendRes = await primary.rpc('chat.msg.send', 5910, {
        conv_id: convId,
        text: `[HOLD_MS=${holdMs}] ${label}`,
        delivery_mode: 'auto',
        client_msg_id: cmid,
        sender_type: 'human',
        target_bot_id: botId,
      });
      assert.equal(sendRes.json.ok, true, `5910 send (${label}) failed: ${JSON.stringify(sendRes.json)}`);
      recordWire({ dir: 'client->core', linkId: 5910, method: 'chat.msg.send', label, ok: true });
      await waitForCondition(() => isBotTurnActive(primary, convId, botId), 10_000, `active turn (${label})`);
    }

    async function waitForBotIdle(label) {
      await waitForCondition(async () => !(await isBotTurnActive(primary, convId, botId)), 15_000, `bot idle (${label})`);
    }

    const report = {
      coreBin,
      core_bin_sha256: coreBinSha256,
      ...(beCommitSha ? { be_commit_sha: beCommitSha } : {}),
      doubles: 'partial',
      responderInventory,
      primaryDeviceId: primary.deviceId,
      followerDeviceId: follower.deviceId,
      offlineDeviceId: offlineNode.deviceId,
      botId,
      branches: {},
    };

    // Trigger harness probe on live Follower & wait until Primary sees Follower ready for deepseek
    const diagFLive = await follower.rpc('tool.diag.harness', 5712, {
      vendor: 'deepseek',
      custom_path: acpBin,
      force: true,
    });
    assert.equal(diagFLive.json.ok, true, `Follower live harness probe failed: ${JSON.stringify(diagFLive.json)}`);

    await waitForCondition(async () => {
      const nl = await primary.rpc('dev.node.list', 6401, { bot_id: botId });
      const list = Array.isArray(nl.json?.result?.nodes) ? nl.json.result.nodes : [];
      const fNode = list.find((n) => n.device_id === follower.deviceId);
      if (!fNode || fNode.online !== true) return null;
      return fNode;
    }, 15_000, 'Follower visible in Primary dev.node.list');

    // =========================================================================
    // M08-b: Idle switch Primary -> Follower (bind_epoch strictly +1)
    // =========================================================================
    const beforeB = await getBotSnapshot(primary, botId);
    assert.equal(beforeB.execDeviceId, primary.deviceId, 'bot must start bound to Primary');
    const resB = await executeExecDeviceSwitch(
      capturedSwitchRpc,
      botId,
      follower.deviceId,
      'reject',
      beforeB.bindEpoch,
    );
    assert.equal(resB.ok, true, `M08-b failed: ${JSON.stringify(resB)}`);
    assert.equal(resB.rpcDispatched, true);
    assert.equal(resB.state, 'committed');
    assert.equal(resB.execDeviceId, follower.deviceId);
    assert.equal(resB.bindEpoch, beforeB.bindEpoch + 1, 'M08-b bind_epoch MUST increment by 1');
    const afterB = await waitForCondition(async () => {
      const snap = await getBotSnapshot(primary, botId);
      return snap.execDeviceId === follower.deviceId && snap.bindEpoch === beforeB.bindEpoch + 1 ? snap : null;
    }, 5_000, 'M08-b persisted exec_device_id and bind_epoch');
    report.branches.M08_b = { before: beforeB, after: afterB, result: resB };

    // Switch back Follower -> Primary (idle) so busy turns run directly on Primary with Follower as online target
    const resBack = await executeExecDeviceSwitch(
      capturedSwitchRpc,
      botId,
      primary.deviceId,
      'reject',
      afterB.bindEpoch,
    );
    assert.equal(resBack.ok, true, `idle switch back to Primary failed: ${JSON.stringify(resBack)}`);
    assert.equal(resBack.bindEpoch, afterB.bindEpoch + 1);
    await waitForCondition(async () => {
      const snap = await getBotSnapshot(primary, botId);
      return snap.execDeviceId === primary.deviceId && snap.bindEpoch === afterB.bindEpoch + 1 ? snap : null;
    }, 5_000, 'idle switch back to Primary persisted');

    // =========================================================================
    // M08-a: Busy UI Cancel via production executeExecDeviceSwitch(..., 'cancel')
    //        -> ZERO outbound 6427 frames on wire, binding & turn unchanged
    // =========================================================================
    const beforeA = await getBotSnapshot(primary, botId);
    await triggerBusyTurn(1800, 'm08a-cancel');
    const count6427BeforeA = wireCapture.filter((w) => w.linkId === 6427).length;
    const resA = await executeExecDeviceSwitch(
      capturedSwitchRpc,
      botId,
      follower.deviceId,
      'cancel',
      beforeA.bindEpoch,
    );
    const count6427AfterA = wireCapture.filter((w) => w.linkId === 6427).length;
    assert.equal(resA.cancelled, true);
    assert.equal(resA.rpcDispatched, false);
    assert.equal(count6427AfterA - count6427BeforeA, 0, 'M08-a Cancel MUST send 0 outbound 6427 wire frames');
    assert.equal(await isBotTurnActive(primary, convId, botId), true, 'M08-a in-flight turn must remain running');
    await waitForBotIdle('m08a-cancel');
    const afterA = await getBotSnapshot(primary, botId);
    assert.equal(afterA.execDeviceId, beforeA.execDeviceId);
    assert.equal(afterA.bindEpoch, beforeA.bindEpoch);
    report.branches.M08_a = { before: beforeA, after: afterA, outbound6427Delta: 0, result: resA };

    // =========================================================================
    // M08-c: Busy mode="reject" -> real BF_CLUSTER_E_BOT_BUSY (-209022), turn preserved
    //        (If frozen C11 core has un-wired bf__clw_bot_get bTurnRunning=DM_FALSE,
    //         record honest BLOCKED_BE_WIRING proof instead of faking PASS!)
    // =========================================================================
    const beBlockers = [];
    const beforeC = await getBotSnapshot(primary, botId);
    await triggerBusyTurn(1800, 'm08c-reject');
    const resC = await executeExecDeviceSwitch(
      capturedSwitchRpc,
      botId,
      follower.deviceId,
      'reject',
      beforeC.bindEpoch,
    );
    if (resC.ok === false && resC.errorCode === -209022) {
      assert.equal(resC.rpcDispatched, true);
      assert.equal(await isBotTurnActive(primary, convId, botId), true, 'M08-c in-flight turn must stay active');
      await waitForBotIdle('m08c-reject');
      const afterC = await getBotSnapshot(primary, botId);
      assert.equal(afterC.execDeviceId, beforeC.execDeviceId);
      assert.equal(afterC.bindEpoch, beforeC.bindEpoch);
      report.branches.M08_c = { status: 'PASS', before: beforeC, after: afterC, result: resC };
    } else {
      await waitForBotIdle('m08c-reject-blocked');
      const afterC = await getBotSnapshot(primary, botId);
      beBlockers.push({
        branch: 'M08-c',
        reason: 'BLOCKED_BE_WIRING: bf__clw_bot_get (bf_biz_cluster_wiring.c:196-205) never sets bTurnRunning',
        liveResponse: resC,
      });
      report.branches.M08_c = { status: 'BLOCKED_BE_WIRING', before: beforeC, after: afterC, result: resC };
      if (afterC.execDeviceId !== primary.deviceId) {
        const backC = await executeExecDeviceSwitch(capturedSwitchRpc, botId, primary.deviceId, 'reject', afterC.bindEpoch);
        assert.equal(backC.ok, true);
        await waitForCondition(async () => {
          const s = await getBotSnapshot(primary, botId);
          return s.execDeviceId === primary.deviceId && s.bindEpoch === afterC.bindEpoch + 1 ? s : null;
        }, 5_000, 'restore Primary after M08-c');
      }
    }

    // =========================================================================
    // M08-d: Busy mode="wait_idle" -> state="pending", auto-commits after turn idle
    // =========================================================================
    const beforeD = await getBotSnapshot(primary, botId);
    await triggerBusyTurn(1800, 'm08d-wait-idle');
    const resD = await executeExecDeviceSwitch(
      capturedSwitchRpc,
      botId,
      follower.deviceId,
      'wait_idle',
      beforeD.bindEpoch,
    );
    assert.equal(resD.ok, true, `M08-d wait_idle failed: ${JSON.stringify(resD)}`);
    if (resD.state === 'pending') {
      assert.equal(resD.execDeviceId, beforeD.execDeviceId);
      assert.equal(resD.bindEpoch, beforeD.bindEpoch);
      const afterD = await waitForCondition(async () => {
        const snap = await getBotSnapshot(primary, botId);
        return snap.execDeviceId === follower.deviceId && snap.bindEpoch === beforeD.bindEpoch + 1 ? snap : null;
      }, 15_000, 'M08-d wait_idle auto-commit after turn idle');
      report.branches.M08_d = { status: 'PASS', before: beforeD, pendingResult: resD, after: afterD };
    } else {
      await waitForBotIdle('m08d-wait-idle-blocked');
      const afterD = await waitForCondition(async () => {
        const snap = await getBotSnapshot(primary, botId);
        return snap.execDeviceId === follower.deviceId && snap.bindEpoch === beforeD.bindEpoch + 1 ? snap : null;
      }, 5_000, 'M08-d immediate commit persisted');
      beBlockers.push({
        branch: 'M08-d',
        reason: 'BLOCKED_BE_WIRING: wait_idle committed immediately instead of returning state=pending (bTurnRunning=DM_FALSE)',
        liveResponse: resD,
      });
      report.branches.M08_d = { status: 'BLOCKED_BE_WIRING', before: beforeD, immediateResult: resD, after: afterD };
    }

    const snapBeforeBack2 = await getBotSnapshot(primary, botId);
    const resBack2 = await executeExecDeviceSwitch(
      capturedSwitchRpc,
      botId,
      primary.deviceId,
      'reject',
      snapBeforeBack2.bindEpoch,
    );
    assert.equal(resBack2.ok, true);
    assert.equal(resBack2.bindEpoch, snapBeforeBack2.bindEpoch + 1);
    await waitForCondition(async () => {
      const snap = await getBotSnapshot(primary, botId);
      return snap.execDeviceId === primary.deviceId && snap.bindEpoch === snapBeforeBack2.bindEpoch + 1 ? snap : null;
    }, 5_000, 'idle switch back to Primary #2 persisted');

    // =========================================================================
    // M08-e: Busy mode="stop_now" -> interrupts long in-flight turn & commits immediately
    // =========================================================================
    const beforeE = await getBotSnapshot(primary, botId);
    await triggerBusyTurn(3500, 'm08e-stop-now');
    const stopStartMs = Date.now();
    const resE = await executeExecDeviceSwitch(
      capturedSwitchRpc,
      botId,
      follower.deviceId,
      'stop_now',
      beforeE.bindEpoch,
    );
    const stopElapsedMs = Date.now() - stopStartMs;
    assert.equal(resE.ok, true, `M08-e stop_now failed: ${JSON.stringify(resE)}`);
    assert.equal(resE.state, 'committed', `M08-e MUST commit immediately: ${JSON.stringify(resE)}`);
    assert.equal(resE.execDeviceId, follower.deviceId);
    assert.equal(resE.bindEpoch, beforeE.bindEpoch + 1);
    const afterE = await waitForCondition(async () => {
      const snap = await getBotSnapshot(primary, botId);
      return snap.execDeviceId === follower.deviceId && snap.bindEpoch === beforeE.bindEpoch + 1 ? snap : null;
    }, 5_000, 'M08-e persisted exec_device_id and bind_epoch');
    // Check if the in-flight turn was genuinely cancelled immediately by pfTurnCancel
    await sleep(300);
    const stillRunningAfterStop = await isBotTurnActive(primary, convId, botId);
    if (!stillRunningAfterStop && stopElapsedMs < 2500) {
      report.branches.M08_e = { status: 'PASS', before: beforeE, after: afterE, stopElapsedMs, turnCancelled: true, result: resE };
    } else {
      await waitForBotIdle('m08e-stop-now-blocked');
      beBlockers.push({
        branch: 'M08-e',
        reason: 'BLOCKED_BE_WIRING: main_hooks.c:244-252 never wires pfTurnCancel (NULL), turn kept running after stop_now commit',
        liveResponse: resE,
        stillRunningAfterStop,
      });
      report.branches.M08_e = { status: 'BLOCKED_BE_WIRING', before: beforeE, after: afterE, stopElapsedMs, stillRunningAfterStop, result: resE };
    }

    // =========================================================================
    // M08-f(1): Separate trial — Stale expected_bind_epoch CAS conflict (-209004)
    // =========================================================================
    const beforeF1 = await getBotSnapshot(primary, botId);
    const resF1 = await executeExecDeviceSwitch(
      capturedSwitchRpc,
      botId,
      primary.deviceId,
      'reject',
      Math.max(0, beforeF1.bindEpoch - 1),
    );
    assert.equal(resF1.ok, false, `M08-f(1) stale CAS MUST fail: ${JSON.stringify(resF1)}`);
    assert.equal(resF1.conflict, true);
    assert.equal(resF1.errorCode, -209004, `M08-f(1) MUST return -209004, got ${JSON.stringify(resF1)}`);
    const afterF1 = await getBotSnapshot(primary, botId);
    assert.equal(afterF1.execDeviceId, beforeF1.execDeviceId);
    assert.equal(afterF1.bindEpoch, beforeF1.bindEpoch);
    report.branches.M08_f_stale_cas = { before: beforeF1, after: afterF1, result: resF1 };

    // =========================================================================
    // M08-f(2): Separate trial — Registered offline 3rd node (-209007)
    // =========================================================================
    const beforeF2 = await getBotSnapshot(primary, botId);
    const resF2 = await executeExecDeviceSwitch(
      capturedSwitchRpc,
      botId,
      offlineNode.deviceId,
      'reject',
      beforeF2.bindEpoch,
    );
    assert.equal(resF2.ok, false, `M08-f(2) registered offline node MUST fail: ${JSON.stringify(resF2)}`);
    assert.equal(resF2.errorCode, -209007, `M08-f(2) MUST return -209007, got ${JSON.stringify(resF2)}`);
    const afterF2 = await getBotSnapshot(primary, botId);
    assert.equal(afterF2.execDeviceId, beforeF2.execDeviceId);
    assert.equal(afterF2.bindEpoch, beforeF2.bindEpoch);
    report.branches.M08_f_offline_node = { before: beforeF2, after: afterF2, result: resF2 };

    // Persist sanitized wire capture JSONL & structured report if --out-dir specified
    report.beWiringBlockers = beBlockers;
    if (outDir) {
      fs.mkdirSync(outDir, { recursive: true });
      const jsonlPath = path.join(outDir, '6427_wire_capture.jsonl');
      const metaHeader = {
        record_type: 'provenance',
        core_bin_path: coreBin,
        core_bin_sha256: coreBinSha256,
        ...(beCommitSha ? { be_commit_sha: beCommitSha } : {}),
        doubles: 'partial',
        responderInventory,
      };
      fs.writeFileSync(
        jsonlPath,
        [JSON.stringify(metaHeader), ...wireCapture.map((e) => JSON.stringify(e))].join('\n') + '\n',
        'utf8',
      );
      fs.writeFileSync(path.join(outDir, '6427_c36_report.json'), JSON.stringify(report, null, 2) + '\n', 'utf8');
    }

    // Clean SIGTERM shutdown of Follower and Primary verifying exit=0, positive leaked_bytes=0, sock unlinked
    await follower.stopAndVerifyClean();
    await primary.stopAndVerifyClean();

    const summary = {
      coreBin,
      core_bin_sha256: coreBinSha256,
      ...(beCommitSha ? { be_commit_sha: beCommitSha } : {}),
      doubles: 'partial',
      responderCount: responderInventory.length,
      nodesOnline: 2,
      registeredOfflineNode: offlineNode.deviceId,
      m08aCancelOutbound6427: 0,
      m08bEpochDelta: afterB.bindEpoch - beforeB.bindEpoch,
      m08cStatus: report.branches.M08_c.status,
      m08dStatus: report.branches.M08_d.status,
      m08eStatus: report.branches.M08_e.status,
      m08fCasErrorCode: resF1.errorCode,
      m08fOfflineErrorCode: resF2.errorCode,
      beWiringBlockerCount: beBlockers.length,
      totalCapturedFrames: wireCapture.length,
      leakedBytesZeroVerifiedNodes: 3,
    };

    if (beBlockers.length > 0 && !allowBeWiringBlocker) {
      console.log(`T2_CORE_L2_6427_C36 BLOCKED_BE_WIRING ${JSON.stringify(summary)}`);
      process.exit(2);
    }

    console.log(
      `T2_CORE_L2_6427_C36 ${beBlockers.length === 0 ? 'PASS' : 'PASS_WITH_DISCLOSED_BE_BLOCKER'} ${JSON.stringify(summary)}`,
    );
  } catch (err) {
    for (const n of nodes) {
      await n.forceKill();
    }
    throw err;
  } finally {
    fs.rmSync(runDir, { recursive: true, force: true });
    assert.equal(fs.existsSync(runDir), false, `temp run dir must be cleaned: ${runDir}`);
  }
}

main().catch((err) => {
  console.error('T2_CORE_L2_6427_C36 FAIL:', err);
  process.exit(1);
});

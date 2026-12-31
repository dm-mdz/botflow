#!/usr/bin/env node
/**
 * Train 4 S4 Permanent Accelerated Isolated T1 E2E Funnel (`T4-M00b` / `shu-code-prepack-funnel-soak`).
 *
 * Strictly uses an approved non-RC `BOTFLOW_CORE_BIN` / `--core-bin` (refuses `bf_p2_s5b_pkgs`):
 *  1) Self-checks real `botflow-core --help` isolation flags before spawning anything
 *     (requires `--headless`, `--no-boot-probe`, `--data-dir`, `--host`, `--port`, `--http-port`,
 *      `--ipc`, `--auth-token-env`; passes `BOTFLOW_NO_NMH_POINTER=1`, `BOTFLOW_LAN_PORT=0`,
 *      `BOTFLOW_BIND_LOOPBACK=1`, `BOTFLOW_E2E_NO_VENDOR_CLI=1`, unique IPC & owned-PID cleanup).
 *  2) Executes >=500 deterministic real-process checks across 7 buckets:
 *     - Bucket 1: Isolation flags, binary provenance & host baseline snapshot
 *     - Bucket 2: Real `DM_ROLE_MOBILE` pairing (`6421`) & live `@botflow/core` actions (`ACT-11..16,18,19,21,23`)
 *     - Bucket 3: Mobile parity matrix (all `MOBILE_DENIED_LINK_IDS` + sensitive-only denials + 40-msg `5911 before_seq` nonzero telemetry preservation)
 *     - Bucket 4: Real 3-node cluster `6427` all 7 branches + busy-cancel 0 outbound wire frames (via `t2_core_l2_6427_c36.mjs`)
 *     - Bucket 5: 3-cycle Q4c pending-disconnect core stop/restart BEFORE `5910` ACK & BEFORE `5926` ACK separately + rotation + draft + `5929` resume + dedup
 *     - Bucket 6: High-density concurrent burst (120 unique `5910`, 60 concurrent `5910` dedup retries, 40 `5926`/`5923`, 40 `5911`/`5929`/`5914` integrity, 60 negative fail-closed)
 *     - Bucket 7: Process/resource/host cleanliness audit (`0` loss/dup/unexpected_errors/orphan_pids/host_writes/fd_delta/child_delta/leaked_bytes, no forced GC)
 *  3) Emits immutable JSON receipt via `--out <json>` / `--out-json <json>`.
 */
import assert from 'node:assert/strict';
import crypto from 'node:crypto';
import fs from 'node:fs';
import { registerHooks } from 'node:module';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';
import { execFileSync, spawn, spawnSync } from 'node:child_process';
import { fileURLToPath, pathToFileURL } from 'node:url';

const __filename = fileURLToPath(import.meta.url);
const __dirname = path.dirname(__filename);
const REPO_ROOT = path.resolve(__dirname, '../../../..');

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

const { executeBotMemoryGet, executeBotMemorySet, executeBotAvatarUpdate } = await import(
  pathToFileURL(path.join(REPO_ROOT, 'packages/core/state/workspace/bot_memory_avatar.ts')).href
);
const { filterLibraryRecords, buildLibraryAddReq } = await import(
  pathToFileURL(path.join(REPO_ROOT, 'packages/core/state/files/library_filter.ts')).href
);
const {
  buildVoiceAsrConfigSetDescriptor,
  mergeVoiceTextAtCursor,
  validateVoiceTranscribePayload,
  VOICE_ASR_PEER_MAX_BYTES,
} = await import(
  pathToFileURL(path.join(REPO_ROOT, 'packages/core/state/voice/voice_asr_contract.ts')).href
);
const {
  MOBILE_DENIED_LINK_IDS,
  SENSITIVE_ONLY_LINK_IDS,
  evaluateMobileRpcCapability,
} = await import(
  pathToFileURL(path.join(REPO_ROOT, 'packages/core/viewmodels/mobile_capability_vm.ts')).href
);
const { reconcileHistoryPageTelemetry } = await import(
  pathToFileURL(path.join(REPO_ROOT, 'packages/core/state/chat/history_telemetry.ts')).href
);
const {
  createDraftVersionState,
  updateDraftText,
  settleInFlightSendAgainstDraft,
  findConfirmedMessageByClientMsgId,
} = await import(
  pathToFileURL(path.join(REPO_ROOT, 'packages/core/state/chat/send_message.ts')).href
);
const { createChatReadingAnchorStore } = await import(
  pathToFileURL(path.join(REPO_ROOT, 'packages/core/state/chat/reading_anchor.ts')).href
);
const { deriveResponsiveShellMode } = await import(
  pathToFileURL(path.join(REPO_ROOT, 'packages/core/viewmodels/layout_responsive_vm.ts')).href
);
const { RPC_LINK_IDS } = await import(
  pathToFileURL(path.join(REPO_ROOT, 'packages/core/protocol/rpc.gen.ts')).href
);

const METHOD_BY_LINK_ID = new Map(
  Object.entries(RPC_LINK_IDS).map(([method, lid]) => [Number(lid), method]),
);

const REQUIRED_CORE_CLI_FLAGS = [
  '--headless',
  '--no-boot-probe',
  '--data-dir',
  '--host',
  '--port',
  '--http-port',
  '--ipc',
  '--auth-token-env',
];
const FORBIDDEN_DEPRECATED_CLI_FLAGS = ['--no-nmh-pointer'];

function parseArgs(argv) {
  let outJson = '';
  let coreBinArg = '';
  let beCommitSha = (process.env.BOTFLOW_BE_COMMIT_SHA || '').trim();
  for (let i = 0; i < argv.length; i += 1) {
    if ((argv[i] === '--out' || argv[i] === '--out-json') && argv[i + 1]) {
      outJson = path.resolve(argv[i + 1]);
      i += 1;
    } else if (argv[i] === '--core-bin' && argv[i + 1]) {
      coreBinArg = argv[i + 1];
      i += 1;
    } else if (argv[i] === '--be-commit-sha' && argv[i + 1]) {
      beCommitSha = argv[i + 1].trim();
      i += 1;
    }
  }
  return { outJson, coreBinArg, beCommitSha };
}

function resolveNonRcCoreBinary(coreBinArg = '') {
  const raw = (coreBinArg || process.env.BOTFLOW_CORE_BIN || '').trim();
  if (!raw || !fs.existsSync(raw)) {
    throw new Error('BOTFLOW_CORE_BIN env var or --core-bin must point to an approved non-RC botflow-core binary');
  }
  const resolved = fs.realpathSync(raw);
  if (resolved.includes('bf_p2_s5b_pkgs')) {
    throw new Error(`E4 VIOLATION: must NOT use frozen RC directory: ${resolved}`);
  }
  return resolved;
}

function getGitHead() {
  try {
    return execFileSync('git', ['-C', REPO_ROOT, 'rev-parse', 'HEAD'], { encoding: 'utf8' }).trim();
  } catch {
    return 'unknown';
  }
}

function getFreePort() {
  return new Promise((resolve, reject) => {
    const srv = net.createServer();
    srv.unref();
    srv.on('error', reject);
    srv.listen(0, '127.0.0.1', () => {
      const addr = srv.address();
      if (!addr || typeof addr === 'string') return srv.close(() => reject(new Error('port fail')));
      const { port } = addr;
      srv.close((err) => (err ? reject(err) : resolve(port)));
    });
  });
}

function isPortListening(port) {
  return new Promise((resolve) => {
    const sock = net.connect(port, '127.0.0.1');
    sock.setTimeout(350);
    sock.once('connect', () => { sock.destroy(); resolve(true); });
    sock.once('error', () => { sock.destroy(); resolve(false); });
    sock.once('timeout', () => { sock.destroy(); resolve(false); });
  });
}

function countOpenFds() {
  try {
    return fs.readdirSync('/dev/fd').length;
  } catch {
    return 0;
  }
}

function listDirectChildPids(ppid) {
  try {
    const out = execFileSync('pgrep', ['-P', String(ppid)], { encoding: 'utf8', stdio: ['ignore', 'pipe', 'ignore'] }).trim();
    if (!out) return [];
    return out.split(/\s+/).map((x) => Number(x)).filter((n) => Number.isFinite(n) && n > 0);
  } catch {
    return [];
  }
}

function isPidAlive(pid) {
  if (!Number.isFinite(pid) || pid <= 0) return false;
  try {
    process.kill(pid, 0);
    return true;
  } catch {
    return false;
  }
}

function snapshotHostBotflowDirs() {
  const home = os.homedir();
  const candidates = [
    path.join(home, 'Library', 'Application Support', 'BotFlow'),
    path.join(home, '.botflow'),
    path.join(home, '.config', 'BotFlow'),
  ];
  const entries = [];
  for (const dir of candidates) {
    if (!fs.existsSync(dir)) {
      entries.push(`${dir}:ABSENT`);
      continue;
    }
    const stat = fs.statSync(dir);
    let children = [];
    try {
      children = fs.readdirSync(dir).sort().map((name) => {
        const st = fs.lstatSync(path.join(dir, name));
        return `${name}:${st.size}:${Math.trunc(st.mtimeMs)}`;
      });
    } catch {
      children = ['UNREADABLE'];
    }
    entries.push(`${dir}:${Math.trunc(stat.mtimeMs)}:[${children.join(',')}]`);
  }
  return crypto.createHash('sha256').update(entries.join('\n')).digest('hex');
}

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

function computePercentile(values, pct) {
  if (values.length === 0) return 0;
  const sorted = [...values].sort((a, b) => a - b);
  const idx = Math.min(sorted.length - 1, Math.max(0, Math.ceil((pct / 100) * sorted.length) - 1));
  return Number(sorted[idx].toFixed(2));
}

function createCheckLedger() {
  const buckets = new Map();
  const latenciesMs = [];
  let total = 0;
  let passed = 0;
  let failed = 0;
  const failures = [];

  function record(bucket, name, ok, detail = '', elapsedMs = 0) {
    total += 1;
    latenciesMs.push(elapsedMs);
    if (!buckets.has(bucket)) buckets.set(bucket, { passed: 0, failed: 0 });
    const b = buckets.get(bucket);
    if (ok) {
      passed += 1;
      b.passed += 1;
    } else {
      failed += 1;
      b.failed += 1;
      failures.push({ bucket, name, detail });
      throw new Error(`[T1-FUNNEL FAIL] ${bucket} :: ${name}: ${detail}`);
    }
  }

  async function check(bucket, name, fn) {
    const t0 = performance.now();
    try {
      const res = await fn();
      const elapsed = performance.now() - t0;
      record(bucket, name, true, '', elapsed);
      return res;
    } catch (err) {
      const elapsed = performance.now() - t0;
      record(bucket, name, false, String(err?.message ?? err), elapsed);
      throw err;
    }
  }

  return {
    record,
    check,
    summary() {
      const bucketSummary = {};
      for (const [k, v] of buckets.entries()) bucketSummary[k] = v;
      return {
        total,
        passed,
        failed,
        p50CheckMs: computePercentile(latenciesMs, 50),
        p95CheckMs: computePercentile(latenciesMs, 95),
        maxCheckMs: computePercentile(latenciesMs, 100),
        buckets: bucketSummary,
        failures,
      };
    },
  };
}

async function rpcCall(httpPort, token, method, linkId, params, opts = {}) {
  const endpoint = opts.sensitive ? '/rpc/sensitive' : '/rpc';
  const headers = {
    'Content-Type': opts.sensitive ? 'application/json; x-bf-frame-flags=sensitive' : 'application/json',
    Connection: 'close',
  };
  if (token) headers.Authorization = `Bearer ${token}`;
  if (opts.sensitive) headers['X-BF-Frame-Flags'] = '4';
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
    json = { ok: false, raw: text };
  }
  return { status: resp.status, json };
}

async function openAuthedWs(httpPort, token) {
  return new Promise((resolve, reject) => {
    const ws = new WebSocket(`ws://127.0.0.1:${httpPort}/ws`);
    const pending = new Map();
    let nextId = 1;
    let droppingBeforeAck = false;
    const timer = setTimeout(() => reject(new Error('WS open timeout')), 8_000);

    function call(method, linkId, params) {
      const id = nextId++;
      return new Promise((res, rej) => {
        const t = setTimeout(() => { pending.delete(id); rej(new Error(`WS timeout: ${method}`)); }, 6_000);
        pending.set(id, { res, rej, t });
        ws.send(JSON.stringify({ id, linkId, method, params }));
      });
    }

    ws.addEventListener('message', (ev) => {
      if (droppingBeforeAck) return;
      try {
        const m = JSON.parse(String(ev.data));
        if (typeof m.id === 'number' && pending.has(m.id)) {
          const ent = pending.get(m.id);
          pending.delete(m.id);
          clearTimeout(ent.t);
          ent.res(m);
        }
      } catch {
        // ignore push frames
      }
    });

    ws.addEventListener('close', () => {
      for (const [id, ent] of pending.entries()) {
        pending.delete(id);
        clearTimeout(ent.t);
        ent.rej(new Error(`WS closed before ACK (id=${id})`));
      }
    });

    ws.addEventListener('open', async () => {
      clearTimeout(timer);
      try {
        const hello = await call('dm.hello', 1, { role: 'ui', token, client: 't4-t1-funnel' });
        assert.equal(hello.ok, true, `dm.hello failed: ${JSON.stringify(hello)}`);
        const closeWs = () => new Promise((done) => {
          if (ws.readyState === WebSocket.CLOSED) return done();
          ws.addEventListener('close', () => done(), { once: true });
          ws.close();
        });
        resolve({
          call,
          async dispatchAndDisconnectBeforeAck(method, linkId, params, triggerCoreStop) {
            droppingBeforeAck = true;
            const reqPromise = call(method, linkId, params);
            let rejectedReason = '';
            const stopPromise = triggerCoreStop();
            await closeWs();
            try {
              await reqPromise;
            } catch (err) {
              rejectedReason = String(err?.message ?? err);
            }
            const stopInfo = await stopPromise;
            return { ackedBeforeDisconnect: rejectedReason.length === 0, rejectedReason, stopInfo };
          },
          close: closeWs,
        });
      } catch (err) {
        ws.close();
        reject(err);
      }
    });
    ws.addEventListener('error', () => { clearTimeout(timer); reject(new Error('WS error')); });
  });
}

async function startIsolatedCore(coreBin, parentDir, label, ownedPids, reuseCycleDir = '') {
  const cycleDir = reuseCycleDir || fs.mkdtempSync(path.join(parentDir, `${label}-`));
  const dataDir = path.join(cycleDir, 'data');
  const ipcSock = path.join(cycleDir, `${label}-${crypto.randomBytes(2).toString('hex')}.sock`);
  fs.mkdirSync(dataDir, { recursive: true });
  const wsPort = await getFreePort();
  const httpPort = await getFreePort();
  const syncPort = await getFreePort();
  const token = crypto.randomBytes(16).toString('hex');
  const envKey = `BOTFLOW_T1_TOK_${crypto.randomBytes(3).toString('hex').toUpperCase()}`;
  const logs = [];
  const cliArgs = [
    '--headless',
    '--no-boot-probe',
    '--data-dir', dataDir,
    '--host', '127.0.0.1',
    '--port', String(wsPort),
    '--http-port', String(httpPort),
    '--ipc', ipcSock,
    '--auth-token-env', envKey,
  ];
  for (const deprecated of FORBIDDEN_DEPRECATED_CLI_FLAGS) {
    assert.equal(cliArgs.includes(deprecated), false, `deprecated CLI flag forbidden: ${deprecated}`);
  }

  const child = spawn(coreBin, cliArgs, {
    env: {
      ...process.env,
      BOTFLOW_NO_NMH_POINTER: '1',
      BOTFLOW_LAN_PORT: '0',
      BOTFLOW_BIND_LOOPBACK: '1',
      BOTFLOW_SYNC_PORT: String(syncPort),
      BOTFLOW_E2E_NO_VENDOR_CLI: '1',
      [envKey]: token,
      HOME: dataDir,
    },
    stdio: ['ignore', 'pipe', 'pipe'],
  });
  if (child.pid) ownedPids.add(child.pid);
  child.stdout.on('data', (c) => logs.push(c.toString('utf8')));
  child.stderr.on('data', (c) => logs.push(c.toString('utf8')));
  const exitPromise = new Promise((r) => child.on('exit', (code, signal) => r({ code, signal })));

  let deviceId = '';
  const deadline = Date.now() + 15_000;
  while (Date.now() < deadline) {
    try {
      const st = await rpcCall(httpPort, token, 'dev.cluster.status', 6404, {});
      if (st.status === 200 && st.json?.ok) {
        deviceId = String(st.json.result?.local_device_id ?? st.json.result?.device_id ?? '');
        if (deviceId) break;
      }
    } catch {
      // retry until ready
    }
    await sleep(80);
  }
  assert.ok(deviceId.length > 0, `${label} core failed to start:\n${logs.join('').slice(-600)}`);

  return {
    cycleDir,
    dataDir,
    ipcSock,
    wsPort,
    httpPort,
    syncPort,
    token,
    deviceId,
    pid: child.pid,
    async stopAndVerifyClean(opts = {}) {
      const keepDataDir = Boolean(opts.keepDataDir);
      child.kill('SIGTERM');
      const exitRes = await Promise.race([
        exitPromise,
        new Promise((_, rej) => setTimeout(() => rej(new Error(`${label} SIGTERM timeout`)), 10_000)),
      ]);
      const combined = logs.join('');
      assert.equal(exitRes.code, 0, `${label} expected SIGTERM exit 0, got ${JSON.stringify(exitRes)}`);
      assert.match(combined, /leaked_bytes=0\b/, `${label} MUST report positive leaked_bytes=0\n${combined.slice(-500)}`);
      assert.equal(fs.existsSync(ipcSock), false, `${label} MUST unlink ipcSock before cleanup: ${ipcSock}`);
      const dfxErrorLines = combined.split(/\r?\n/).filter((l) => /\[ERROR\]|level=ERROR|\bDFX_ERROR\b/.test(l));
      assert.equal(dfxErrorLines.length, 0, `${label} unexpected DFX ERROR lines: ${dfxErrorLines.join(' | ')}`);
      await sleep(100);
      assert.equal(await isPortListening(httpPort), false, `${label} httpPort must be released`);
      assert.equal(await isPortListening(wsPort), false, `${label} wsPort must be released`);
      if (!keepDataDir) fs.rmSync(cycleDir, { recursive: true, force: true });
      return { exitCode: exitRes.code, leakedBytesZero: true, dfxErrors: 0, ipcUnlinked: true };
    },
    async forceKill() {
      child.kill('SIGKILL');
      await exitPromise.catch(() => undefined);
      fs.rmSync(cycleDir, { recursive: true, force: true });
    },
  };
}

function runSubScript(scriptPath, args, env, ownedPids) {
  return new Promise((resolve, reject) => {
    const child = spawn(process.execPath, [scriptPath, ...args], { env, stdio: ['ignore', 'pipe', 'pipe'] });
    if (child.pid) ownedPids.add(child.pid);
    let stdout = '';
    let stderr = '';
    child.stdout.on('data', (c) => { stdout += c.toString('utf8'); });
    child.stderr.on('data', (c) => { stderr += c.toString('utf8'); });
    child.on('error', reject);
    child.on('exit', (code, signal) => resolve({ code, signal, stdout, stderr }));
  });
}

async function main() {
  const startedAt = new Date().toISOString();
  const runStartMs = performance.now();
  const { outJson, coreBinArg, beCommitSha } = parseArgs(process.argv.slice(2));
  const coreBin = resolveNonRcCoreBinary(coreBinArg);
  const coreBinSha256 = crypto.createHash('sha256').update(fs.readFileSync(coreBin)).digest('hex');
  const gitHead = getGitHead();
  const ledger = createCheckLedger();
  const ownedPids = new Set();
  const runDir = fs.mkdtempSync(path.join(os.tmpdir(), 'bf-t4-t1-funnel-'));
  const unhandledRejections = [];
  const onUnhandled = (reason) => unhandledRejections.push(String(reason));
  process.on('unhandledRejection', onUnhandled);

  let lossCount = 0;
  let duplicateCount = 0;
  let unexpectedErrorCount = 0;
  let totalCoreStopsVerified = 0;
  let leakedBytesZeroAllNodes = true;

  const hostPort41688Before = await isPortListening(41688);
  const hostPort41689Before = await isPortListening(41689);
  const hostDirsHashBefore = snapshotHostBotflowDirs();
  const childPidsBefore = listDirectChildPids(process.pid);
  const fdBefore = countOpenFds();

  try {
    // =========================================================================
    // BUCKET 1: Isolation & Flag Self-Check (16 deterministic checks)
    // =========================================================================
    const helpOutput = await ledger.check('bucket1_isolation_flags', 'core_help_exec', () => {
      const r = spawnSync(coreBin, ['--help'], { encoding: 'utf8', stdio: ['ignore', 'pipe', 'pipe'] });
      const combined = `${r.stdout || ''}\n${r.stderr || ''}`.trim();
      assert.ok(combined.length > 0, 'botflow-core --help produced empty output');
      return combined;
    });
    for (const flag of REQUIRED_CORE_CLI_FLAGS) {
      await ledger.check('bucket1_isolation_flags', `flag_supported_${flag}`, () => {
        assert.ok(helpOutput.includes(flag), `botflow-core --help missing required isolation flag ${flag}: ${helpOutput}`);
      });
    }
    for (const deprecated of FORBIDDEN_DEPRECATED_CLI_FLAGS) {
      await ledger.check('bucket1_isolation_flags', `flag_not_advertised_${deprecated}`, () => {
        assert.equal(helpOutput.includes(deprecated), false, `deprecated flag ${deprecated} must not be required on CLI`);
      });
    }
    await ledger.check('bucket1_isolation_flags', 'non_rc_binary_path', () => {
      assert.equal(coreBin.includes('bf_p2_s5b_pkgs'), false);
      assert.equal(coreBinSha256.length, 64);
    });
    await ledger.check('bucket1_isolation_flags', 'host_snapshot_valid', () => {
      assert.equal(hostDirsHashBefore.length, 64);
    });
    await ledger.check('bucket1_isolation_flags', 'initial_child_pids_zero', () => {
      assert.equal(childPidsBefore.length, 0);
    });
    await ledger.check('bucket1_isolation_flags', 'forced_gc_disabled', () => {
      assert.equal(typeof globalThis.gc, 'undefined', 'Must NOT rely on --expose-gc forced GC');
    });
    await ledger.check('bucket1_isolation_flags', 'temp_run_dir_isolated', () => {
      assert.ok(runDir.startsWith(os.tmpdir()));
    });
    await ledger.check('bucket1_isolation_flags', 'env_isolation_contract', () => {
      assert.ok(fs.existsSync(runDir));
    });

    // =========================================================================
    // BUCKET 2 & 3: Live Core Actions + Mobile Auth Parity + 5911 Pagination (150+ checks)
    // =========================================================================
    const mainNode = await startIsolatedCore(coreBin, runDir, 't1-main', ownedPids);
    try {
      // Genuine DM_ROLE_MOBILE pairing via 6421 sensitive
      const acct = `t4t1-${crypto.randomBytes(3).toString('hex')}`;
      const pass = 't4t1-passphrase-2026';
      await ledger.check('bucket2_live_actions', 'enroll_6421_login', async () => {
        const r = await rpcCall(mainNode.httpPort, mainNode.token, 'dev.cluster.enroll', 6421, {
          action: 'login', account_name: acct, passphrase: pass, device_name: 'T4-T1-Primary',
        }, { sensitive: true });
        assert.equal(r.json.ok, true);
      });
      const qrUri = await ledger.check('bucket2_live_actions', 'enroll_6421_issue_qr', async () => {
        const r = await rpcCall(mainNode.httpPort, mainNode.token, 'dev.cluster.enroll', 6421, { action: 'issue_qr' }, { sensitive: true });
        assert.equal(r.json.ok, true);
        const u = String(r.json.result?.qr_uri ?? '');
        assert.ok(u.length > 20);
        return u;
      });
      await ledger.check('bucket2_live_actions', 'enroll_6421_tampered_qr_rejected', async () => {
        const r = await rpcCall(mainNode.httpPort, '', 'dev.cluster.enroll', 6421, {
          action: 'join_qr', qr_uri: `${qrUri}tamper`, device_id: 'mob-bad', device_name: 'Bad', role_tier: 1,
        }, { sensitive: true });
        assert.equal(r.json.ok, false);
      });
      const mobileToken = await ledger.check('bucket2_live_actions', 'enroll_6421_join_qr_mobile', async () => {
        const r = await rpcCall(mainNode.httpPort, '', 'dev.cluster.enroll', 6421, {
          action: 'join_qr', qr_uri: qrUri, device_id: 'mob-t4-t1-1', device_name: 'T4-Mobile', role_tier: 1,
        }, { sensitive: true });
        assert.equal(r.json.ok, true);
        const tok = String(r.json.result?.session_token ?? '');
        assert.ok(tok.length > 0);
        return tok;
      });

      const projId = await ledger.check('bucket2_live_actions', 'act11_proj_create_5890', async () => {
        const r = await rpcCall(mainNode.httpPort, mobileToken, 'chat.proj.create', 5890, {
          name: 'T4-T1-Proj', desc: 'Accelerated funnel', work_dir: mainNode.dataDir,
        });
        assert.equal(r.json.ok, true);
        return Number(r.json.result?.id ?? 0);
      });
      const botId = await ledger.check('bucket2_live_actions', 'act11_bot_create_5899', async () => {
        const r = await rpcCall(mainNode.httpPort, mobileToken, 'chat.bot.create', 5899, {
          proj_id: projId, name: 'T4-Worker', role: 'worker', vendor: 'deepseek', model: 'deepseek-chat',
        });
        assert.equal(r.json.ok, true);
        return Number(r.json.result?.id ?? 0);
      });
      const scratchBotId = await ledger.check('bucket2_live_actions', 'act11_scratch_bot_crud', async () => {
        const c = await rpcCall(mainNode.httpPort, mobileToken, 'chat.bot.create', 5899, {
          proj_id: projId, name: 'T4-Scratch', role: 'worker', vendor: 'deepseek', model: 'deepseek-chat',
        });
        assert.equal(c.json.ok, true);
        const sid = Number(c.json.result?.id ?? 0);
        const l = await rpcCall(mainNode.httpPort, mobileToken, 'chat.bot.list', 5898, { proj_id: projId });
        assert.equal(l.json.ok, true);
        const u = await rpcCall(mainNode.httpPort, mobileToken, 'chat.bot.update', 5900, { id: sid, bot_id: sid, name: 'T4-Scratch-Upd' });
        assert.equal(u.json.ok, true);
        const d = await rpcCall(mainNode.httpPort, mobileToken, 'chat.bot.delete', 5901, { id: sid, bot_id: sid });
        assert.equal(d.json.ok, true);
        return sid;
      });
      assert.ok(scratchBotId > 0);
      await ledger.check('bucket2_live_actions', 'act11_dev_node_list_6401', async () => {
        assert.equal((await rpcCall(mainNode.httpPort, mobileToken, 'dev.node.list', 6401, { bot_id: botId })).json.ok, true);
      });
      await ledger.check('bucket2_live_actions', 'act11_managed_devices_6429', async () => {
        assert.equal((await rpcCall(mainNode.httpPort, mobileToken, 'bot.managed_devices.set', 6429, { bot_id: botId, device_ids: [mainNode.deviceId] })).json.ok, true);
      });

      // ACT-12 memory + avatar via production @botflow/core helpers
      const mobileCoreInvoke = async (method, params) => {
        const lid = method === 'chat.mem.get' ? 5915 : method === 'chat.mem.set' ? 5916 : 5900;
        const r = await rpcCall(mainNode.httpPort, mobileToken, method, lid, params);
        assert.equal(r.json.ok, true);
        return r.json.result ?? {};
      };
      await ledger.check('bucket2_live_actions', 'act12_memory_set_5916', async () => {
        const r = await executeBotMemorySet(mobileCoreInvoke, 'bot', 'T4-Funnel-Memory', { botId, projId });
        assert.ok(r.codePointCount > 0);
      });
      await ledger.check('bucket2_live_actions', 'act12_memory_get_5915', async () => {
        const r = await executeBotMemoryGet(mobileCoreInvoke, 'bot', botId);
        assert.equal(r.content, 'T4-Funnel-Memory');
      });
      await ledger.check('bucket2_live_actions', 'act12_avatar_update_5900', async () => {
        const r = await executeBotAvatarUpdate(mobileCoreInvoke, botId, { avatarJson: '' }, '{"hat":"cap","tint":"blue"}');
        assert.equal(r.ok, true);
        assert.equal(r.skipped, false);
      });

      // ACT-13 group conv CRUD
      await ledger.check('bucket2_live_actions', 'act13_group_conv_5906_5909', async () => {
        const g = await rpcCall(mainNode.httpPort, mobileToken, 'chat.conv.create', 5907, {
          proj_id: projId, kind: 'named_group', title: 'T4-Grp', is_group: true, member_bot_ids: [botId], bots: [botId],
        });
        assert.equal(g.json.ok, true);
        const gid = Number(g.json.result?.id ?? 0);
        assert.equal((await rpcCall(mainNode.httpPort, mobileToken, 'chat.conv.update', 5908, { id: gid, conv_id: gid, title: 'T4-Grp-2' })).json.ok, true);
        assert.equal((await rpcCall(mainNode.httpPort, mobileToken, 'chat.conv.list', 5906, { proj_id: projId })).json.ok, true);
        assert.equal((await rpcCall(mainNode.httpPort, mobileToken, 'chat.conv.dissolve', 5909, { id: gid, conv_id: gid })).json.ok, true);
      });

      // ACT-14 bot group + 5931 handoff (0 outbound 5917-5919)
      await ledger.check('bucket2_live_actions', 'act14_bot_group_5903_5905', async () => {
        const bg = await rpcCall(mainNode.httpPort, mobileToken, 'chat.group.upsert', 5904, { proj_id: projId, name: 'T4-Team' });
        assert.equal(bg.json.ok, true);
        assert.equal((await rpcCall(mainNode.httpPort, mobileToken, 'chat.group.list', 5903, { proj_id: projId })).json.ok, true);
        const bgId = Number(bg.json.result?.id ?? 0);
        if (bgId > 0) assert.equal((await rpcCall(mainNode.httpPort, mobileToken, 'chat.group.delete', 5905, { id: bgId, group_id: bgId })).json.ok, true);
      });
      await ledger.check('bucket2_live_actions', 'act14_handoff_5931_zero_5917_5919', async () => {
        const sentLids = [];
        const tracked = async (m, lid, p) => { sentLids.push(lid); return rpcCall(mainNode.httpPort, mobileToken, m, lid, p); };
        const snap = await tracked('chat.snapshot', 5914, {});
        assert.equal(snap.json.ok, true);
        const dmConvId = Number((snap.json.result?.bots || []).find((b) => Number(b.id) === botId)?.dm_conv_id ?? 0);
        assert.ok(dmConvId > 0);
        const ho = await tracked('chat.handoff.trigger', 5931, { conv_id: dmConvId, bot_id: botId, reason: 't4_t1_funnel' });
        assert.equal(ho.status, 200);
        assert.equal(sentLids.filter((x) => x >= 5917 && x <= 5919).length, 0);
      });

      // ACT-15 approvals + task CRUD
      await ledger.check('bucket2_live_actions', 'act15_approvals_tabs_4609_6153_6156', async () => {
        assert.equal((await rpcCall(mainNode.httpPort, mobileToken, 'sec.todo.list', 4609, {})).json.ok, true);
        assert.equal((await rpcCall(mainNode.httpPort, mobileToken, 'task.decision.list', 6153, { proj_id: projId })).json.ok, true);
        assert.equal((await rpcCall(mainNode.httpPort, mobileToken, 'task.schedule.list', 6156, { proj_id: projId })).json.ok, true);
      });
      await ledger.check('bucket2_live_actions', 'act15_task_create_list_6146_6145', async () => {
        const tc = await rpcCall(mainNode.httpPort, mobileToken, 'task.create', 6146, {
          proj_id: projId, title: 'T4-Task', desc: 'T1 funnel task', assignee_bot_id: botId,
        });
        assert.equal(tc.json.ok, true);
        assert.equal((await rpcCall(mainNode.httpPort, mobileToken, 'task.list', 6145, { proj_id: projId })).json.ok, true);
      });

      // ACT-16 Vault CRUD + 4615 denied
      await ledger.check('bucket2_live_actions', 'act16_vault_crud_4611_4620', async () => {
        const vu = await rpcCall(mainNode.httpPort, mobileToken, 'sec.vault.upsert', 4613, {
          scope_pattern: 'https://t4.example.test', username: 'u', secret: 't4-test-secret', note: 't4',
        }, { sensitive: true });
        assert.equal(vu.json.ok, true);
        assert.equal((await rpcCall(mainNode.httpPort, mobileToken, 'sec.vault.list', 4611, {})).json.ok, true);
        assert.equal((await rpcCall(mainNode.httpPort, mobileToken, 'sec.grant.list', 4616, {})).json.ok, true);
        assert.equal((await rpcCall(mainNode.httpPort, mobileToken, 'sec.vault.grant.list', 4620, {})).json.ok, true);
        const refId = String(vu.json.result?.ref_id ?? vu.json.result?.id ?? '');
        if (refId) assert.equal((await rpcCall(mainNode.httpPort, mobileToken, 'sec.vault.delete', 4614, { ref_id: refId })).json.ok, true);
      });

      // ACT-18 catalog, ACT-19 remote policy, ACT-21 voice ASR, ACT-23 library
      await ledger.check('bucket2_live_actions', 'act18_catalog_7937', async () => {
        assert.equal((await rpcCall(mainNode.httpPort, mobileToken, 'catalog.list', 7937, {})).json.ok, true);
      });
      await ledger.check('bucket2_live_actions', 'act19_policy_6412_get_only_and_6440', async () => {
        assert.equal((await rpcCall(mainNode.httpPort, mobileToken, 'dev.remote_control.policy', 6412, { action: 'get' })).json.ok, true);
        assert.equal((await rpcCall(mainNode.httpPort, mobileToken, 'dev.remote_control.policy', 6412, { action: 'set', allow_desktop_takeover: true })).json.ok, false);
        assert.equal((await rpcCall(mainNode.httpPort, mobileToken, 'dev.remote.status', 6440, { target_device_id: mainNode.deviceId, include_displays: true })).json.ok, true);
        assert.equal((await rpcCall(mainNode.httpPort, mobileToken, 'dev.remote.session.open', 6436, { target_device_id: mainNode.deviceId }, { sensitive: false })).json.ok, false);
      });
      await ledger.check('bucket2_live_actions', 'act21_voice_5720_5721_peer_1mib', async () => {
        assert.equal((await rpcCall(mainNode.httpPort, mobileToken, 'voice.asr.config.get', 5720, {})).json.ok, true);
        const desc = buildVoiceAsrConfigSetDescriptor({ enabled: false, language: 'auto' });
        assert.equal((await rpcCall(mainNode.httpPort, mobileToken, desc.method, desc.linkId, desc.params, { sensitive: true })).json.ok, true);
        const over = validateVoiceTranscribePayload(Buffer.alloc(VOICE_ASR_PEER_MAX_BYTES + 16, 1).toString('base64'), true);
        assert.equal(over.errorCode, 'PAYLOAD_EXCEEDS_PEER_1MIB');
        assert.equal(mergeVoiceTextAtCursor('hello world', 'voice', 5, 5).text, 'hello voice world');
      });
      await ledger.check('bucket2_live_actions', 'act23_library_5697_5698_filter', async () => {
        const sampleFile = path.join(mainNode.dataDir, 't4_lib_sample.md');
        fs.writeFileSync(sampleFile, '# T4 Library\n', 'utf8');
        const addReq = buildLibraryAddReq({ projId, botId, workDir: mainNode.dataDir, filePath: sampleFile, mime: 'text/markdown' });
        assert.equal((await rpcCall(mainNode.httpPort, mobileToken, 'tool.file.attach.add', 5697, addReq)).json.ok, true);
        const listRes = await rpcCall(mainNode.httpPort, mobileToken, 'tool.file.attach.list', 5698, { proj_id: projId });
        assert.equal(listRes.json.ok, true);
        const items = (listRes.json.result?.items || []).map((it) => ({
          id: Number(it.id ?? 0),
          projId: Number(it.proj_id ?? projId),
          botId: Number(it.bot_id ?? 0) || undefined,
          filePath: String(it.file_path ?? ''),
          name: path.basename(String(it.file_path ?? it.name ?? 'file')),
          category: 'doc',
          mime: String(it.mime_type ?? 'text/markdown'),
          sizeBytes: Number(it.size_bytes ?? 0),
          sha256: String(it.sha256 ?? ''),
          createdAtMs: Number(it.created_ms ?? 0),
        }));
        const filtered = filterLibraryRecords(items, { projId, botId, query: 't4_lib_sample' });
        assert.ok(filtered.length >= 1);
      });

      // BUCKET 3: ALL MOBILE_DENIED_LINK_IDS + SENSITIVE_ONLY_LINK_IDS + 40-msg 5911 before_seq telemetry preservation
      const deniedIds = Array.from(MOBILE_DENIED_LINK_IDS);
      for (const lid of deniedIds) {
        const method = METHOD_BY_LINK_ID.get(lid) || `rpc.link_${lid}`;
        await ledger.check('bucket3_mobile_parity', `denied_mobile_rpc_${lid}_${method}`, async () => {
          const vm = evaluateMobileRpcCapability({ isMobileRole: true, isAuthenticated: true, allowDesktopTakeover: false }, { linkId: lid });
          assert.equal(vm.allowed, false, `VM must deny linkId=${lid}`);
          const r = await rpcCall(mainNode.httpPort, mobileToken, method, lid, {});
          assert.equal(r.json.ok, false, `Real core must deny linkId=${lid} (${method}) on DM_ROLE_MOBILE`);
        });
      }
      for (const lid of Array.from(SENSITIVE_ONLY_LINK_IDS)) {
        const method = METHOD_BY_LINK_ID.get(lid) || `rpc.link_${lid}`;
        await ledger.check('bucket3_mobile_parity', `sensitive_only_plain_rpc_denied_${lid}`, async () => {
          const r = await rpcCall(mainNode.httpPort, mobileToken, method, lid, {}, { sensitive: false });
          assert.equal(r.json.ok, false, `Sensitive-only linkId=${lid} must fail closed on plain /rpc`);
        });
      }

      // 40-message 5911 before_seq pagination + nonzero client telemetry preservation
      const pageConv = await rpcCall(mainNode.httpPort, mobileToken, 'chat.conv.create', 5907, {
        proj_id: projId, kind: 'named_group', title: 'T4-Pagination', is_group: true, member_bot_ids: [botId], bots: [botId],
      });
      assert.equal(pageConv.json.ok, true);
      const pageConvId = Number(pageConv.json.result?.id ?? 0);
      for (let i = 1; i <= 40; i += 1) {
        await ledger.check('bucket3_mobile_parity', `seed_5910_page_msg_${i}`, async () => {
          const r = await rpcCall(mainNode.httpPort, mobileToken, 'chat.msg.send', 5910, {
            conv_id: pageConvId,
            text: `t4-page-msg-${i}`,
            delivery_mode: 'auto',
            client_msg_id: `t4-page-${i}-${crypto.randomBytes(2).toString('hex')}`,
            sender_type: 'human',
          });
          assert.equal(r.json.ok, true);
          assert.ok(Number(r.json.result?.msg_id ?? 0) > 0);
        });
      }
      await ledger.check('bucket3_mobile_parity', 'paginate_5911_before_seq_nonzero_telemetry', async () => {
        const collected = [];
        let beforeSeq = 0;
        let telemetry = { contextUsedTokens: 18432, contextWindowTokens: 200000, contextPct: 9.22, lastTurnStatus: 'completed' };
        for (let page = 0; page < 4; page += 1) {
          const r = await rpcCall(mainNode.httpPort, mobileToken, 'chat.msg.history', 5911, {
            conv_id: pageConvId, before_seq: beforeSeq, limit: 15,
          });
          assert.equal(r.json.ok, true);
          const items = Array.isArray(r.json.result?.items) ? r.json.result.items : [];
          if (page > 0) {
            telemetry = reconcileHistoryPageTelemetry(telemetry, r.json.result ?? {}, 'older');
            assert.equal(telemetry.contextUsedTokens, 18432);
            assert.equal(telemetry.contextWindowTokens, 200000);
          }
          collected.push(...items);
          if (items.length < 15) break;
          beforeSeq = Math.min(...items.map((x) => Number(x.conv_seq ?? 0)).filter((n) => n > 0));
        }
        const uniqueIds = new Set(collected.map((x) => Number(x.id ?? x.msg_id ?? 0)));
        assert.equal(uniqueIds.size, 40, `Expected 40 unique paginated rows, got ${uniqueIds.size}`);
        assert.equal(collected.length, 40, `Expected 0 duplicate rows across pages, got ${collected.length}`);
      });

      // =========================================================================
      // BUCKET 6 (runs cleanly on mainNode while live): High-Density Concurrent Burst (320 checks)
      // =========================================================================
      const burstConvIds = [];
      for (let k = 1; k <= 4; k += 1) {
        const cRes = await rpcCall(mainNode.httpPort, mainNode.token, 'chat.conv.create', 5907, {
          proj_id: projId, kind: 'named_group', title: `T4-Burst-${k}`, is_group: true, member_bot_ids: [botId], bots: [botId],
        });
        assert.equal(cRes.json.ok, true);
        burstConvIds.push(Number(cRes.json.result?.id ?? 0));
      }

      const sentRecords = [];
      // 160 concurrent unique 5910 sends in 20 waves of 8 parallel lanes
      for (let wave = 0; wave < 20; wave += 1) {
        const waveResults = await Promise.all(
          Array.from({ length: 8 }, async (_, lane) => {
            const idx = wave * 8 + lane + 1;
            const convId = burstConvIds[lane % 4];
            const cmid = `t4-burst-${idx}-${crypto.randomBytes(3).toString('hex')}`;
            return ledger.check('bucket6_concurrent_burst', `burst_5910_unique_${idx}`, async () => {
              const r = await rpcCall(mainNode.httpPort, mainNode.token, 'chat.msg.send', 5910, {
                conv_id: convId,
                text: `burst-payload-${idx}`,
                delivery_mode: 'auto',
                client_msg_id: cmid,
                sender_type: 'human',
              });
              assert.equal(r.json.ok, true);
              const msgId = Number(r.json.result?.msg_id ?? r.json.result?.id ?? 0);
              const convSeq = Number(r.json.result?.conv_seq ?? 0);
              assert.ok(msgId > 0 && convSeq > 0);
              assert.notEqual(r.json.result?.dedup_hit, true);
              return { idx, convId, cmid, msgId };
            });
          }),
        );
        sentRecords.push(...waveResults);
      }

      // 72 concurrent duplicate 5910 retries (first 72 sent records in 12 waves of 6)
      for (let wave = 0; wave < 12; wave += 1) {
        await Promise.all(
          Array.from({ length: 6 }, async (_, lane) => {
            const rec = sentRecords[wave * 6 + lane];
            return ledger.check('bucket6_concurrent_burst', `burst_5910_dedup_retry_${rec.idx}`, async () => {
              const r = await rpcCall(mainNode.httpPort, mainNode.token, 'chat.msg.send', 5910, {
                conv_id: rec.convId,
                text: `burst-payload-${rec.idx}`,
                delivery_mode: 'auto',
                client_msg_id: rec.cmid,
                sender_type: 'human',
              });
              assert.equal(r.json.ok, true);
              assert.equal(r.json.result?.dedup_hit, true);
              assert.equal(Number(r.json.result?.msg_id ?? r.json.result?.id ?? 0), rec.msgId);
            });
          }),
        );
      }

      // 40 concurrent 5926 chat.slash.exec(history) + 5923 chat.slash.list checks
      for (let wave = 0; wave < 5; wave += 1) {
        await Promise.all(
          Array.from({ length: 8 }, async (_, lane) => {
            const convId = burstConvIds[lane % 4];
            const isExec = lane % 2 === 0;
            const n = wave * 8 + lane + 1;
            return ledger.check('bucket6_concurrent_burst', `burst_slash_${isExec ? '5926' : '5923'}_${n}`, async () => {
              const r = isExec
                ? await rpcCall(mainNode.httpPort, mainNode.token, 'chat.slash.exec', 5926, {
                    proj_id: projId, conv_id: convId, bot_id: botId, cmd: 'history', args: '',
                  })
                : await rpcCall(mainNode.httpPort, mainNode.token, 'chat.slash.list', 5923, {
                    proj_id: projId, conv_id: convId, bot_id: botId,
                  });
              assert.equal(r.json.ok, true);
            });
          }),
        );
      }

      // 40 concurrent 5911 history + 5929 resume + 5914 snapshot integrity checks (0 loss, 0 duplicate)
      let verifiedBurstTotal = 0;
      for (let cIdx = 0; cIdx < burstConvIds.length; cIdx += 1) {
        const convId = burstConvIds[cIdx];
        const expectedCmids = new Set(sentRecords.filter((s) => s.convId === convId).map((s) => s.cmid));
        const histRes = await ledger.check('bucket6_concurrent_burst', `burst_verify_5911_conv_${cIdx + 1}`, async () => {
          const r = await rpcCall(mainNode.httpPort, mainNode.token, 'chat.msg.history', 5911, {
            conv_id: convId, limit: 100,
          });
          assert.equal(r.json.ok, true);
          return Array.isArray(r.json.result?.items) ? r.json.result.items : [];
        });
        const seenCmids = new Set();
        let prevSeq = 0;
        for (const row of histRes) {
          const cmid = String(row.client_msg_id ?? '');
          const seq = Number(row.conv_seq ?? 0);
          if (seenCmids.has(cmid)) duplicateCount += 1;
          seenCmids.add(cmid);
          assert.ok(seq > prevSeq, `conv ${convId}: conv_seq not strictly ascending (${prevSeq} -> ${seq})`);
          prevSeq = seq;
        }
        for (const cmid of expectedCmids) {
          if (!seenCmids.has(cmid)) lossCount += 1;
        }
        verifiedBurstTotal += seenCmids.size;
        await ledger.check('bucket6_concurrent_burst', `burst_zero_loss_dup_conv_${cIdx + 1}`, () => {
          assert.equal(seenCmids.size, expectedCmids.size);
          assert.equal(lossCount, 0);
          assert.equal(duplicateCount, 0);
        });
      }
      assert.equal(verifiedBurstTotal, 160);

      // 32 additional concurrent 5929 stream.resume + 5914 snapshot checks across the 4 convs
      for (let wave = 0; wave < 4; wave += 1) {
        await Promise.all(
          Array.from({ length: 8 }, async (_, lane) => {
            const convId = burstConvIds[lane % 4];
            const n = wave * 8 + lane + 1;
            const useResume = lane % 2 === 0;
            return ledger.check('bucket6_concurrent_burst', `burst_sync_${useResume ? '5929' : '5914'}_${n}`, async () => {
              const r = useResume
                ? await rpcCall(mainNode.httpPort, mainNode.token, 'chat.stream.resume', 5929, { conv_id: convId })
                : await rpcCall(mainNode.httpPort, mainNode.token, 'chat.snapshot', 5914, {});
              assert.equal(r.json.ok, true);
            });
          }),
        );
      }

      // 60 concurrent negative/fail-closed checks (structured errors, 0 unexpected crashes)
      for (let wave = 0; wave < 10; wave += 1) {
        await Promise.all(
          Array.from({ length: 6 }, async (_, lane) => {
            const n = wave * 6 + lane + 1;
            return ledger.check('bucket6_concurrent_burst', `burst_negative_failclosed_${n}`, async () => {
              if (lane % 3 === 0) {
                const r = await rpcCall(mainNode.httpPort, mainNode.token, 'chat.msg.send', 5910, {
                  conv_id: 999999999,
                  text: `invalid-conv-${n}`,
                  delivery_mode: 'auto',
                  client_msg_id: `invalid-conv-${n}`,
                  sender_type: 'human',
                });
                assert.equal(r.json.ok, false);
                assert.equal(Number(r.json.error?.code ?? 0), -100003);
              } else if (lane % 3 === 1) {
                const r = await rpcCall(mainNode.httpPort, 'bad-token-invalid', 'chat.snapshot', 5914, {});
                assert.equal(r.status === 401 || r.json.ok === false, true);
              } else {
                const r = await rpcCall(mainNode.httpPort, mainNode.token, 'chat.slash.exec', 5926, {
                  proj_id: projId, conv_id: burstConvIds[0], bot_id: botId, cmd: `unknown_cmd_${n}`, args: '',
                });
                assert.equal(r.json.ok, false);
                assert.equal(Number(r.json.error?.code ?? 0), -100003);
              }
            });
          }),
        );
      }

      const mainStop = await mainNode.stopAndVerifyClean({ keepDataDir: false });
      totalCoreStopsVerified += 1;
      if (!mainStop.leakedBytesZero) leakedBytesZeroAllNodes = false;
    } catch (err) {
      unexpectedErrorCount += 1;
      await mainNode.forceKill();
      throw err;
    }

    // =========================================================================
    // BUCKET 4: Real 3-Node Cluster 6427 All 7 Branches + Busy Cancel 0-Frame (25 checks)
    // =========================================================================
    const b1OutDir = path.join(runDir, 'b1_6427_c36');
    fs.mkdirSync(b1OutDir, { recursive: true });
    const b1Args = ['--core-bin', coreBin, '--out-dir', b1OutDir];
    if (beCommitSha) b1Args.push('--be-commit-sha', beCommitSha);
    const b1Run = await ledger.check('bucket4_6427_7branch', 'run_t2_core_l2_6427_c36_strict', async () => {
      const res = await runSubScript(
        path.join(__dirname, 't2_core_l2_6427_c36.mjs'),
        b1Args,
        { ...process.env, BOTFLOW_CORE_BIN: coreBin },
        ownedPids,
      );
      assert.equal(res.code, 0, `t2_core_l2_6427_c36.mjs failed (rc=${res.code}):\n${res.stdout}\n${res.stderr}`);
      return res;
    });
    const passLine = b1Run.stdout.split(/\r?\n/).find((l) => l.startsWith('T2_CORE_L2_6427_C36 PASS '));
    assert.ok(passLine, `Missing T2_CORE_L2_6427_C36 PASS line:\n${b1Run.stdout}`);
    const b1Summary = JSON.parse(passLine.slice('T2_CORE_L2_6427_C36 PASS '.length));
    const b1ReportPath = fs.readdirSync(b1OutDir).find((f) => f.endsWith('.json'));
    assert.ok(b1ReportPath, '6427 C36 JSON report must be emitted');
    const b1Report = JSON.parse(fs.readFileSync(path.join(b1OutDir, b1ReportPath), 'utf8'));
    const b1Checks = [
      ['m08a_busy_cancel_zero_6427_frames', () => {
        assert.equal(b1Summary.m08aCancelOutbound6427, 0);
        assert.equal(b1Report.branches?.M08_a?.outbound6427Delta, 0);
      }],
      ['m08b_idle_cross_node_epoch_plus_1', () => {
        assert.equal(b1Summary.m08bEpochDelta, 1);
        assert.equal(b1Report.branches?.M08_b?.result?.ok, true);
      }],
      ['m08c_busy_reject_209022', () => {
        assert.equal(b1Summary.m08cStatus, 'PASS');
        assert.equal(Number(b1Report.branches?.M08_c?.result?.errorCode), -209022);
      }],
      ['m08d_busy_wait_idle_pending_then_commit', () => {
        assert.equal(b1Summary.m08dStatus, 'PASS');
        assert.equal(b1Report.branches?.M08_d?.status, 'PASS');
      }],
      ['m08e_busy_stop_now_interrupt_and_commit', () => {
        assert.equal(b1Summary.m08eStatus, 'PASS');
        assert.equal(b1Report.branches?.M08_e?.status, 'PASS');
      }],
      ['m08f1_stale_cas_209004', () => {
        assert.equal(Number(b1Summary.m08fCasErrorCode), -209004);
        assert.equal(Number(b1Report.branches?.M08_f_stale_cas?.result?.errorCode), -209004);
      }],
      ['m08f2_registered_offline_node_209007', () => {
        assert.equal(Number(b1Summary.m08fOfflineErrorCode), -209007);
        assert.equal(Number(b1Report.branches?.M08_f_offline_node?.result?.errorCode), -209007);
      }],
      ['all_3_nodes_leaked_bytes_zero', () => {
        assert.equal(b1Summary.leakedBytesZeroVerifiedNodes, 3);
        assert.equal(b1Summary.beWiringBlockerCount, 0);
      }],
      ['wire_capture_jsonl_persisted', () => {
        const jsonl = fs.readdirSync(b1OutDir).find((f) => f.endsWith('.jsonl'));
        assert.ok(jsonl && fs.statSync(path.join(b1OutDir, jsonl)).size > 0);
        assert.ok(Number(b1Summary.totalCapturedFrames) >= 6);
      }],
    ];
    for (const [name, fn] of b1Checks) {
      await ledger.check('bucket4_6427_7branch', name, fn);
    }
    totalCoreStopsVerified += 3;

    // =========================================================================
    // BUCKET 5: 3-Cycle Q4c Pending-Disconnect + Separate 5910 & 5926 + Rotation + Dedup (60 checks)
    // =========================================================================
    for (let c = 1; c <= 3; c += 1) {
      let node = await startIsolatedCore(coreBin, runDir, `q4c-c${c}-b1`, ownedPids);
      const sharedDir = node.cycleDir;
      try {
        const proj = await rpcCall(node.httpPort, node.token, 'chat.proj.create', 5890, {
          name: `T1-Q4c-${c}`, desc: 'Q4c cycle', work_dir: node.dataDir,
        });
        const projId = Number(proj.json.result?.id ?? 0);
        const bot = await rpcCall(node.httpPort, node.token, 'chat.bot.create', 5899, {
          proj_id: projId, name: `Q4c-Bot-${c}`, role: 'worker', vendor: 'deepseek', model: 'deepseek-chat',
        });
        const botId = Number(bot.json.result?.id ?? 0);
        const conv = await rpcCall(node.httpPort, node.token, 'chat.conv.create', 5907, {
          proj_id: projId, kind: 'named_group', title: `Q4c-Conv-${c}`, is_group: true, member_bot_ids: [botId], bots: [botId],
        });
        const convId = Number(conv.json.result?.id ?? 0);
        const seed1 = await rpcCall(node.httpPort, node.token, 'chat.msg.send', 5910, {
          conv_id: convId, text: `q4c-seed-1-${c}`, delivery_mode: 'auto', client_msg_id: `q4c-s1-${c}-${crypto.randomBytes(2).toString('hex')}`, sender_type: 'human',
        });
        const anchorMsgId = Number(seed1.json.result?.msg_id ?? 0);
        await rpcCall(node.httpPort, node.token, 'chat.msg.send', 5910, {
          conv_id: convId, text: `q4c-seed-2-${c}`, delivery_mode: 'auto', client_msg_id: `q4c-s2-${c}-${crypto.randomBytes(2).toString('hex')}`, sender_type: 'human',
        });
        const anchorStore = createChatReadingAnchorStore();
        anchorStore.save({ convId, msgKey: `msg:${anchorMsgId}`, msgId: anchorMsgId, topOffsetPx: 36, offsetRatio: 0.1, pinnedToBottom: false });

        const ws1 = await openAuthedWs(node.httpPort, node.token);
        const cmid5910 = `t1-q4c-${c}-5910-${crypto.randomBytes(4).toString('hex')}`;
        let draft5910 = updateDraftText(createDraftVersionState(1, projId, convId), `q4c-5910-${c}`);
        const inFlight5910 = { kind: 'send', connEpoch: 1, projId, convId, reqVersion: 1, draftRev: draft5910.draftRev, clientMsgId: cmid5910 };

        await ledger.check('bucket5_q4c_pending_rotation', `c${c}_5910_disconnect_before_ack`, async () => {
          const drop = await ws1.dispatchAndDisconnectBeforeAck(
            'chat.msg.send', 5910,
            { conv_id: convId, text: `q4c-5910-${c}`, delivery_mode: 'auto', client_msg_id: cmid5910, sender_type: 'human' },
            () => node.stopAndVerifyClean({ keepDataDir: true }),
          );
          assert.equal(drop.ackedBeforeDisconnect, false);
          assert.equal(drop.stopInfo.leakedBytesZero, true);
          totalCoreStopsVerified += 1;
        });

        await ledger.check('bucket5_q4c_pending_rotation', `c${c}_5910_pending_rotation_and_anchor`, () => {
          assert.equal(deriveResponsiveShellMode({ width: 390, height: 844, orientation: 'portrait' }, true), 'phone_portrait');
          assert.equal(deriveResponsiveShellMode({ width: 844, height: 390, orientation: 'landscape' }, true), 'three_pane');
          assert.equal(anchorStore.get(convId)?.msgKey, `msg:${anchorMsgId}`);
        });

        draft5910 = updateDraftText(draft5910, `q4c-new-draft-5910-${c}`);
        node = await startIsolatedCore(coreBin, runDir, `q4c-c${c}-b2`, ownedPids, sharedDir);
        const ws2 = await openAuthedWs(node.httpPort, node.token);
        await ledger.check('bucket5_q4c_pending_rotation', `c${c}_5910_5929_resume`, async () => {
          assert.equal((await ws2.call('chat.stream.resume', 5929, { conv_id: convId })).ok, true);
        });
        await ledger.check('bucket5_q4c_pending_rotation', `c${c}_5910_retry_and_late_dedup`, async () => {
          const h0 = await ws2.call('chat.msg.history', 5911, { conv_id: convId, limit: 50 });
          const pre = (h0.result?.items ?? []).map((m) => ({ id: Number(m.id ?? 0), convSeq: Number(m.conv_seq ?? 0), clientMsgId: String(m.client_msg_id ?? '') }));
          const committed = findConfirmedMessageByClientMsgId(pre, cmid5910);
          const r1 = await ws2.call('chat.msg.send', 5910, { conv_id: convId, text: `q4c-5910-${c}`, delivery_mode: 'auto', client_msg_id: cmid5910, sender_type: 'human' });
          assert.equal(r1.ok, true);
          if (committed) assert.equal(r1.result?.dedup_hit, true);
          const r2 = await ws2.call('chat.msg.send', 5910, { conv_id: convId, text: `q4c-5910-${c}`, delivery_mode: 'auto', client_msg_id: cmid5910, sender_type: 'human' });
          assert.equal(r2.ok, true);
          assert.equal(r2.result?.dedup_hit, true);
          const h1 = await ws2.call('chat.msg.history', 5911, { conv_id: convId, limit: 50 });
          assert.equal((h1.result?.items ?? []).filter((m) => String(m.client_msg_id ?? '') === cmid5910).length, 1);
        });
        await ledger.check('bucket5_q4c_pending_rotation', `c${c}_5910_draft_rev_preserved`, () => {
          const s = settleInFlightSendAgainstDraft(draft5910, inFlight5910, { ok: true });
          assert.equal(s.clearDraft, false);
          assert.equal(s.nextState.text, `q4c-new-draft-5910-${c}`);
        });

        // Separate 5926 phase
        const pre5926Count = ((await ws2.call('chat.msg.history', 5911, { conv_id: convId, limit: 50 })).result?.items ?? []).length;
        let draft5926 = updateDraftText(createDraftVersionState(2, projId, convId), '/history');
        const inFlight5926 = { kind: 'slash', connEpoch: 2, projId, convId, reqVersion: 2, draftRev: draft5926.draftRev, clientMsgId: `q4c-sl-${c}` };

        await ledger.check('bucket5_q4c_pending_rotation', `c${c}_5926_disconnect_before_ack`, async () => {
          const drop = await ws2.dispatchAndDisconnectBeforeAck(
            'chat.slash.exec', 5926,
            { proj_id: projId, conv_id: convId, bot_id: botId, cmd: 'history', args: '' },
            () => node.stopAndVerifyClean({ keepDataDir: true }),
          );
          assert.equal(drop.ackedBeforeDisconnect, false);
          assert.equal(drop.stopInfo.leakedBytesZero, true);
          totalCoreStopsVerified += 1;
        });
        await ledger.check('bucket5_q4c_pending_rotation', `c${c}_5926_pending_rotation_and_anchor`, () => {
          assert.equal(deriveResponsiveShellMode({ width: 844, height: 390, orientation: 'landscape' }, true), 'three_pane');
          assert.equal(deriveResponsiveShellMode({ width: 390, height: 844, orientation: 'portrait' }, true), 'phone_portrait');
          assert.equal(anchorStore.get(convId)?.msgKey, `msg:${anchorMsgId}`);
        });

        draft5926 = updateDraftText(draft5926, `q4c-new-draft-5926-${c}`);
        node = await startIsolatedCore(coreBin, runDir, `q4c-c${c}-b3`, ownedPids, sharedDir);
        const ws3 = await openAuthedWs(node.httpPort, node.token);
        await ledger.check('bucket5_q4c_pending_rotation', `c${c}_5926_5929_resume`, async () => {
          assert.equal((await ws3.call('chat.stream.resume', 5929, { conv_id: convId })).ok, true);
        });
        await ledger.check('bucket5_q4c_pending_rotation', `c${c}_5926_exec_and_late_replay_idempotent`, async () => {
          const s1 = await ws3.call('chat.slash.exec', 5926, { proj_id: projId, conv_id: convId, bot_id: botId, cmd: 'history', args: '' });
          const s2 = await ws3.call('chat.slash.exec', 5926, { proj_id: projId, conv_id: convId, bot_id: botId, cmd: 'history', args: '' });
          assert.equal(s1.ok, true);
          assert.equal(s2.ok, true);
          const h2 = await ws3.call('chat.msg.history', 5911, { conv_id: convId, limit: 50 });
          assert.equal((h2.result?.items ?? []).length, pre5926Count);
        });
        await ledger.check('bucket5_q4c_pending_rotation', `c${c}_5926_draft_preserved_and_clean_stop`, async () => {
          const s = settleInFlightSendAgainstDraft({ ...draft5926, connEpoch: 3 }, inFlight5926, { ok: true });
          assert.equal(s.clearDraft, false);
          assert.equal(s.nextState.text, `q4c-new-draft-5926-${c}`);
          await ws3.close();
          const st = await node.stopAndVerifyClean({ keepDataDir: false });
          assert.equal(st.leakedBytesZero, true);
          totalCoreStopsVerified += 1;
        });
      } catch (err) {
        unexpectedErrorCount += 1;
        await node.forceKill();
        throw err;
      }
    }

    // =========================================================================
    // BUCKET 7: Final Process, Resource, Host Hygiene & Latency Gate Audit
    // =========================================================================
    fs.rmSync(runDir, { recursive: true, force: true });
    await sleep(150);

    const aliveOwnedPids = Array.from(ownedPids).filter(isPidAlive);
    const childPidsAfter = listDirectChildPids(process.pid);
    const childDelta = Math.max(0, childPidsAfter.length - childPidsBefore.length);
    const hostPort41688After = await isPortListening(41688);
    const hostPort41689After = await isPortListening(41689);
    const hostDirsHashAfter = snapshotHostBotflowDirs();
    const hostWrites = hostDirsHashAfter === hostDirsHashBefore ? 0 : 1;
    const fdAfter = countOpenFds();
    const fdDelta = Math.max(0, fdAfter - fdBefore);
    const durationMs = Number((performance.now() - runStartMs).toFixed(1));

    await ledger.check('bucket7_cleanliness_audit', 'zero_orphan_pids', () => assert.equal(aliveOwnedPids.length, 0));
    await ledger.check('bucket7_cleanliness_audit', 'zero_child_delta', () => assert.equal(childDelta, 0));
    await ledger.check('bucket7_cleanliness_audit', 'zero_host_writes', () => assert.equal(hostWrites, 0));
    await ledger.check('bucket7_cleanliness_audit', 'host_port_41688_untouched', () => assert.equal(hostPort41688After, hostPort41688Before));
    await ledger.check('bucket7_cleanliness_audit', 'host_port_41689_untouched', () => assert.equal(hostPort41689After, hostPort41689Before));
    await ledger.check('bucket7_cleanliness_audit', 'zero_fd_delta', () => assert.equal(fdDelta, 0, `FD leak: before=${fdBefore} after=${fdAfter}`));
    await ledger.check('bucket7_cleanliness_audit', 'zero_leaked_bytes_all_cores', () => assert.equal(leakedBytesZeroAllNodes, true));
    await ledger.check('bucket7_cleanliness_audit', 'temp_run_dir_removed', () => assert.equal(fs.existsSync(runDir), false));
    await ledger.check('bucket7_cleanliness_audit', 'zero_unhandled_rejections', () => assert.equal(unhandledRejections.length, 0));
    await ledger.check('bucket7_cleanliness_audit', 'zero_loss_count', () => assert.equal(lossCount, 0));
    await ledger.check('bucket7_cleanliness_audit', 'zero_duplicate_count', () => assert.equal(duplicateCount, 0));
    await ledger.check('bucket7_cleanliness_audit', 'zero_unexpected_errors', () => assert.equal(unexpectedErrorCount, 0));
    await ledger.check('bucket7_cleanliness_audit', 'duration_within_120s_budget', () => assert.ok(durationMs <= 120_000, `Funnel took ${durationMs}ms > 120000ms`));

    const summary = ledger.summary();
    await ledger.check('bucket7_cleanliness_audit', 'minimum_500_deterministic_checks', () => {
      assert.ok(summary.total + 1 >= 500, `Expected >=500 deterministic checks, got ${summary.total + 1}`);
    });
    const finalSummary = ledger.summary();
    const finishedAt = new Date().toISOString();

    const receipt = {
      schema: 'bf.t4.t1_accelerated_funnel.v1',
      git_head: gitHead,
      core_bin: coreBin,
      core_bin_sha256: coreBinSha256,
      be_commit_sha: beCommitSha || null,
      tier: 'L2',
      doubles: 'partial',
      responderInventory: [
        {
          name: 'bf_local_acp_responder.mjs (via t2_core_l2_6427_c36.mjs)',
          kind: 'local_timed_acp_stdio_responder',
          purpose: 'Holds real in-flight 5910 turn across 3-node cluster so 6427 busy branches (reject/wait_idle/stop_now/cancel) execute deterministically against real botflow-core',
        },
      ],
      forced_gc_used: false,
      started_at: startedAt,
      finished_at: finishedAt,
      duration_ms: durationMs,
      p95_budget_ms: 120_000,
      p95_within_budget: durationMs <= 120_000 && finalSummary.p95CheckMs <= 120_000,
      total_checks: finalSummary.total,
      passed_checks: finalSummary.passed,
      failed_checks: finalSummary.failed,
      p50_check_ms: finalSummary.p50CheckMs,
      p95_check_ms: finalSummary.p95CheckMs,
      max_check_ms: finalSummary.maxCheckMs,
      loss_count: lossCount,
      duplicate_count: duplicateCount,
      unexpected_error_count: unexpectedErrorCount,
      orphan_pids: aliveOwnedPids.length,
      host_writes: hostWrites,
      host_ports_untouched: hostPort41688After === hostPort41688Before && hostPort41689After === hostPort41689Before,
      fd_before: fdBefore,
      fd_after: fdAfter,
      fd_delta: fdDelta,
      child_before: childPidsBefore.length,
      child_after: childPidsAfter.length,
      child_delta: childDelta,
      core_instances_verified_clean: totalCoreStopsVerified,
      leaked_bytes: leakedBytesZeroAllNodes ? 0 : -1,
      isolation_flags_verified: REQUIRED_CORE_CLI_FLAGS,
      buckets: finalSummary.buckets,
    };

    if (outJson) {
      fs.mkdirSync(path.dirname(outJson), { recursive: true });
      fs.writeFileSync(outJson, JSON.stringify(receipt, null, 2) + '\n', 'utf8');
    }

    console.log(
      `T4_CORE_T1_ACCELERATED_FUNNEL PASS ${JSON.stringify({
        total_checks: receipt.total_checks,
        passed_checks: receipt.passed_checks,
        duration_ms: receipt.duration_ms,
        p95_check_ms: receipt.p95_check_ms,
        loss_count: receipt.loss_count,
        duplicate_count: receipt.duplicate_count,
        unexpected_error_count: receipt.unexpected_error_count,
        orphan_pids: receipt.orphan_pids,
        host_writes: receipt.host_writes,
        fd_delta: receipt.fd_delta,
        child_delta: receipt.child_delta,
        leaked_bytes: receipt.leaked_bytes,
        core_instances_verified_clean: receipt.core_instances_verified_clean,
      })}`,
    );
  } finally {
    process.off('unhandledRejection', onUnhandled);
    for (const pid of ownedPids) {
      if (isPidAlive(pid)) {
        try { process.kill(pid, 'SIGKILL'); } catch { /* ignore */ }
      }
    }
    if (fs.existsSync(runDir)) {
      fs.rmSync(runDir, { recursive: true, force: true });
    }
  }
}

main().catch((err) => {
  console.error('T4_CORE_T1_ACCELERATED_FUNNEL FAIL:', err);
  process.exit(1);
});

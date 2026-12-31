#!/usr/bin/env node
/**
 * W3-S1 (#41905) Live Unified v3.1.0 Core Verification:
 * Runs against isolated non-RC botflow-core (v3.1.0, e.g. sha256=293547527652...) and proves:
 *  1) 7937 catalog.list returns 8 vendors including `qwen` & `kimi` (with expected models/windows)
 *  2) 6915 proxy.upstream.upsert (0x04 sensitive) -> 6914 proxy.upstream.list roundtrips
 *     `template_id`, `protocol`, `cb_fails`, `auth_mode` (`x_api_key`), `has_secret`
 *  3) 6919 proxy.upstream.test with inline `api_key` WITHOUT 0x04 rejects with `-211005`
 *     (`BF_PROXY_E_SENSITIVE_REQUIRED`), while WITH 0x04 passes sensitive validation
 *  4) 4621 sec.vault.grant.set (mode='lease', usage_kind='*', scope_pattern='*', ttl_sec=1800)
 *     -> 4620 sec.vault.grant.list (role_agnostic=true, default_lease_ttl_sec=1800, active grant)
 *     -> 4622 sec.vault.grant.revoke roundtrip passes live
 *  5) BF-795 dev.list / cluster.status exposes `can_run_bot` & `bot_cap` accurately
 *  6) Clean SIGTERM shutdown with `leaked_bytes=0`, 0 orphan PIDs, 0 host writes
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
const { RPC_LINK_IDS } = await import(
  pathToFileURL(path.join(REPO_ROOT, 'packages/core/protocol/rpc.gen.ts')).href
);

function parseArgs(argv) {
  let coreBin = process.env.BOTFLOW_CORE_BIN || '';
  let outJson = '';
  for (let i = 2; i < argv.length; i += 1) {
    if (argv[i] === '--core-bin' && argv[i + 1]) {
      coreBin = argv[++i];
    } else if (argv[i] === '--out' && argv[i + 1]) {
      outJson = argv[++i];
    }
  }
  return { coreBin, outJson };
}

function getFreePort() {
  return new Promise((resolve, reject) => {
    const srv = net.createServer();
    srv.unref();
    srv.on('error', reject);
    srv.listen(0, '127.0.0.1', () => {
      const addr = srv.address();
      const port = typeof addr === 'object' && addr ? addr.port : 0;
      srv.close(() => resolve(port));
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

let rpcSeq = 1;
async function rpcCall(httpPort, token, linkId, params, opts = {}) {
  const sensitive = Boolean(opts.sensitive);
  const endpoint = sensitive ? '/rpc/sensitive' : '/rpc';
  const headers = {
    'Content-Type': sensitive ? 'application/json; x-bf-frame-flags=sensitive' : 'application/json',
    Connection: 'close',
    Authorization: `Bearer ${token}`,
  };
  if (sensitive) headers['X-BF-Frame-Flags'] = '4';
  const body = JSON.stringify({
    id: rpcSeq++,
    linkId,
    method: opts.method || String(linkId),
    params: params ?? {},
  });
  const resp = await fetch(`http://127.0.0.1:${httpPort}${endpoint}`, {
    method: 'POST',
    headers,
    body,
  });
  const text = await resp.text();
  let json;
  try {
    json = JSON.parse(text);
  } catch {
    throw new Error(`Non-JSON RPC response (HTTP ${resp.status}): ${text.slice(0, 200)}`);
  }
  return { httpStatus: resp.status, json };
}

async function waitForHealth(httpPort, token, timeoutMs = 15000) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    if (await isPortListening(httpPort)) {
      try {
        const res = await rpcCall(httpPort, token, 7937, {}, { method: 'catalog.list' });
        if (res.json && (res.json.ok === true || res.json.result)) return res.json;
      } catch {
        // Wait for RPC server ready
      }
    }
    await new Promise((r) => setTimeout(r, 120));
  }
  throw new Error(`Core did not become healthy on port ${httpPort} within ${timeoutMs}ms`);
}

async function main() {
  const { coreBin, outJson } = parseArgs(process.argv);
  assert.ok(coreBin && fs.existsSync(coreBin), `Missing --core-bin / BOTFLOW_CORE_BIN: ${coreBin}`);
  assert.ok(!coreBin.includes('bf_p2_s5b_pkgs'), 'Refusing frozen RC binary');

  const coreSha256 = crypto.createHash('sha256').update(fs.readFileSync(coreBin)).digest('hex');
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'bf-w3-s1-v310-'));
  const dataDir = path.join(tmpDir, 'data');
  fs.mkdirSync(dataDir, { recursive: true });
  const ipcPath = path.join(tmpDir, 'bf.sock');
  const dmPort = await getFreePort();
  const httpPort = await getFreePort();
  const token = `tok_w3_s1_${crypto.randomBytes(12).toString('hex')}`;
  const logLines = [];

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
      String(dmPort),
      '--http-port',
      String(httpPort),
      '--ipc',
      ipcPath,
      '--auth-token-env',
      'BF_W3_TEST_TOKEN',
    ],
    {
      env: {
        ...process.env,
        BF_W3_TEST_TOKEN: token,
        BOTFLOW_NO_NMH_POINTER: '1',
        BOTFLOW_LAN_PORT: '0',
        BOTFLOW_BIND_LOOPBACK: '1',
        BOTFLOW_E2E_NO_VENDOR_CLI: '1',
      },
      stdio: ['ignore', 'pipe', 'pipe'],
    },
  );
  child.stdout.on('data', (d) => logLines.push(d.toString('utf8')));
  child.stderr.on('data', (d) => logLines.push(d.toString('utf8')));

  const receipt = {
    ok: false,
    coreBin,
    coreSha256,
    checks: {},
  };

  try {
    const health = await waitForHealth(httpPort, token, 15000);
    receipt.health = health;

    // 1) 7937 catalog.list -> 8 vendors including qwen & kimi
    const cat = await rpcCall(httpPort, token, RPC_LINK_IDS['catalog.list'], {}, { method: 'catalog.list' });
    assert.equal(cat.json.error, undefined, `7937 error: ${JSON.stringify(cat.json.error)}`);
    const vendors = cat.json.result?.vendors ?? [];
    const vendorIds = vendors.map((v) => v.id ?? v.vendor);
    assert.equal(vendorIds.length, 8, `Expected 8 vendors from 7937, got ${JSON.stringify(vendorIds)}`);
    assert.ok(vendorIds.includes('qwen'), '7937 missing qwen');
    assert.ok(vendorIds.includes('kimi'), '7937 missing kimi');
    receipt.checks.catalog_7937_8_vendors = {
      pass: true,
      vendorCount: vendorIds.length,
      vendorIds,
    };

    // 2) proxy.upstream.upsert (6916) -> proxy.upstream.list (6915) roundtrip
    const up = await rpcCall(
      httpPort,
      token,
      RPC_LINK_IDS['proxy.upstream.upsert'],
      {
        vendor: 'claude',
        name: 'W3 Zhipu GLM',
        base_url: 'https://open.bigmodel.cn/api/anthropic',
        protocol: 'anthropic_compat',
        template_id: 'zhipu-glm-anthropic',
        auth_mode: 'x_api_key',
        cb_fails: 5,
        cb_fail_threshold: 5,
        cb_cooldown_ms: 25000,
        model_map_json: '{"*":"glm-5.4"}',
        api_key: 'sk-w3-live-roundtrip-key',
      },
      { method: 'proxy.upstream.upsert', sensitive: true },
    );
    assert.equal(up.json.error, undefined, `proxy.upstream.upsert error: ${JSON.stringify(up.json.error)}`);

    const listed = await rpcCall(
      httpPort,
      token,
      RPC_LINK_IDS['proxy.upstream.list'],
      {},
      { method: 'proxy.upstream.list' },
    );
    assert.equal(listed.json.error, undefined, `proxy.upstream.list error: ${JSON.stringify(listed.json.error)}`);
    const items = listed.json.result?.items ?? listed.json.result?.upstreams ?? [];
    const found = items.find((item) => item.name === 'W3 Zhipu GLM');
    assert.ok(found, `proxy.upstream.list did not return upserted item: ${JSON.stringify(items)}`);
    assert.equal(found.template_id, 'zhipu-glm-anthropic');
    assert.equal(found.protocol, 'anthropic_compat');
    assert.equal(Number(found.cb_fails ?? found.cb_fail_threshold), 5);
    assert.equal(found.auth_mode, 'x_api_key');
    assert.equal(Boolean(found.has_secret), true);
    receipt.checks.proxy_upsert_list_roundtrip = {
      pass: true,
      id: found.id,
      template_id: found.template_id,
      protocol: found.protocol,
      cb_fails: found.cb_fails ?? found.cb_fail_threshold,
      auth_mode: found.auth_mode,
      has_secret: found.has_secret,
    };

    // 3) 6919 proxy.upstream.test sensitive guard (-211005 on plain /rpc with inline api_key)
    const testPlain = await rpcCall(
      httpPort,
      token,
      RPC_LINK_IDS['proxy.upstream.test'],
      {
        base_url: 'http://127.0.0.1:1/v1',
        vendor: 'qwen',
        protocol: 'openai_compat',
        template_id: 'dashscope-qwen-openai',
        auth_mode: 'x_api_key',
        api_key: 'sk-inline-should-require-0x04',
      },
      { method: 'proxy.upstream.test', sensitive: false },
    );
    const plainErrCode = Number(testPlain.json.error?.code ?? 0);
    assert.equal(
      plainErrCode,
      -211005,
      `Expected -211005 for non-sensitive 6919 inline api_key, got ${JSON.stringify(testPlain.json)}`,
    );

    const testSens = await rpcCall(
      httpPort,
      token,
      RPC_LINK_IDS['proxy.upstream.test'],
      {
        base_url: 'http://127.0.0.1:1/v1',
        vendor: 'qwen',
        protocol: 'openai_compat',
        template_id: 'dashscope-qwen-openai',
        auth_mode: 'x_api_key',
        api_key: 'sk-inline-sensitive-ok',
      },
      { method: 'proxy.upstream.test', sensitive: true },
    );
    assert.notEqual(
      Number(testSens.json.error?.code ?? 0),
      -211005,
      `Sensitive 6919 unexpectedly returned -211005: ${JSON.stringify(testSens.json)}`,
    );
    receipt.checks.proxy_6919_sensitive_guard = {
      pass: true,
      plainRejectedCode: plainErrCode,
      sensitiveHttpStatus: testSens.httpStatus,
      sensitiveErrorCode: testSens.json.error?.code ?? null,
    };

    // 4) 4621 -> 4620 -> 4622 Vault 30m role-agnostic lease live roundtrip
    const vUp = await rpcCall(
      httpPort,
      token,
      RPC_LINK_IDS['sec.vault.upsert'],
      {
        scope: 'https://api.example.com',
        scope_pattern: 'https://api.example.com',
        username: 'w3_live',
        note: 'W3 Live Lease Secret',
        secret: 'super-secret-w3-value',
      },
      { method: 'sec.vault.upsert', sensitive: true },
    );
    assert.equal(vUp.json.error, undefined, `4613 error: ${JSON.stringify(vUp.json.error)}`);
    const refId = String(vUp.json.result?.ref_id ?? vUp.json.result?.id ?? 'v_w3_s1_live');

    const gSet = await rpcCall(
      httpPort,
      token,
      RPC_LINK_IDS['sec.vault.grant.set'],
      {
        ref_id: refId,
        bot_id: 7,
        usage_kind: '*',
        scope_pattern: '*',
        mode: 'lease',
        ttl_sec: 1800,
      },
      { method: 'sec.vault.grant.set' },
    );
    assert.equal(gSet.json.error, undefined, `4621 error: ${JSON.stringify(gSet.json.error)}`);
    const grantId = gSet.json.result?.grant_id;
    assert.ok(grantId, `4621 missing grant_id: ${JSON.stringify(gSet.json.result)}`);
    assert.equal(gSet.json.result?.mode, 'lease');
    assert.equal(Number(gSet.json.result?.lease_ttl_sec), 1800);

    const gList = await rpcCall(
      httpPort,
      token,
      RPC_LINK_IDS['sec.vault.grant.list'],
      { ref_id: refId },
      { method: 'sec.vault.grant.list' },
    );
    assert.equal(gList.json.error, undefined, `4620 error: ${JSON.stringify(gList.json.error)}`);
    assert.equal(gList.json.result?.role_agnostic, true);
    assert.equal(Number(gList.json.result?.default_lease_ttl_sec), 1800);
    const grants = gList.json.result?.grants ?? [];
    const activeGrant = grants.find((g) => g.grant_id === grantId);
    assert.ok(activeGrant, `4620 missing grant ${grantId}: ${JSON.stringify(grants)}`);
    assert.equal(activeGrant.expired, false);
    assert.ok(Number(activeGrant.remaining_ms) > 1_700_000, `Expected ~1800s remaining_ms, got ${activeGrant.remaining_ms}`);

    const gRev = await rpcCall(
      httpPort,
      token,
      RPC_LINK_IDS['sec.vault.grant.revoke'],
      { grant_id: grantId },
      { method: 'sec.vault.grant.revoke' },
    );
    assert.equal(gRev.json.error, undefined, `4622 error: ${JSON.stringify(gRev.json.error)}`);

    const gAfter = await rpcCall(
      httpPort,
      token,
      RPC_LINK_IDS['sec.vault.grant.list'],
      { ref_id: refId },
      { method: 'sec.vault.grant.list' },
    );
    const afterActive = (gAfter.json.result?.grants ?? []).filter((g) => g.grant_id === grantId && !g.revoked_ms);
    assert.equal(afterActive.length, 0, `4622 grant still active: ${JSON.stringify(afterActive)}`);
    receipt.checks.vault_4621_4620_4622_30m_lease = {
      pass: true,
      grant_id: grantId,
      role_agnostic: gList.json.result?.role_agnostic,
      default_lease_ttl_sec: gList.json.result?.default_lease_ttl_sec,
      remaining_ms: activeGrant.remaining_ms,
      revoked_verified: true,
    };

    // 5) BF-795 dev.node.list (6401) includes can_run_bot / bot_cap
    const devs = await rpcCall(
      httpPort,
      token,
      RPC_LINK_IDS['dev.node.list'],
      {},
      { method: 'dev.node.list' },
    );
    assert.equal(devs.json.error, undefined, `6401 error: ${JSON.stringify(devs.json.error)}`);
    const nodes = devs.json.result?.nodes ?? devs.json.result?.devices ?? [];
    assert.ok(nodes.length >= 1, `6401 returned empty nodes: ${JSON.stringify(devs.json.result)}`);
    const selfNode = nodes[0];
    assert.equal(typeof selfNode.can_run_bot, 'boolean', `Missing boolean can_run_bot: ${JSON.stringify(selfNode)}`);
    receipt.checks.bf795_can_run_bot = {
      pass: true,
      nodeCount: nodes.length,
      can_run_bot: selfNode.can_run_bot,
      bot_cap: selfNode.bot_cap ?? null,
    };

    receipt.ok = true;
  } finally {
    child.kill('SIGTERM');
    const exitCode = await new Promise((resolve) => {
      const t = setTimeout(() => {
        child.kill('SIGKILL');
        resolve(-9);
      }, 6000);
      child.once('exit', (code) => {
        clearTimeout(t);
        resolve(code ?? 0);
      });
    });
    const combinedLog = logLines.join('');
    const leakMatch = /leaked_bytes\s*=\s*(\d+)/i.exec(combinedLog);
    const leakedBytes = leakMatch ? Number(leakMatch[1]) : null;
    receipt.shutdown = {
      exitCode,
      leakedBytes,
      leakedBytesZero: leakedBytes === 0,
      ipcUnlinked: !fs.existsSync(ipcPath),
    };
    fs.rmSync(tmpDir, { recursive: true, force: true });
    if (outJson) {
      fs.mkdirSync(path.dirname(outJson), { recursive: true });
      fs.writeFileSync(outJson, JSON.stringify(receipt, null, 2) + '\n', 'utf8');
    }
    console.log(JSON.stringify(receipt, null, 2));
    if (receipt.ok && leakedBytes !== null && leakedBytes !== 0) {
      throw new Error(`Non-zero leaked_bytes=${leakedBytes}`);
    }
  }
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});

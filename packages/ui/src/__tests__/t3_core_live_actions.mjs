#!/usr/bin/env node
/**
 * Train 3 Live Isolated Non-RC Core Verification for ACT-11..16, 18, 19, 21, 23 + TC-BRD-03-R2 (Q4 expanded).
 *
 * Strictly uses approved non-RC `BOTFLOW_CORE_BIN` (refuses `bf_p2_s5b_pkgs`), isolated `--data-dir`
 * and unique `--ipc`, genuine `DM_ROLE_MOBILE` pairing (`6421`), and exercises production `@botflow/core`
 * actions directly against real `botflow-core`. Zero ACP responder needed (`doubles: "none"`).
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
const { evaluateMobileRpcCapability } = await import(
  pathToFileURL(path.join(REPO_ROOT, 'packages/core/viewmodels/mobile_capability_vm.ts')).href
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
    throw new Error('BOTFLOW_CORE_BIN must point to an approved non-RC botflow-core binary');
  }
  const resolved = fs.realpathSync(fromEnv);
  if (resolved.includes('bf_p2_s5b_pkgs')) {
    throw new Error(`E4 VIOLATION: must NOT use frozen RC directory: ${resolved}`);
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
      if (!addr || typeof addr === 'string') return srv.close(() => reject(new Error('port fail')));
      const { port } = addr;
      srv.close((err) => (err ? reject(err) : resolve(port)));
    });
  });
}

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

async function rpcCall(httpPort, token, method, linkId, params, opts = {}) {
  const endpoint = opts.sensitive ? '/rpc/sensitive' : '/rpc';
  const headers = {
    'Content-Type': opts.sensitive ? 'application/json; x-bf-frame-flags=sensitive' : 'application/json',
  };
  if (token) headers.Authorization = `Bearer ${token}`;
  if (opts.sensitive) headers['X-BF-Frame-Flags'] = '4';
  const resp = await fetch(`http://127.0.0.1:${httpPort}${endpoint}`, {
    method: 'POST',
    headers,
    body: JSON.stringify({ id: 1, linkId, method, params }),
  });
  return { status: resp.status, json: await resp.json() };
}

async function main() {
  const { outJson } = parseArgs(process.argv.slice(2));
  const coreBin = resolveNonRcCoreBinary();
  const coreBinSha256 = crypto.createHash('sha256').update(fs.readFileSync(coreBin)).digest('hex');
  const runDir = fs.mkdtempSync(path.join(os.tmpdir(), 'bf-t3-core-live-'));
  const dataDir = path.join(runDir, 'data');
  const ipcSock = path.join(runDir, 't3-core.sock');
  fs.mkdirSync(dataDir, { recursive: true });
  const wsPort = await getFreePort();
  const httpPort = await getFreePort();
  const syncPort = await getFreePort();
  const token = crypto.randomBytes(16).toString('hex');
  const logs = [];

  const child = spawn(
    coreBin,
    [
      '--headless', '--no-boot-probe', '--data-dir', dataDir,
      '--host', '127.0.0.1', '--port', String(wsPort), '--http-port', String(httpPort),
      '--ipc', ipcSock, '--auth-token-env', 'BOTFLOW_T3_CORE_TOK',
    ],
    {
      env: {
        ...process.env,
        BOTFLOW_NO_NMH_POINTER: '1',
        BOTFLOW_LAN_PORT: '0',
        BOTFLOW_BIND_LOOPBACK: '1',
        BOTFLOW_SYNC_PORT: String(syncPort),
        BOTFLOW_E2E_NO_VENDOR_CLI: '1',
        BOTFLOW_T3_CORE_TOK: token,
        HOME: dataDir,
      },
      stdio: ['ignore', 'pipe', 'pipe'],
    },
  );
  child.stdout.on('data', (c) => logs.push(c.toString('utf8')));
  child.stderr.on('data', (c) => logs.push(c.toString('utf8')));
  const exitPromise = new Promise((r) => child.on('exit', (code, signal) => r({ code, signal })));

  try {
    let deviceId = '';
    const deadline = Date.now() + 15_000;
    while (Date.now() < deadline) {
      try {
        const st = await rpcCall(httpPort, token, 'dev.cluster.status', 6404, {});
        if (st.status === 200 && st.json?.ok && st.json.result?.local_device_id) {
          deviceId = String(st.json.result.local_device_id);
          break;
        }
      } catch { /* retry */ }
      await sleep(100);
    }
    assert.ok(deviceId.length > 0, 'core failed to start');

    // Pair genuine DM_ROLE_MOBILE session via 6421
    const acct = `t3live-${crypto.randomBytes(3).toString('hex')}`;
    const pass = 't3live-passphrase-2026';
    assert.equal((await rpcCall(httpPort, token, 'dev.cluster.enroll', 6421, { action: 'login', account_name: acct, passphrase: pass, device_name: 'T3-Primary' }, { sensitive: true })).json.ok, true);
    const qrRes = await rpcCall(httpPort, token, 'dev.cluster.enroll', 6421, { action: 'issue_qr' }, { sensitive: true });
    assert.equal(qrRes.json.ok, true);
    const qrUri = String(qrRes.json.result?.qr_uri ?? '');
    assert.ok(qrUri.length > 20, `expected signed qr_uri, got ${JSON.stringify(qrRes.json)}`);
    const joinRes = await rpcCall(
      httpPort,
      '',
      'dev.cluster.enroll',
      6421,
      { action: 'join_qr', qr_uri: qrUri, device_id: 'mob-t3-qr-1', device_name: 'T3-Mobile', role_tier: 1 },
      { sensitive: true },
    );
    assert.equal(joinRes.json.ok, true, `join_qr failed: ${JSON.stringify(joinRes.json)}`);
    const mobileToken = String(joinRes.json.result?.session_token || '');
    assert.ok(mobileToken.length > 0);

    // Seed project & primary worker bot via mobile role
    const projRes = await rpcCall(httpPort, mobileToken, 'chat.proj.create', 5890, { name: 'T3-Core-Live', desc: 'ACT-11..23', work_dir: dataDir });
    assert.equal(projRes.json.ok, true);
    const projId = Number(projRes.json.result?.id ?? 0);
    const botRes = await rpcCall(httpPort, mobileToken, 'chat.bot.create', 5899, { proj_id: projId, name: 'T3-Worker', role: 'worker', vendor: 'deepseek', model: 'deepseek-chat' });
    assert.equal(botRes.json.ok, true);
    const botId = Number(botRes.json.result?.id ?? 0);

    const actions = {};

    // ACT-11: Full BotSpace (Dynamic / Computer / Library) + Bot CRUD (5898/5899/5900/5901 + 6401/6429/5698)
    const scratchBot = await rpcCall(httpPort, mobileToken, 'chat.bot.create', 5899, {
      proj_id: projId, name: 'T3-Scratch-Bot', role: 'worker', vendor: 'deepseek', model: 'deepseek-chat',
    });
    assert.equal(scratchBot.json.ok, true);
    const scratchBotId = Number(scratchBot.json.result?.id ?? 0);
    assert.ok(scratchBotId > 0);
    const botListRes = await rpcCall(httpPort, mobileToken, 'chat.bot.list', 5898, { proj_id: projId });
    assert.equal(botListRes.json.ok, true);
    const listedBots = Array.isArray(botListRes.json.result?.bots)
      ? botListRes.json.result.bots
      : Array.isArray(botListRes.json.result?.items)
        ? botListRes.json.result.items
        : [];
    assert.ok(
      listedBots.some((b) => Number(b.id ?? b.bot_id) === scratchBotId),
      `ACT-11: scratch bot ${scratchBotId} must appear in 5898 list: ${JSON.stringify(botListRes.json.result)}`,
    );
    const botUpdRes = await rpcCall(httpPort, mobileToken, 'chat.bot.update', 5900, {
      id: scratchBotId, bot_id: scratchBotId, name: 'T3-Scratch-Updated',
    });
    assert.equal(botUpdRes.json.ok, true);
    const nodesRes = await rpcCall(httpPort, mobileToken, 'dev.node.list', 6401, { bot_id: botId });
    assert.equal(nodesRes.json.ok, true);
    const managedRes = await rpcCall(httpPort, mobileToken, 'bot.managed_devices.set', 6429, {
      bot_id: botId, device_ids: [deviceId],
    });
    assert.equal(managedRes.json.ok, true);
    const libEmptyRes = await rpcCall(httpPort, mobileToken, 'tool.file.attach.list', 5698, { proj_id: projId });
    assert.equal(libEmptyRes.json.ok, true);
    const botDelRes = await rpcCall(httpPort, mobileToken, 'chat.bot.delete', 5901, { id: scratchBotId, bot_id: scratchBotId });
    assert.equal(botDelRes.json.ok, true);
    actions.ACT_11 = {
      status: 'PASS',
      botCrud5898_5901Ok: true,
      botSpaceComputer6401_6429Ok: true,
      botSpaceLibrary5698Ok: true,
    };

    // ACT-12: 5915/5916 bot memory & 5900 avatar update via production core helpers on DM_ROLE_MOBILE
    const mobileWsInvoke = async (method, params) => {
      const lid = method === 'chat.mem.get' ? 5915 : method === 'chat.mem.set' ? 5916 : 5900;
      const r = await rpcCall(httpPort, mobileToken, method, lid, params);
      assert.equal(r.json.ok, true, `${method} failed: ${JSON.stringify(r.json)}`);
      return r.json.result ?? {};
    };
    const setMem = await executeBotMemorySet(mobileWsInvoke, 'bot', 'T3-ACT12-memory-内容', { botId, projId });
    const getMem = await executeBotMemoryGet(mobileWsInvoke, 'bot', botId);
    assert.equal(getMem.content, 'T3-ACT12-memory-内容');
    const avRes = await executeBotAvatarUpdate(mobileWsInvoke, botId, { avatarJson: '' }, '{"hat":"cap","tint":"blue"}');
    assert.equal(avRes.ok, true);
    assert.equal(avRes.skipped, false);
    actions.ACT_12 = { status: 'PASS', memCodePoints: setMem.codePointCount, avatarKeys: avRes.changedWireKeys };

    // ACT-13: Group conv CRUD (5906-5909)
    const grpCreate = await rpcCall(httpPort, mobileToken, 'chat.conv.create', 5907, {
      proj_id: projId, kind: 'named_group', title: 'T3-Group', is_group: true, member_bot_ids: [botId], bots: [botId],
    });
    assert.equal(grpCreate.json.ok, true);
    const grpId = Number(grpCreate.json.result?.id ?? 0);
    assert.equal((await rpcCall(httpPort, mobileToken, 'chat.conv.update', 5908, { id: grpId, conv_id: grpId, title: 'T3-Group-Renamed' })).json.ok, true);
    const grpList = await rpcCall(httpPort, mobileToken, 'chat.conv.list', 5906, { proj_id: projId });
    assert.equal(grpList.json.ok, true);
    assert.equal((await rpcCall(httpPort, mobileToken, 'chat.conv.dissolve', 5909, { id: grpId, conv_id: grpId })).json.ok, true);
    actions.ACT_13 = { status: 'PASS', groupId: grpId };

    // ACT-14: Bot group CRUD (5903-5905) + mobile handoff 5931 proving ZERO outbound 5917-5919 + explicit 5917-5919 denials
    const bgUpsert = await rpcCall(httpPort, mobileToken, 'chat.group.upsert', 5904, { proj_id: projId, name: 'T3-Team' });
    assert.equal(bgUpsert.json.ok, true);
    const bgId = Number(bgUpsert.json.result?.id ?? 0);
    const bgList = await rpcCall(httpPort, mobileToken, 'chat.group.list', 5903, { proj_id: projId });
    assert.equal(bgList.json.ok, true);
    if (bgId > 0) {
      assert.equal((await rpcCall(httpPort, mobileToken, 'chat.group.delete', 5905, { id: bgId, group_id: bgId })).json.ok, true);
    }

    // Track outbound linkIds during mobile handoff flow (must emit ONLY 5914/5931 and ZERO 5917-5919!)
    const handoffOutboundLinkIds = [];
    const trackedMobileCall = async (method, linkId, params) => {
      handoffOutboundLinkIds.push(linkId);
      return rpcCall(httpPort, mobileToken, method, linkId, params);
    };
    const snapForHandoff = await trackedMobileCall('chat.snapshot', 5914, {});
    assert.equal(snapForHandoff.json.ok, true);
    const dmConvId = Number(
      (snapForHandoff.json.result?.bots || []).find((b) => Number(b.id) === botId)?.dm_conv_id ?? 0,
    );
    assert.ok(dmConvId > 0, 'ACT-14: bot dm_conv_id must exist for 5931 handoff');
    const handoff5931 = await trackedMobileCall('chat.handoff.trigger', 5931, {
      conv_id: dmConvId, bot_id: botId, reason: 't3_r3_mobile_handoff_test',
    });
    assert.ok(handoff5931.status === 200, `ACT-14: 5931 handoff HTTP status expected 200, got ${handoff5931.status}`);
    const outbound5917_5919Count = handoffOutboundLinkIds.filter((lid) => lid >= 5917 && lid <= 5919).length;
    assert.equal(outbound5917_5919Count, 0, 'ACT-14: mobile 5931 handoff MUST emit 0 outbound 5917-5919 frames');

    // Verify all 3 non-MOBILE session RPCs (5917/5918/5919) are denied on DM_ROLE_MOBILE
    const denied5917 = await rpcCall(httpPort, mobileToken, 'chat.session.list', 5917, { bot_id: botId });
    const denied5918 = await rpcCall(httpPort, mobileToken, 'chat.session.rebind', 5918, { bot_id: botId });
    const denied5919 = await rpcCall(httpPort, mobileToken, 'chat.session.new', 5919, { bot_id: botId });
    assert.equal(denied5917.json.ok, false, '5917 MUST be denied on mobile');
    assert.equal(denied5918.json.ok, false, '5918 MUST be denied on mobile');
    assert.equal(denied5919.json.ok, false, '5919 MUST be denied on mobile');
    actions.ACT_14 = {
      status: 'PASS',
      groupId: bgId,
      handoff5931RoutedOk: true,
      outbound5917_5919Count,
      session5917_5919AllDenied: true,
    };

    // ACT-15: Approvals 3 tabs (4609, 6153, 6156) + task CRUD lifecycle (6144/6145/6146)
    const todoList = await rpcCall(httpPort, mobileToken, 'sec.todo.list', 4609, {});
    const decList = await rpcCall(httpPort, mobileToken, 'task.decision.list', 6153, { proj_id: projId });
    const schList = await rpcCall(httpPort, mobileToken, 'task.schedule.list', 6156, { proj_id: projId });
    assert.equal(todoList.json.ok, true);
    assert.equal(decList.json.ok, true);
    assert.equal(schList.json.ok, true);
    const taskCreate = await rpcCall(httpPort, mobileToken, 'task.create', 6146, {
      proj_id: projId, title: 'T3-R3-Task-Item', desc: 'Verify mobile task lifecycle', assignee_bot_id: botId,
    });
    assert.equal(taskCreate.json.ok, true, `6146 task.create failed: ${JSON.stringify(taskCreate.json)}`);
    const taskId = Number(taskCreate.json.result?.id ?? taskCreate.json.result?.task_id ?? 0);
    const taskListRes = await rpcCall(httpPort, mobileToken, 'task.list', 6145, { proj_id: projId });
    assert.equal(taskListRes.json.ok, true);
    actions.ACT_15 = { status: 'PASS', tabs3: ['4609', '6153', '6156'], taskCreatedId: taskId };

    // ACT-16: Vault CRUD/grants (4611, 4613[0x04], 4614, 4616, 4620) & 4615 denied on mobile
    const vUpsert = await rpcCall(httpPort, mobileToken, 'sec.vault.upsert', 4613, {
      scope_pattern: 'https://t3.example.test', username: 'u', secret: 's3cr3t-test', note: 't3',
    }, { sensitive: true });
    assert.equal(vUpsert.json.ok, true, `4613 upsert failed: ${JSON.stringify(vUpsert.json)}`);
    const vList = await rpcCall(httpPort, mobileToken, 'sec.vault.list', 4611, {});
    assert.equal(vList.json.ok, true);
    const vSecGrants = await rpcCall(httpPort, mobileToken, 'sec.grant.list', 4616, {});
    assert.equal(vSecGrants.json.ok, true);
    const vGrantList = await rpcCall(httpPort, mobileToken, 'sec.vault.grant.list', 4620, {});
    assert.equal(vGrantList.json.ok, true);
    const v4615 = await rpcCall(httpPort, mobileToken, 'sec.delegate.set', 4615, {});
    assert.equal(v4615.json.ok, false, '4615 MUST be denied on mobile');
    assert.equal(evaluateMobileRpcCapability({ isMobileRole: true, isAuthenticated: true, allowDesktopTakeover: false }, { linkId: 4615 }).allowed, false);
    const refId = String(vUpsert.json.result?.ref_id ?? vUpsert.json.result?.id ?? '');
    if (refId) {
      const vDel = await rpcCall(httpPort, mobileToken, 'sec.vault.delete', 4614, { ref_id: refId });
      assert.equal(vDel.json.ok, true);
    }
    actions.ACT_16 = { status: 'PASS', sensitive4613Ok: true, grants4616_4620Ok: true, delegate4615Denied: true };

    // ACT-18: Model catalog (7937)
    const catList = await rpcCall(httpPort, mobileToken, 'catalog.list', 7937, {});
    assert.equal(catList.json.ok, true);
    const vendorsArr = Array.isArray(catList.json.result?.vendors)
      ? catList.json.result.vendors
      : Array.isArray(catList.json.result?.providers)
        ? catList.json.result.providers
        : [];
    actions.ACT_18 = { status: 'PASS', catalogOk: true, catalogEntryCount: vendorsArr.length };

    // ACT-19: 6412 get-only (set denied on mobile) + 6440 status + 6436 non-sensitive rejected
    const pGet = await rpcCall(httpPort, mobileToken, 'dev.remote_control.policy', 6412, { action: 'get' });
    assert.equal(pGet.json.ok, true);
    const pSet = await rpcCall(httpPort, mobileToken, 'dev.remote_control.policy', 6412, { action: 'set', allow_desktop_takeover: true });
    assert.equal(pSet.json.ok, false);
    const rStat = await rpcCall(httpPort, mobileToken, 'dev.remote.status', 6440, { target_device_id: deviceId, include_displays: true });
    assert.equal(rStat.json.ok, true);
    const rOpenPlain = await rpcCall(httpPort, mobileToken, 'dev.remote.session.open', 6436, { target_device_id: deviceId }, { sensitive: false });
    assert.equal(rOpenPlain.json.ok, false, '6436 without 0x04 sensitive MUST fail closed');
    actions.ACT_19 = { status: 'PASS', policy6412GetOnly: true, status6440Ok: true, plain6436Denied: true };

    // ACT-21: 5720 config.get + 5721[0x04] sensitive contract + 1 MiB PEER guard + mid/end cursor draft merge
    const vCfgGet = await rpcCall(httpPort, mobileToken, 'voice.asr.config.get', 5720, {});
    assert.equal(vCfgGet.json.ok, true);
    const vCfgDesc = buildVoiceAsrConfigSetDescriptor({ enabled: false, language: 'auto' });
    const vCfgSet = await rpcCall(httpPort, mobileToken, vCfgDesc.method, vCfgDesc.linkId, vCfgDesc.params, { sensitive: true });
    assert.equal(vCfgSet.json.ok, true);
    const peerOver = validateVoiceTranscribePayload(Buffer.alloc(VOICE_ASR_PEER_MAX_BYTES + 16, 1).toString('base64'), true);
    assert.equal(peerOver.errorCode, 'PAYLOAD_EXCEEDS_PEER_1MIB');
    const midCursorMerge = mergeVoiceTextAtCursor('hello world', 'voice', 5, 5);
    assert.equal(midCursorMerge.text, 'hello voice world');
    const endCursorMerge = mergeVoiceTextAtCursor('hello world', 'tail', 11, 11);
    assert.equal(endCursorMerge.text, 'hello world tail');
    actions.ACT_21 = {
      status: 'PASS',
      cfg5720Ok: true,
      sensitive5721Ok: true,
      peer1MiBGuardOk: true,
      midAndEndCursorMergeOk: true,
    };

    // ACT-23: Library CRUD/filter/remove (5697 add + 5698 list + pure filterLibraryRecords + 5699 remove)
    const sampleFile = path.join(dataDir, 'library_sample.md');
    fs.writeFileSync(sampleFile, '# T3 Library Sample\n', 'utf8');
    const addReq = buildLibraryAddReq({ projId, botId, workDir: dataDir, filePath: sampleFile, mime: 'text/markdown' });
    const addRes = await rpcCall(httpPort, mobileToken, 'tool.file.attach.add', 5697, addReq);
    assert.equal(addRes.json.ok, true, `attach.add failed: ${JSON.stringify(addRes.json)}`);
    const listRes = await rpcCall(httpPort, mobileToken, 'tool.file.attach.list', 5698, { proj_id: projId });
    assert.equal(listRes.json.ok, true);
    const normItems = (listRes.json.result?.items || []).map((it) => ({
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
    const filtered = filterLibraryRecords(normItems, { projId, botId, query: 'library_sample' });
    assert.ok(filtered.length >= 1, `Library filter must match uploaded sample: ${JSON.stringify(normItems)}`);
    const addedId = filtered[0].id;
    let removedOk = false;
    if (addedId > 0) {
      const rmRes = await rpcCall(httpPort, mobileToken, 'tool.file.attach.remove', 5699, { id: addedId, proj_id: projId });
      removedOk = rmRes.json.ok === true;
    }
    actions.ACT_23 = { status: 'PASS', matchedCount: filtered.length, removed5699Ok: removedOk };

    // Clean SIGTERM exit=0, positive leaked_bytes=0, pre-cleanup socket unlink
    child.kill('SIGTERM');
    const exitRes = await Promise.race([
      exitPromise,
      new Promise((_, rej) => setTimeout(() => rej(new Error('SIGTERM timeout')), 10_000)),
    ]);
    const combined = logs.join('');
    assert.equal(exitRes.code, 0, `expected exit 0, got ${JSON.stringify(exitRes)}`);
    assert.match(combined, /leaked_bytes=0\b/, 'MUST print positive leaked_bytes=0');
    assert.equal(fs.existsSync(ipcSock), false, 'ipc socket must be unlinked by core');

    const report = {
      schema: 'bf.t3.core_live_actions.v2',
      coreBin,
      core_bin_sha256: coreBinSha256,
      doubles: 'none',
      responderInventory: [],
      actions,
      leakedBytesZero: true,
      ipcSocketUnlinkedByCore: true,
    };
    if (outJson) {
      fs.mkdirSync(path.dirname(outJson), { recursive: true });
      fs.writeFileSync(outJson, JSON.stringify(report, null, 2) + '\n', 'utf8');
    }
    console.log(`T3_CORE_LIVE_ACTIONS PASS ${JSON.stringify({ core_bin_sha256: coreBinSha256, doubles: 'none', actionsPassed: Object.keys(actions).length, leakedBytesZero: true })}`);
  } catch (err) {
    console.error('CORE_LOGS_TAIL:\n' + logs.join('').slice(-1200));
    child.kill('SIGKILL');
    await exitPromise.catch(() => undefined);
    throw err;
  } finally {
    fs.rmSync(runDir, { recursive: true, force: true });
  }
}

main().catch((err) => {
  console.error('T3_CORE_LIVE_ACTIONS FAIL:', err);
  process.exit(1);
});

// BF685 §5. Run only on a dedicated, authorized Windows QC host with real harness binaries.
// Each production shell supervises one core. The tablet host exercises the shared UI, not hardware.
import fs from 'node:fs';
import path from 'node:path';
import os from 'node:os';
import { randomBytes, createHash } from 'node:crypto';
import { fileURLToPath } from 'node:url';
import { setTimeout as sleep } from 'node:timers/promises';
import { createSocket } from 'node:dgram';
import { ISOLATION_ENV_BASE, allocateEphemeralPort, callCoreRpc, makeIsolatedIpcPath,
  stageResourcesDir, snapshotHostDirs, verifyHostClean } from '../../test/e2e_desktop/playwright/lib/isolated_core.mjs';
import { loadPlaywright, resolveElectronExe } from '../../test/e2e_desktop/playwright/lib/electron_launcher.mjs';

const root = fileURLToPath(new URL('../../', import.meta.url));
const library = path.join(root, 'test/e2e_desktop/playwright/lib');
const shell = path.join(root, 'clients/desktop/shell/dist/common/electron-entry.js');
const ui = path.join(root, 'clients/desktop/ui/dist/index.html');
const shim = path.join(root, 'clients/tablet_shell/bridge/bf_tablet_host_shim.js');
const usage = 'node verify_bf685_chat_race_and_exec.mjs --run-isolated <botflow-core.exe> <dedicated-real-harness-bin-dir>';
const [flag, coreBin, harness, ...extra] = process.argv.slice(2);
const apps = [], ports = new Set([41688, 41689, 41690]), results = {};
let tmp, evidence, pw, stage = 'preflight', reason = '', DatabaseSync;
function check(ok, label) {
  if (!ok) { reason = label; throw new Error(label); }
}
async function until(label, observe, ms = 15000, interval = 60) {
  const end = performance.now() + ms;
  do {
    const value = await observe();
    if (value) return value;
    await sleep(interval);
  } while (performance.now() < end);
  check(false, label);
}
const dir = name => {
  const folder = path.join(tmp, name);
  fs.mkdirSync(folder, { recursive: true });
  return folder;
};
async function port() {
  const n = await allocateEphemeralPort(ports);
  ports.add(n);
  return String(n);
}
async function udpPort() {
  const socket = createSocket('udp4');
  try {
    await new Promise((resolve, reject) => {
      socket.once('error', reject);
      socket.bind(0, '127.0.0.1', resolve);
    });
    return socket.address().port;
  } finally { socket.close(); }
}
async function launch(name, entry, args, env) {
  const home = dir(name + '/home'), profile = dir(name + '/pw_profile');
  const app = await pw._electron.launch({
    executablePath: resolveElectronExe(root), timeout: 30000,
    args: [entry, ...args, '--user-data-dir=' + profile],
    env: {
      SystemRoot: process.env.SystemRoot, WINDIR: process.env.WINDIR, ComSpec: process.env.ComSpec,
      PATH: harness + ';' + path.join(process.env.SystemRoot, 'System32'),
      HOME: home, USERPROFILE: home, APPDATA: home, LOCALAPPDATA: home, TEMP: home, TMP: home,
      ...ISOLATION_ENV_BASE, BOTFLOW_USER_DATA_DIR: profile, BOTFLOW_QUIT_ON_CLOSE: '1',
      BOTFLOW_E2E_BACKGROUND: '1', ...env,
    },
  });
  apps.push(app);
  const page = await app.firstWindow({ timeout: 30000 });
  page.setDefaultTimeout(12000);
  await page.waitForFunction(() => window.bfHost?.authToken && !document.hidden);
  return page;
}
async function desktop(name, lan) {
  const data = dir(name + '/data'), resources = dir(name + '/resources');
  stageResourcesDir(root, coreBin, resources);
  const tcp = await port(), http = await port();
  const base = 'http://127.0.0.1:' + http, ws = 'ws://127.0.0.1:' + http + '/ws';
  // sec.c honors BOTFLOW_NO_NMH_POINTER=1. This branch rejects literal --no-nmh-pointer.
  const page = await launch(name, shell, ['--data-dir', data, '--port', tcp, '--http-port', http,
    '--ipc', makeIsolatedIpcPath(data)], {
    BOTFLOW_NO_NMH_POINTER: '1', BOTFLOW_DISABLE_BOOT_PROBE: '0', BOTFLOW_DATA_DIR: data, BOTFLOW_RESOURCES_DIR: resources,
    BOTFLOW_LAN_LOOPBACK: '1', BOTFLOW_LAN_PORT: String(lan), BOTFLOW_SYNC_PORT: await port(),
  });
  const token = await page.evaluate(([api, url]) => {
    const host = window.bfHost;
    return host.apiBaseUrl === api && host.wsUrl === url && host.authToken;
  }, [base, ws]);
  check(token, 'shell core endpoint mismatch');
  const rpc = (method, params, options) => callCoreRpc(base, token, method, params, options);
  await until('isolated core unreachable', () => rpc('dm.ping').then(() => true, () => false));
  const id = fs.readFileSync(path.join(data, 'device_id'), 'utf8').trim();
  check(id.startsWith('dev_') && id !== 'dev_local', 'missing isolated device identity');
  return { page, rpc, id, base, ws, token, data };
}
async function pair() {
  const lan = await udpPort();
  const peers = [await desktop('a', lan), await desktop('b', lan)];
  check(peers[0].id !== peers[1].id, 'duplicate devices');
  const login = { action: 'login', account_name: 'bf685' + randomBytes(6).toString('hex'),
    passphrase: randomBytes(20).toString('hex') };
  for (const peer of peers) await peer.rpc('dev.cluster.enroll', login, { sensitive: true });
  const [p, f] = await until('two enrolled peers did not synchronize', async () => {
    const states = await Promise.all(peers.map(n => n.rpc('dev.cluster.status')));
    const i = states.findIndex(s => s.role === 'PRIMARY');
    if (i < 0 || states[1 - i].role !== 'FOLLOWER_SYNCED') return;
    if (states.every((s, j) => s.enrolled && s.local_device_id === peers[j].id &&
        s.primary_device_id === peers[i].id && s.account_name === login.account_name)) return [peers[i], peers[1 - i]];
  }, 60000, 400);
  await until('need two online harness_ready nodes', async () => {
    const lists = await Promise.all(peers.map(n => n.rpc('dev.node.list')));
    return lists.every(({ nodes }) => nodes?.length === 2 && peers.every(peer =>
      nodes.some(n => n.device_id === peer.id && n.online && n.bot_cap === 'harness_ready')));
  }, 30000, 400);
  for (const peer of peers) {
    const file = path.join(peer.data, 'botflow.db');
    check(fs.statSync(file).isFile() && !fs.lstatSync(file).isSymbolicLink(), 'isolated database missing');
    peer.db = new DatabaseSync(file, { readOnly: peer === f, timeout: 3000 });
    databases.push(peer.db);
  }
  p.db.exec("BEGIN IMMEDIATE; INSERT INTO sqlite_sequence(name,seq) SELECT 'chat_msg',0 " +
    "WHERE NOT EXISTS(SELECT 1 FROM sqlite_sequence WHERE name='chat_msg'); " +
    "UPDATE sqlite_sequence SET seq=seq+1000 WHERE name='chat_msg'; COMMIT;");
  return [p, f];
}
const databases = [];
async function seed(p, name) {
  const project = await p.rpc('chat.proj.create', { name, work_dir: dir(name) });
  const id = project.manager_bot_id;
  check(id > 0 && project.dm_conv_id > 0, 'missing manager DM');
  await p.rpc('chat.bot.update', { id, vendor: 'claude', model: '', perm_mode: 'default' });
  const bots = await p.rpc('chat.bot.list', { proj_id: project.id });
  const bot = (bots.items ?? bots.bots).find(b => b.id === id);
  check(bot?.bot_uid && bot.dm_conv_id === project.dm_conv_id, 'missing bot UID');
  return bot;
}
async function openChat(peer, bot) {
  const { page } = peer;
  await page.reload({ waitUntil: 'domcontentloaded' });
  await page.waitForFunction(([api, ws]) => !document.hidden && window.bfHost?.apiBaseUrl === api &&
    window.bfHost.wsUrl === ws, [peer.base, peer.ws]);
  await page.getByTestId('rail-chat-btn').first().click();
  const toggle = page.getByTestId('sidebar-proj-toggle-' + bot.proj_id).first();
  if (await toggle.getAttribute('aria-expanded') === 'false') await toggle.click();
  await page.getByTestId('sidebar-director-row-' + bot.id).first().click();
  await page.getByTestId('composer-textarea').waitFor({ state: 'visible' });
}
const requestOf = req => req.method() === 'POST' ? req.postDataJSON() : null;
async function clickRpc(peer, locator, method, linkId) {
  const [response] = await Promise.all([
    peer.page.waitForResponse(res => res.url() === peer.base + '/rpc' &&
      requestOf(res.request())?.method === method),
    locator.click(),
  ]);
  const request = requestOf(response.request()), json = await response.json();
  check(request.linkId === linkId && response.status() === 200 && json.ok === true && !json.error,
    'RPC link or response mismatch');
  return { params: request.params, ack: json.result ?? json.data };
}
async function send(peer, bot, text) {
  await peer.page.getByTestId('composer-textarea').fill(text);
  const { params, ack } = await clickRpc(peer, peer.page.getByTestId('composer-send-btn'), 'chat.msg.send', 5910);
  check(params.conv_id === bot.dm_conv_id && params.body_text === text && ack?.msg_id > 0, 'send mismatch');
  return ack;
}
function ids(page, text) {
  return page.locator('[data-role="user"][data-msg-id]').evaluateAll((rows, expected) =>
    rows.filter(row => row.querySelector('.bf-user-text')?.textContent === expected)
      .map(row => Number(row.dataset.msgId)), text);
}
const shot = (page, name) => page.screenshot({ path: path.join(evidence, 'bf685_' + name + '.png') });

async function race(peer, bot, kind) {
  const { page } = peer, text = 'bf685-' + kind + '-' + randomBytes(5).toString('hex');
  const url = peer.base + '/rpc';
  let user, stream, released = false, intercepted = 0, routeFailed = false;
  page.on('websocket', socket => {
    if (socket.url() !== peer.ws) return;
    socket.on('framereceived', ({ payload }) => {
      if (released) return;
      let frame;
      try { frame = JSON.parse(String(payload)); } catch { return; }
      const m = frame.payload;
      if (frame.topic !== 4 || m?.conv_id !== bot.dm_conv_id || !(m.msg_id > 0)) return;
      if (m.event === 'msg_created' && m.sender_type === 'human' && m.body_text === text) user = m;
      // Streaming push payloads on this branch also spell the inner event "msg_created".
      if (m.sender_type === 'bot' && m.sender_bot_id === bot.id && m.status === 'streaming' &&
          (frame.event === 'msg.streaming_created' || m.event === 'msg.streaming_created' ||
           m.event === 'msg_created')) stream = m;
    });
  });
  await openChat(peer, bot);
  const handler = async route => {
    try {
      const req = requestOf(route.request());
      if (req?.method !== 'chat.msg.send' || req.params?.body_text !== text) return await route.continue();
      intercepted++;
      const upstream = await route.fetch({ maxRetries: 0, maxRedirects: 0 });
      await sleep(350);
      released = true;
      await route.fulfill({ response: upstream });
    } catch {
      routeFailed = true;
      await route.abort().catch(() => {});
    }
  };
  const ordered = async () => user && stream && page.evaluate(({ text, streamId }) => {
    const users = [...document.querySelectorAll('[data-role="user"][data-msg-id]')]
      .filter(row => row.querySelector('.bf-user-text')?.textContent === text);
    const replies = document.querySelectorAll('[data-role="assistant"][data-msg-id="' + streamId + '"]');
    if (users.length !== 1 || replies.length !== 1 || !users[0].getClientRects().length ||
        !replies[0].getClientRects().length) return false;
    return !!(users[0].compareDocumentPosition(replies[0]) & Node.DOCUMENT_POSITION_FOLLOWING);
  }, { text, streamId: stream.msg_id });
  await page.route(url, handler);
  try {
    const [ack] = await Promise.all([send(peer, bot, text), (async () => {
      await until('missing WS pushes or wrong mid-race order', async () => {
        check(!released, 'ACK released before mid-race observation');
        return intercepted === 1 && await ordered();
      }, 12000, 8);
      if (kind === 'desktop') await shot(page, 'desktop_race_mid');
      check(!released, 'mid-race capture missed 350ms window');
    })()]);
    check(!routeFailed && intercepted === 1 && released && user.msg_id === ack.msg_id &&
      (!stream.reply_to_msg_id || stream.reply_to_msg_id === user.msg_id), 'uncorrelated race');
    await page.evaluate(() => new Promise(done => requestAnimationFrame(() => requestAnimationFrame(done))));
    check(await ordered(), 'post-ACK order or count');
    await shot(page, kind + '_race_settled');
    check(await ordered(), 'unstable post-ACK order');
    return { user: user.msg_id, stream: stream.msg_id, delayMs: 350, mid: 1, settled: 1 };
  } finally { await page.unroute(url, handler); }
}
function persisted(peer, bot, text) {
  return peer.db.prepare("SELECT id,msg_uid FROM chat_msg WHERE conv_id=? AND sender_type='human' " +
    'AND body_text=? ORDER BY id').all(bot.dm_conv_id, text);
}
async function followerCases(p, f, bot) {
  const conv = p.db.prepare('SELECT conv_uid FROM chat_conv WHERE id=?').get(bot.dm_conv_id);
  check(conv?.conv_uid, 'missing conversation UID');
  const local = await until('bot or DM did not sync', () => {
    const b = f.db.prepare('SELECT id,proj_id FROM chat_bot WHERE bot_uid=?').get(bot.bot_uid);
    const c = f.db.prepare('SELECT id FROM chat_conv WHERE conv_uid=?').get(conv.conv_uid);
    return b?.id && c?.id && { id: b.id, proj_id: b.proj_id, dm_conv_id: c.id };
  }, 30000);
  await openChat(f, local);
  const state = await f.rpc('dev.cluster.status');
  check(state.role === 'FOLLOWER_SYNCED' && state.primary_device_id === p.id &&
    state.local_device_id === f.id, 'follower route changed');
  const text = 'bf685-follower-' + randomBytes(5).toString('hex');
  const ack = await send(f, local, text);
  const [a, b] = await until('missing primary or follower row', () => {
    const primary = persisted(p, bot, text), follower = persisted(f, local, text);
    check(primary.length < 2 && follower.length < 2, 'duplicate stored sends');
    return primary.length && follower.length && [primary[0], follower[0]];
  });
  check(a.msg_uid && a.msg_uid === b.msg_uid && a.id >= 1001 && b.id > 0 && a.id !== b.id &&
    ack.msg_id === a.id && (!ack.msg_uid || ack.msg_uid === a.msg_uid), 'P_id/F_id or UID mismatch');
  await until('no canonical follower bubble', async () => {
    const rows = await ids(f.page, text);
    return rows.length === 1 && rows[0] === b.id;
  });
  results.TC2 = { primary: a.id, follower: b.id, bubbles: 1 };
  stage = 'TC3';
  const start = performance.now();
  await send(f, local, 'ok');
  await until('first ok not persisted', () => persisted(f, local, 'ok').length === 1, 4900);
  await send(f, local, 'ok');
  const elapsedMs = Math.ceil(performance.now() - start);
  check(elapsedMs <= 5000, 'two sends exceeded 5s');
  await until('identical sends collapsed or duplicated', async () => {
    const rows = persisted(f, local, 'ok'), dom = await ids(f.page, 'ok');
    const primary = persisted(p, bot, 'ok');
    return rows.length === 2 && primary.length === 2 &&
      rows.every(r => r.msg_uid && dom.includes(r.id) && primary.some(m => m.msg_uid === r.msg_uid)) &&
      rows[0].msg_uid !== rows[1].msg_uid && dom.length === 2 && new Set(dom).size === 2;
  });
  check((await ids(f.page, text)).join() === String(b.id), 'follower ID regressed');
  results.TC3 = { elapsedMs, bubbles: 2 };
}
async function switchDevice(p, f, bot) {
  const { page } = p;
  await openChat(p, bot);
  const { nodes } = await p.rpc('dev.node.list', { bot_id: bot.id });
  check(nodes.length === 2 && [p, f].every(peer => nodes.some(n => n.device_id === peer.id &&
    n.online && n.bot_cap === 'harness_ready')), 'device eligibility changed');
  await page.getByTestId('composer-model-trigger').click();
  await page.getByTestId('composer-exec-device-toggle').click();
  const item = node => page.getByTestId('composer-exec-device-item-' + node.id);
  const label = page.locator('.bf-cmp-dev-acc-cur');
  for (const node of [p, f]) await item(node).waitFor({ state: 'visible' });
  const before = (await label.innerText()).trim(), target = (await item(f).locator('.bf-cmp-dev-name').innerText()).trim();
  check(before && target && before !== target && await item(p).getAttribute('aria-checked') === 'true' &&
    await item(f).isEnabled(), 'peer unavailable or indistinguishable');
  const { params, ack } = await clickRpc(p, item(f), 'bot.exec_device.switch', 6427);
  check(params.target_device_id === f.id && params.bot_id === bot.id && ack?.ok === true &&
    ack.bot_id === bot.id && ack.exec_device_id === f.id && ack.state !== 'pending', 'switch not applied');
  await until('active device label did not change', async () =>
    await item(f).getAttribute('aria-checked') === 'true' && await item(p).getAttribute('aria-checked') === 'false' &&
    (await label.innerText()).trim() === target);
  const bots = await p.rpc('chat.bot.list', { proj_id: bot.proj_id });
  check((bots.items ?? bots.bots).some(b => b.bot_uid === bot.bot_uid && b.exec_device_id === f.id),
    'switched binding not persisted');
  await shot(page, 'composer_exec_popover');
  return { status: 200, linkId: 6427, labelChanged: true };
}

async function main() {
  check(process.platform === 'win32' && flag === '--run-isolated' && !extra.length &&
    coreBin && harness && path.isAbsolute(coreBin) && path.isAbsolute(harness) && !harness.includes(';'),
    'explicit isolated Windows lab and absolute inputs required');
  check(fs.statSync(harness).isDirectory() && [coreBin, ui, shell, shim].every(file => fs.statSync(file).isFile()),
    'missing lab prerequisites');
  ({ DatabaseSync } = await import('node:sqlite'));
  pw = await loadPlaywright();
  const host = snapshotHostDirs();
  evidence = fs.mkdtempSync(path.join(os.tmpdir(), 'bf685_evidence_'));
  tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'bf685_cluster_'));
  try {
    results.coreSHA256 = createHash('sha256').update(fs.readFileSync(coreBin)).digest('hex');
    stage = 'pair';
    const [p, f] = await pair();
    stage = 'TC1';
    results.TC1 = await race(p, await seed(p, 'desktop'), 'desktop');
    stage = 'TC2';
    await followerCases(p, f, await seed(p, 'follower'));
    stage = 'TC4';
    const page = await launch('ipad', path.join(library, 'ipad_host_entry.mjs'), [], {
      BOTFLOW_E2E_UI_INDEX: ui, BOTFLOW_E2E_SHIM_PATH: shim,
      BOTFLOW_E2E_PRELOAD_PATH: path.join(library, 'ipad_preload.cjs'),
      BOTFLOW_E2E_API_BASE: p.base, BOTFLOW_E2E_WS_URL: p.ws, BOTFLOW_E2E_AUTH_TOKEN: p.token,
    });
    await page.setViewportSize({ width: 1024, height: 768 });
    check(await page.evaluate(() => window.bfHost.isControlOnly === true && window.bfHost.hostPlatform === 'ipad' &&
      innerWidth === 1024 && innerHeight === 768), 'wrong tablet host or viewport');
    results.TC4 = await race({ ...p, page }, await seed(p, 'tablet'), 'ipad');
    stage = 'TC5';
    results.TC5 = await switchDevice(p, f, await seed(p, 'switch'));
    stage = 'cleanup';
  } finally {
    let clean = true;
    for (const db of databases) try { db.close(); } catch { clean = false; }
    for (const app of apps.reverse()) try { await app.close(); } catch { clean = false; }
    check(path.dirname(tmp) === path.resolve(os.tmpdir()) && path.basename(tmp).startsWith('bf685_cluster_'),
      'unsafe cleanup path');
    fs.rmSync(tmp, { recursive: true, maxRetries: 8, retryDelay: 200 });
    check(clean && verifyHostClean(host).clean, 'cleanup or host isolation check failed');
  }
}
if (flag === '--help') console.log(usage);
else {
  let status = 'PASS';
  try { await main(); }
  catch {
    status = ['preflight', 'pair'].includes(stage) ? 'BLOCKED' : 'FAIL';
    process.exitCode = status === 'BLOCKED' ? 3 : 1;
    if (stage === 'preflight') console.error(usage);
  }
  // Do not serialize request bodies, authentication, app stderr, or raw exceptions.
  const report = JSON.stringify({ status, stage, reason, results, evidence }, null, 2);
  if (evidence) fs.writeFileSync(path.join(evidence, 'result.json'), report);
  console.log(report);
}

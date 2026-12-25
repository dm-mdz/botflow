#!/usr/bin/env node
// BF-684. Run only in an authorized isolated QC session. Use the same built shell,
// real child core, loopback ports and temporary profiles as the desktop journey.
import assert from 'node:assert/strict';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { setTimeout as delay } from 'node:timers/promises';
import { parseArgs } from 'node:util';
import { launchDesktopElectron } from '../../test/e2e_desktop/playwright/lib/electron_launcher.mjs';
import { snapshotHostDirs, startIsolatedCore, verifyHostClean } from '../../test/e2e_desktop/playwright/lib/isolated_core.mjs';

const root = fileURLToPath(new URL('../../', import.meta.url));
const description = 'D'.repeat(2048);
const criteria = 'A'.repeat(512);
const mb = 1024 * 1024;

function readLinuxProcMetrics(pid) {
  if (process.platform !== 'linux' || !pid) return { vmSizeKb: null, vmaCount: null, rssKb: null };
  try {
    const status = fs.readFileSync(`/proc/${pid}/status`, 'utf8');
    const vmMatch = /^VmSize:\s+(\d+)\s+kB/m.exec(status);
    const rssMatch = /^VmRSS:\s+(\d+)\s+kB/m.exec(status);
    const maps = fs.readFileSync(`/proc/${pid}/maps`, 'utf8');
    const vmaCount = maps.split('\n').filter(Boolean).length;
    return {
      vmSizeKb: vmMatch ? Number(vmMatch[1]) : null,
      rssKb: rssMatch ? Number(rssMatch[1]) : null,
      vmaCount,
    };
  } catch {
    return { vmSizeKb: null, vmaCount: null, rssKb: null };
  }
}

function makeDistinctAvatarJson(idx) {
  const shapes = ['cloud', 'round', 'cat', 'bear', 'bunny'];
  const eyes = ['sparkle', 'smile', 'round'];
  const hex = `#${((0x3050a0 + idx * 0x132711) & 0xffffff).toString(16).padStart(6, '0')}`;
  return JSON.stringify({
    kind: 'plush',
    plush: {
      shape: shapes[idx % shapes.length],
      color: hex,
      eyes: eyes[idx % eyes.length],
      eyewear: idx % 4 === 0 ? 'glasses' : null,
      accessories: [],
      accessoryColors: {},
    },
  });
}

function requiredId(result, kind) {
  const id = Number(result?.id ?? result?.[kind + '_id'] ?? result?.[kind]?.id);
  assert(Number.isSafeInteger(id) && id > 0, 'missing real ' + kind + ' id');
  return id;
}

async function send(rpc, conv_id, key) {
  const text = 'BF684 message ' + key;
  await rpc('chat.msg.send', { conv_id, client_msg_id: 'bf684-' + key, sender_type: 'human',
    text, body_text: text, wake: false });
}

async function seed({ rpc, tmpRoot }) {
  const projects = [], bots = [], convs = [], tasks = [];
  for (let i = 0; i < 3; ++i) {
    const work_dir = path.join(tmpRoot, 'project-' + i);
    fs.mkdirSync(work_dir);
    projects.push(requiredId(await rpc('chat.proj.create', { name: 'BF684-' + i, work_dir }), 'proj'));
  }
  const proj_id = projects[2];
  for (let i = 0; i < 45; ++i) {
    const id = requiredId(await rpc('chat.bot.create', { proj_id: projects[i % 3], name: 'Worker-' + i,
      role: 'worker', vendor: 'claude', model: '', perm_mode: 'default', avatar_json: makeDistinctAvatarJson(i) }), 'bot');
    bots.push(id);
  }
  for (let i = 0; i < 1050; ++i) {
    const id = requiredId(await rpc('task.create', { proj_id, title: 'BF684-' + i,
      bot_id: bots[2], assignee_bot_id: bots[2], desc: description, accept_criteria: criteria }), 'task');
    if (i < 1000) {
      await rpc('task.submit', { id, task_id: id, note: 'BF684 isolated dataset' });
      await rpc('task.accept', { id, task_id: id });
    } else tasks.push(id);
  }
  for (let i = 0; i < 30; ++i) {
    const id = requiredId(await rpc('chat.conv.create', { proj_id, title: 'BF684 group ' + i,
      kind: 'named_group', is_group: true, bots: [bots[2], bots[5]], member_bot_ids: [bots[2], bots[5]] }), 'conv');
    convs.push(id);
    for (let j = 0; j < 50; ++j) await send(rpc, id, i + '-' + j);
    const h = await rpc('chat.msg.history', { conv_id: id, limit: 50 });
    assert((h.items ?? h.messages ?? h).length >= 50, 'history seeding incomplete');
  }
  for (const [list, size] of [[projects, 3], [bots, 45], [tasks, 50], [convs, 30]]) {
    assert.equal(new Set(list).size, size);
  }
  const board = await rpc('task.list', { proj_id, done_limit: 20, compact: true });
  assert.equal(board.total_count, 1050);
  assert.equal(board.done_total_count, 1000);
  assert.equal(board.active_count, 50);
  return { proj_id, projects, tasks, convs };
}

// Playwright observes the renderer only. Traffic from the independent mutation
// driver is never included. Store byte counts and selectors, never RPC bodies.
function observe(page, apiBaseUrl) {
  const records = [], errors = [], pending = new Set(), byRequest = new WeakMap();
  let phase = 'setup';
  page.on('pageerror', () => errors.push('renderer'));
  page.on('console', (m) => { if (m.type() === 'error') errors.push('console'); });
  page.on('request', (req) => {
    if (req.url() !== apiBaseUrl + '/rpc' || req.method() !== 'POST') return;
    const { method, params = {} } = req.postDataJSON();
    const row = { phase, method, project: params.proj_id, conv: params.conv_id, task: params.task_id,
      status: params.status, offset: params.offset, limit: params.limit, bytes: null };
    byRequest.set(req, row);
    records.push(row);
  });
  page.on('response', (res) => {
    const row = byRequest.get(res.request());
    if (!row) return;
    const job = res.body().then((body) => {
      row.bytes = body.length;
      const json = JSON.parse(body.toString('utf8'));
      if (!res.ok() || json.ok === false) errors.push(row.method);
      if (row.method === 'task.list') {
        const result = json.result ?? json.data ?? json;
        row.count = (result.tasks ?? result.items ?? []).length;
      }
    }).catch(() => errors.push('response')).finally(() => pending.delete(job));
    pending.add(job);
  });
  return { records, errors, phase: (p) => { phase = p; }, drain: () => Promise.all([...pending]) };
}

async function measure({ app, page }, cdp, started) {
  const proc = await app.evaluate(({ app, BrowserWindow }) => {
    const pid = BrowserWindow.getAllWindows()[0].webContents.getOSProcessId();
    return app.getAppMetrics().find((p) => p.pid === pid);
  });
  assert(proc?.pid && proc.memory.workingSetSize > 0, 'renderer process metrics unavailable');
  const linux = readLinuxProcMetrics(proc.pid);
  if (process.platform === 'linux') assert(linux.vmaCount && linux.rssKb && linux.vmSizeKb);
  const heap = await cdp.send('Runtime.getHeapUsage');
  assert(Number.isFinite(heap.backingStorageSize) && heap.usedSize > 0, 'renderer heap metrics unavailable');
  const doc = await page.evaluate(() => ({ dom: document.querySelectorAll('*').length, hidden: document.hidden }));
  assert.equal(doc.hidden, false);
  const mainExternal = await app.evaluate(() => {
    const m = process.memoryUsage();
    return m.external + m.arrayBuffers;
  });
  return { t: (Date.now() - started) / 1000, pid: proc.pid, rss: (linux.rssKb ?? proc.memory.workingSetSize) / 1024,
    vmSize: linux.vmSizeKb === null ? null : linux.vmSizeKb / 1024, vma: linux.vmaCount,
    rendererBacking: heap.backingStorageSize / mb, mainExternal: mainExternal / mb, heap: heap.usedSize / mb, dom: doc.dom };
}

// Read only the live store's cache keys in the isolated renderer. Never install
// test hooks in production or retain heap objects past this observation.
async function cacheKeys(cdp) {
  const objectGroup = 'bf684-cache';
  try {
    const { result } = await cdp.send('Runtime.evaluate', { expression: 'Object.prototype', objectGroup });
    const { objects } = await cdp.send('Runtime.queryObjects', { prototypeObjectId: result.objectId, objectGroup });
    const r = await cdp.send('Runtime.callFunctionOn', {
      objectId: objects.objectId, returnByValue: true, objectGroup,
      functionDeclaration: `function () {
        for (const o of this) {
          let proto;
          try { proto = Object.getPrototypeOf(o); } catch { continue; }
          if (proto && typeof Object.getOwnPropertyDescriptor(proto, 'hasCachedHistory')?.value === 'function'
            && typeof Object.getOwnPropertyDescriptor(proto, 'loadHistory')?.value === 'function') {
            return Object.keys(o.messagesByConv).map(Number);
          }
        }
        return null;
      }`,
    });
    assert(Array.isArray(r.result.value), 'live chat cache could not be inspected');
    return r.result.value;
  } finally {
    await cdp.send('Runtime.releaseObjectGroup', { objectGroup });
  }
}

async function storm(session, data, count, duration, sample) {
  const start = Date.now();
  let next = 5000;
  for (let i = 0; i < count; ++i) {
    await delay(Math.max(0, start + i * duration / count - Date.now()));
    if (sample && Date.now() - start >= next && next <= 50000) {
      await sample(start);
      next += 15000;
    }
    if (i % 10 === 1) {
      await send(session.rpc, data.convs[i % 30], 'storm-' + count + '-' + i);
    } else {
      const id = data.tasks[i % data.tasks.length];
      await session.rpc('task.update', { id, task_id: id, title: 'BF684 burst ' + count + '-' + i });
    }
  }
  await delay(Math.max(0, start + duration - Date.now()));
  assert(Date.now() - start < duration + 1500, 'mutation rate below requested workload');
  if (sample) {
    await delay(Math.max(0, start + 65000 - Date.now()));
    await sample(start);
  }
}

async function overview(page) {
  await page.getByTestId('rail-project-avatar-btn').click();
  await page.getByTestId('home-pane').waitFor();
  const all = page.getByTestId('home-view-all-btn');
  if (await all.isVisible()) await all.click();
  await page.getByTestId('home-mode-detailed-btn').click();
  await page.locator('[data-testid^="home-task-board-"]').filter({ has: page.locator('.bf-htb-filters') }).nth(2).waitFor();
}

async function focusThenOverview(page, id) {
  await page.getByTestId('home-project-card-' + id).locator('.bf-proj-title').click();
  await page.getByTestId('home-view-all-btn').click();
  await page.locator('.bf-projects-stack .bf-htb').nth(2).waitFor();
}

async function checkInteraction(page, cdp, data, observer, shot) {
  const pid = data.proj_id;
  // Re-enter overview so compact include_done=false, not a previous board
  // refresh with the first 20 rows, supplies the state for the cold Done test.
  await focusThenOverview(page, data.projects[0]);
  const board = page.getByTestId('home-task-board-' + pid);
  await board.locator('[data-testid^="htb-pending-"]').first().waitFor();
  observer.phase('done');
  await page.getByTestId('htb-filter-done-' + pid).click();
  const done = board.locator('[data-testid^="htb-done-"]').first();
  await done.waitFor();
  await observer.drain();
  assert(observer.records.some((r) => r.phase === 'done' && r.method === 'task.list' && r.project === pid &&
    r.status === 'ACCEPTED' && r.offset === 0 && r.limit === 50 && r.count === 50), 'missing automatic Done page');
  await shot('phase_c_done_tab');
  const task = Number((await done.getAttribute('data-testid')).split('-').at(-1));
  await done.click();
  await page.waitForFunction((expected) =>
    document.querySelector('[data-testid="task-create-form"] textarea')?.value === expected, description);
  assert(observer.records.some((r) => r.phase === 'done' && r.method === 'task.list' && r.task === task),
    'missing full task hydration');
  await shot('phase_c_modal');
  await page.locator('.bf-tm-close').click();

  observer.phase('visits');
  await page.getByTestId('home-project-card-' + pid).locator('[data-testid^="home-bot-pill-"]').first().click();
  const toggle = page.getByTestId('sidebar-proj-toggle-' + pid);
  if (await toggle.getAttribute('aria-expanded') !== 'true') await toggle.click();
  const visit = async (id) => {
    const row = page.getByTestId('sidebar-group-conv-' + id);
    const response = page.waitForResponse((res) => {
      if (!res.url().endsWith('/rpc') || res.request().method() !== 'POST') return false;
      const req = res.request().postDataJSON();
      return req.method === 'chat.msg.history' && req.params?.conv_id === id && res.ok();
    });
    await Promise.all([response, row.click()]);
    await page.getByText('BF684 message ' + data.convs.indexOf(id) + '-49', { exact: true }).first().waitFor();
  };
  const entered = new Map();
  for (const id of data.convs) {
    entered.set(id, Date.now());
    await visit(id);
  }
  const keys = await cacheKeys(cdp);
  assert(keys.length > 0 && keys.length <= 22 && keys.includes(data.convs.at(-1)), 'invalid history cache bound');
  const evicted = data.convs.findLast((id) => !keys.includes(id));
  assert(evicted && Date.now() - entered.get(evicted) < 15000, 'eviction not observed inside TTL');
  await visit(evicted);
  return { cacheSize: keys.length, visits: entered.size, reloaded: evicted };
}

function checkMetrics(samples, observer, project) {
  assert.equal(samples.length, 5);
  assert.equal(new Set(samples.map((s) => s.pid)).size, 1);
  for (const [i, t] of [5, 20, 35, 50, 65].entries()) {
    assert(Math.abs(samples[i].t - t) < 1.5, 'missed sample at ' + t + 's');
  }
  const last = samples.at(-1), warm = samples[1];
  const active = observer.records.filter((r) => r.phase === 'visible');
  const lists = active.filter((r) => r.method === 'task.list');
  assert(lists.some((r) => r.project === project && r.bytes > 0), 'no observed task refresh on target project');
  assert(active.every((r) => r.bytes > 0), 'incomplete renderer response');
  const maxBytes = Math.max(...lists.map((r) => r.bytes));
  const total = active.reduce((sum, r) => sum + r.bytes, 0);
  const refreshMethods = new Set(['task.list', 'chat.snapshot', 'sec.todo.list', 'todo.list']);
  const hidden = observer.records.filter((r) => r.phase === 'hidden' && refreshMethods.has(r.method));
  const resumed = observer.records.filter((r) => r.phase === 'resume' && r.method === 'task.list' && r.project === project);
  assert.equal(hidden.length, 0, 'hidden reloads');
  assert.equal(resumed.length, 1, 'resume coalescing');
  assert(resumed[0].bytes > 0);
  assert(!active.some((r) => r.method === 'chat.msg.history'), 'background conversation reloaded');
  assert(lists.length <= 35 && maxBytes < 50 * 1024 && total < 15 * mb, 'RPC volume budget');
  assert(last.rss - samples[0].rss < 80 && last.rss - warm.rss < 15, 'renderer RSS budget');
  assert(last.rendererBacking - warm.rendererBacking < 20 && last.mainExternal - warm.mainExternal < 20, 'external memory budget');
  if (process.platform === 'linux') assert(last.vma - warm.vma < 500, 'VMA budget');
  assert(last.heap - warm.heap < 40 && last.dom - warm.dom < 500, 'heap/DOM budget');
  return { maxBytes, under30KiB: maxBytes < 30 * 1024, listCount: lists.length, total,
    hidden: hidden.length, resumed: resumed.length };
}

async function main() {
  const { values: opts } = parseArgs({ options: { core: { type: 'string' }, 'electron-app': { type: 'string' },
    'out-dir': { type: 'string' }, 'duration-sec': { type: 'string', default: '60' },
    'hidden-sec': { type: 'string', default: '15' }, 'seed-only': { type: 'boolean' },
    help: { type: 'boolean', short: 'h' } } });
  if (opts.help) {
    console.log('node tools/verify/verify_bf684_sync_storm.mjs --core <real BF684 core> [--out-dir <evidence>] [--seed-only]');
    return;
  }
  assert(opts['duration-sec'] === '60' && opts['hidden-sec'] === '15', 'fixed 60s/15s acceptance windows');
  const core = opts.core || process.env.BF684_CORE_BIN || process.env.BOTFLOW_CORE_BIN;
  assert(core && fs.existsSync(core) && fs.statSync(core).isFile(), 'real BF684 core required');
  if (opts['seed-only']) {
    const before = snapshotHostDirs();
    const isolated = await startIsolatedCore({ repoRoot: root, coreBin: path.resolve(core) });
    try {
      await seed(isolated);
    } finally {
      await isolated.stop();
      assert(!fs.existsSync(isolated.tmpRoot) && verifyHostClean(before).clean, 'seed teardown failed');
    }
    console.log('L2 seed only: projects=3 bots=45 active=50 accepted=1000 conversations=30 histories=30x50; UI untested');
    return;
  }
  const shell = opts['electron-app'] || process.env.BF684_ELECTRON_APP;
  if (shell) assert.equal(path.resolve(shell), path.resolve(root, 'clients/desktop/shell'), 'use matching built shell');
  const out = opts['out-dir'] ? path.resolve(opts['out-dir']) : fs.mkdtempSync(path.join(os.tmpdir(), 'bf684-evidence-'));
  fs.mkdirSync(out, { recursive: true });
  const report = { pass: false, samples: [], phase: 'launch' };
  const file = path.join(out, 'bf684_stress_report.json');
  const save = () => fs.writeFileSync(file, JSON.stringify(report, null, 2));
  save();
  console.log(file);
  const before = snapshotHostDirs();
  let session;
  try {
    session = await launchDesktopElectron({ repoRoot: root, coreBin: path.resolve(core) });
    const { app, page } = session;
    page.setDefaultTimeout(15000);
    const shot = (name) => page.screenshot({ path: path.join(out, name + '.png') });
    const cdp = await page.context().newCDPSession(page);
    report.phase = 'seed';
    const data = await seed(session);
    await page.reload();
    await overview(page);
    await focusThenOverview(page, data.proj_id);
    await delay(2500);
    const observer = observe(page, session.apiBaseUrl);
    await shot('t0_initial');
    observer.phase(report.phase = 'visible');
    await storm(session, data, 240, 60000, async (started) => report.samples.push(await measure(session, cdp, started)));
    await shot('t65_visible');
    await app.evaluate(({ BrowserWindow }) => BrowserWindow.getAllWindows()[0].hide());
    assert.equal(await page.evaluate(() => document.hidden), true);
    observer.phase(report.phase = 'hidden');
    await storm(session, data, 50, 15000);
    assert.equal(await page.evaluate(() => document.hidden), true);
    observer.phase(report.phase = 'resume');
    await app.evaluate(({ BrowserWindow }) => BrowserWindow.getAllWindows()[0].showInactive());
    await delay(3000);
    assert.equal(await page.evaluate(() => document.hidden), false);
    await observer.drain();
    report.rpc = checkMetrics(report.samples, observer, data.proj_id);
    observer.phase(report.phase = 'interaction');
    report.chat = await checkInteraction(page, cdp, data, observer, shot);
    await observer.drain();
    assert.equal(observer.errors.length, 0, 'renderer or RPC error');
    report.phase = 'teardown';
  } finally {
    await session?.close();
    report.clean = (!session || !fs.existsSync(session.tmpRoot)) && verifyHostClean(before).clean;
    save();
  }
  assert(report.clean, 'host or temporary directory check failed');
  report.phase = 'complete';
  report.pass = true;
  save();
}

main().catch((error) => {
  // Never copy RPC payloads, renderer console output, or launch environments to evidence.
  const method = /^Core RPC ([a-z.]+) failed/.exec(error.message)?.[1];
  console.error(error.code === 'ERR_ASSERTION' ? error.message :
    method ? 'Core RPC failed: ' + method : 'BF684 run failed or blocked; check core and recorded phase');
  process.exitCode = error.exitCode || 1;
});

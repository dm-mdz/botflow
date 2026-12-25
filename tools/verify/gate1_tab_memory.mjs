#!/usr/bin/env node
/**
 * BF-710 Gate 1: 30-Round Tab-Switch Renderer Memory Redline (ZERO Forced GC).
 *
 * Strictly enforces DAO-125 / shu-code-prepack-funnel-soak / QA #40735 P1.2:
 *   - NO `--expose-gc`, ZERO `global.gc()` / forced GC calls.
 *   - Launches Electron FIRST via `launchDesktopElectron({ repoRoot, coreBin })` and seeds
 *     1 project + 3 bots + 1 group conv + 20 messages DIRECTLY into THAT exact Electron-owned core
 *     via `electron.rpc(...)`, verifying `window.bfHost.apiBaseUrl === electron.apiBaseUrl` and
 *     confirming the seeded project card is rendered in UI.
 *   - Real UI nav/tab selectors from `ActivityRail.svelte` / `rail-items.ts`:
 *       Files -> `[data-testid="rail-files-btn"]` => `[data-testid="files-pane"]`
 *       Tasks -> `[data-testid="rail-tasks-btn"]` => `[data-testid="tasks-pane"]`
 *       Tools -> `[data-testid="rail-tools-btn"]` => `[data-testid="tools-plugins-pane"]`
 *       Usage -> `[data-testid="rail-usage-btn"]` => `[data-testid="usage-pane"]`
 *       Home  -> `[data-testid="rail-project-avatar-btn"]` => `[data-testid="home-pane"]`
 *   - FAIL CLOSED (throws / status="FAIL") if ANY tab selector is missing, click fails, or active
 *     pane fails to become visible (NEVER silent return false!).
 *   - 5 warmup rounds -> baseline RSS & JS Heap -> 30 continuous rounds sampling every 5 rounds
 *     -> 3s natural post-drain settle (NO forced GC).
 *   - FAIL if linear slope > 0.5 MB/round OR delta_rss_mb > 30.0 OR delta_heap_mb > 18.0 OR pageerror > 0.
 */
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { setTimeout as delay } from 'node:timers/promises';
import { parseArgs } from 'node:util';

const REPO_ROOT = fileURLToPath(new URL('../../', import.meta.url));
const MB = 1024 * 1024;
const MAX_SLOPE_MB_PER_ROUND = 0.5;
const MAX_DELTA_RSS_MB = 30.0;
const MAX_DELTA_HEAP_MB = 18.0;

const TABS = Object.freeze([
  { name: 'Files', btn: '[data-testid="rail-files-btn"]', pane: '[data-testid="files-pane"]' },
  { name: 'Tasks', btn: '[data-testid="rail-tasks-btn"]', pane: '[data-testid="tasks-pane"]' },
  { name: 'Tools', btn: '[data-testid="rail-tools-btn"]', pane: '[data-testid="tools-plugins-pane"]' },
  { name: 'Usage', btn: '[data-testid="rail-usage-btn"]', pane: '[data-testid="usage-pane"]' },
  { name: 'Home', btn: '[data-testid="rail-project-avatar-btn"]', pane: '[data-testid="home-pane"]' },
]);

function linearSlope(points) {
  const n = points.length;
  if (n < 2) return 0;
  let sumX = 0;
  let sumY = 0;
  let sumXY = 0;
  let sumXX = 0;
  for (const [x, y] of points) {
    sumX += x;
    sumY += y;
    sumXY += x * y;
    sumXX += x * x;
  }
  const denom = n * sumXX - sumX * sumX;
  return denom === 0 ? 0 : (n * sumXY - sumX * sumY) / denom;
}

async function sampleRendererMemory(app, page, cdp) {
  let rssMb = 0;
  try {
    const proc = await app.evaluate(({ app: electronApp, BrowserWindow }) => {
      const win = BrowserWindow.getAllWindows()[0];
      const pid = win?.webContents?.getOSProcessId?.();
      const metrics = electronApp.getAppMetrics() || [];
      if (pid) {
        const hit = metrics.find((m) => m.pid === pid);
        if (hit) return hit;
      }
      return metrics.find((m) => m.type === 'Tab' || m.type === 'Renderer') || null;
    });
    const wsKb = Number(proc?.memory?.workingSetSize || 0);
    rssMb = wsKb / 1024;
  } catch {
    /* fallback below */
  }
  let heapMb = await page.evaluate(() => {
    const pm = performance && performance.memory;
    return pm ? Number(pm.usedJSHeapSize || 0) / (1024 * 1024) : 0;
  });
  if (heapMb <= 0 && cdp) {
    try {
      const h = await cdp.send('Runtime.getHeapUsage');
      heapMb = Number(h?.usedSize || 0) / MB;
    } catch {
      /* ignore */
    }
  }
  return { rssMb: Number(rssMb.toFixed(2)), heapMb: Number(heapMb.toFixed(2)) };
}

async function clickTabStrict(page, tab) {
  const btn = page.locator(tab.btn).first();
  const count = await btn.count();
  if (count === 0) {
    throw new Error(`Gate 1 FAIL_CLOSED: missing nav button for tab '${tab.name}' (${tab.btn})`);
  }
  await btn.waitFor({ state: 'visible', timeout: 5000 });
  await btn.click({ timeout: 5000 });
  const pane = page.locator(tab.pane).first();
  await pane.waitFor({ state: 'visible', timeout: 5000 });
}

async function main() {
    const { values } = parseArgs({
    options: {
      rounds: { type: 'string', default: '30' },
      warmup: { type: 'string', default: '5' },
      'core-bin': { type: 'string', default: '' },
      'repo-root': { type: 'string', default: '' },
      json: { type: 'boolean', default: false },
      'self-check': { type: 'boolean', default: false },
    },
  });

  if (values['self-check']) {
    const info = {
      gate: 'gate1_tab_memory',
      no_forced_gc: true,
      max_slope_mb_per_round: MAX_SLOPE_MB_PER_ROUND,
      max_delta_rss_mb: MAX_DELTA_RSS_MB,
      max_delta_heap_mb: MAX_DELTA_HEAP_MB,
      tabs: TABS.map((t) => ({ name: t.name, btn: t.btn, pane: t.pane })),
      status: 'READY',
    };
    console.log(JSON.stringify(info));
    return 0;
  }

  const { launchDesktopElectron } = await import(
    '../../test/e2e_desktop/playwright/lib/electron_launcher.mjs'
  );
  const { BlockedError, snapshotHostDirs, verifyHostClean } = await import(
    '../../test/e2e_desktop/playwright/lib/isolated_core.mjs'
  );

  const rounds = Math.max(5, Number(values.rounds) || 30);
  const warmup = Math.max(1, Number(values.warmup) || 5);
  const repoRoot = values['repo-root'] ? path.resolve(values['repo-root']) : REPO_ROOT;
  const coreBin = values['core-bin'] || process.env.BOTFLOW_CORE_BIN || undefined;
  const beforeHost = snapshotHostDirs();
  const workParent = fs.mkdtempSync(path.join(os.tmpdir(), 'bf-gate1-proj-'));
  let electron = null;
  let cdp = null;
  const pageErrors = [];
  let report = null;
  let exitCode = 1;

  try {
    if (coreBin && !fs.existsSync(coreBin)) {
      throw new BlockedError(`BLOCKED: specified --core-bin does not exist: ${coreBin}`);
    }
    // 1) Launch real headless Electron WITHOUT --expose-gc (ZERO forced GC!)
    //    Electron owns its isolated core; we seed THAT EXACT core via electron.rpc(...)!
    electron = await launchDesktopElectron({
      repoRoot,
      coreBin,
    });
    const { app, page } = electron;
    page.on('pageerror', (err) => pageErrors.push(String(err)));
    cdp = await page.context().newCDPSession(page);

    // 2) Seed 1 project + 3 bots + 1 group conv + 20 messages directly into Electron's core
    const workDir = path.join(workParent, 'proj-gate1');
    fs.mkdirSync(workDir, { recursive: true });
    const proj = await electron.rpc('chat.proj.create', {
      name: 'Gate1-Mem',
      work_dir: workDir,
      workspace_path: workDir,
    });
    const projId = Number(proj?.id ?? proj?.proj_id ?? proj?.proj?.id);
    if (!Number.isSafeInteger(projId) || projId <= 0) {
      throw new Error(`Gate 1 FAIL_CLOSED: invalid seeded projId from chat.proj.create: ${JSON.stringify(proj)}`);
    }

    const botIds = [];
    for (let i = 0; i < 3; i += 1) {
      const b = await electron.rpc('chat.bot.create', {
        proj_id: projId,
        name: `Gate1-Bot-${i}`,
        role: 'worker',
        vendor: 'claude',
        model: '',
        perm_mode: 'default',
      });
      const bid = Number(b?.id ?? b?.bot_id ?? b?.bot?.id);
      if (!Number.isSafeInteger(bid) || bid <= 0) {
        throw new Error(`Gate 1 FAIL_CLOSED: invalid seeded botId: ${JSON.stringify(b)}`);
      }
      botIds.push(bid);
    }

    const conv = await electron.rpc('chat.conv.create', {
      proj_id: projId,
      title: 'Gate1-Group',
      kind: 'named_group',
      is_group: true,
      bots: botIds,
      member_bot_ids: botIds,
    });
    const convId = Number(conv?.id ?? conv?.conv_id ?? conv?.conv?.id);
    if (!Number.isSafeInteger(convId) || convId <= 0) {
      throw new Error(`Gate 1 FAIL_CLOSED: invalid seeded convId: ${JSON.stringify(conv)}`);
    }

    for (let i = 0; i < 20; i += 1) {
      await electron.rpc('chat.msg.send', {
        conv_id: convId,
        client_msg_id: `g1-msg-${i}`,
        sender_type: 'human',
        text: `Gate 1 memory message ${i}`,
        body_text: `Gate 1 memory message ${i}`,
        wake: false,
      });
    }

    // 3) Reload renderer so it hydrates the seeded dataset, verify EXACT core identity & UI visibility
    await page.reload({ waitUntil: 'domcontentloaded' });
    const hostInfo = await page.evaluate(() => ({
      apiBaseUrl: window.bfHost?.apiBaseUrl || '',
      hidden: document.hidden,
    }));
    if (hostInfo.apiBaseUrl !== electron.apiBaseUrl) {
      throw new Error(
        `Gate 1 FAIL_CLOSED: core mismatch renderer=${hostInfo.apiBaseUrl} vs seeded=${electron.apiBaseUrl}`,
      );
    }
    if (hostInfo.hidden !== false) {
      throw new Error(`Gate 1 FAIL_CLOSED: renderer document.hidden=${hostInfo.hidden} (expected false)`);
    }

    // Confirm seeded project exists on THAT core and renders in Home pane
    const projList = await electron.rpc('chat.proj.list', {});
    const projArr = projList?.items ?? projList?.projects ?? projList ?? [];
    const projFound = Array.isArray(projArr) && projArr.some((p) => Number(p?.id) === projId);
    if (!projFound) {
      throw new Error(`Gate 1 FAIL_CLOSED: seeded projId=${projId} not found in electron.rpc(chat.proj.list)`);
    }

    await clickTabStrict(page, TABS[4]); // Home
    await page.locator(`[data-testid="home-project-card-${projId}"]`).first().waitFor({
      state: 'visible',
      timeout: 15000,
    });

    // 4) Warmup + 30 measured rounds across all 5 real tabs (strict view-transition assertions!)
    let tabsSwitched = 0;
    for (let r = 0; r < warmup; r += 1) {
      for (const tab of TABS) {
        await clickTabStrict(page, tab);
        tabsSwitched += 1;
      }
    }
    await delay(500);
    const baseline = await sampleRendererMemory(app, page, cdp);
    const rssPoints = [[0, baseline.rssMb]];
    const heapPoints = [[0, baseline.heapMb]];

    for (let r = 1; r <= rounds; r += 1) {
      for (const tab of TABS) {
        await clickTabStrict(page, tab);
        tabsSwitched += 1;
      }
      if (r % 5 === 0) {
        const s = await sampleRendererMemory(app, page, cdp);
        rssPoints.push([r, s.rssMb]);
        heapPoints.push([r, s.heapMb]);
      }
    }

    // 5) Natural 3s post-drain settle (NO forced GC)
    await delay(3000);
    const finalMem = await sampleRendererMemory(app, page, cdp);
    const rssSlope = Number(linearSlope(rssPoints).toFixed(4));
    const heapSlope = Number(linearSlope(heapPoints).toFixed(4));
    const deltaRssMb = Number((finalMem.rssMb - baseline.rssMb).toFixed(2));
    const deltaHeapMb = Number((finalMem.heapMb - baseline.heapMb).toFixed(2));

    const failures = [];
    if (baseline.rssMb <= 0 || finalMem.rssMb <= 0) {
      failures.push(`invalid_rss_metrics baseline=${baseline.rssMb} final=${finalMem.rssMb}`);
    }
    if (rssSlope > MAX_SLOPE_MB_PER_ROUND) {
      failures.push(`rss_slope=${rssSlope} > ${MAX_SLOPE_MB_PER_ROUND} MB/round`);
    }
    if (heapSlope > MAX_SLOPE_MB_PER_ROUND) {
      failures.push(`heap_slope=${heapSlope} > ${MAX_SLOPE_MB_PER_ROUND} MB/round`);
    }
    if (deltaRssMb > MAX_DELTA_RSS_MB) {
      failures.push(`delta_rss_mb=${deltaRssMb} > ${MAX_DELTA_RSS_MB}`);
    }
    if (deltaHeapMb > MAX_DELTA_HEAP_MB) {
      failures.push(`delta_heap_mb=${deltaHeapMb} > ${MAX_DELTA_HEAP_MB}`);
    }
    if (pageErrors.length > 0) {
      failures.push(`pageerrors=${pageErrors.length}`);
    }

    report = {
      gate: 'gate1_tab_memory',
      no_forced_gc: true,
      core_api_base_url: electron.apiBaseUrl,
      seeded_proj_id: projId,
      tabs_switched: tabsSwitched,
      rounds,
      warmup,
      baseline,
      final: finalMem,
      rss_slope_mb_per_round: rssSlope,
      heap_slope_mb_per_round: heapSlope,
      delta_rss_mb: deltaRssMb,
      delta_heap_mb: deltaHeapMb,
      page_errors: pageErrors,
      status: failures.length === 0 ? 'PASS' : 'FAIL',
      failures,
    };
    exitCode = failures.length === 0 ? 0 : 1;
  } catch (err) {
    const isBlocked = err instanceof BlockedError || err?.name === 'BlockedError';
    const errMsg = String(err?.message || err);
    report = {
      gate: 'gate1_tab_memory',
      no_forced_gc: true,
      status: isBlocked ? 'BLOCKED' : 'FAIL',
      error: errMsg,
      failures: [errMsg],
    };
    exitCode = isBlocked ? 3 : 1;
  } finally {
    if (cdp) await cdp.detach().catch(() => {});
    if (electron?.close) await electron.close().catch(() => {});
    try {
      fs.rmSync(workParent, { recursive: true, force: true });
    } catch (rmErr) {
      const rmMsg = `cleanup_workParent_failed: ${String(rmErr?.message || rmErr)}`;
      console.error('[gate1] CLEANUP ERROR:', rmMsg);
      if (!report) {
        report = { gate: 'gate1_tab_memory', no_forced_gc: true, status: 'FAIL', failures: [] };
      }
      if (!Array.isArray(report.failures)) report.failures = [];
      report.failures.push(rmMsg);
      report.status = 'FAIL';
      exitCode = 1;
    }
  }

  if (!report) {
    report = {
      gate: 'gate1_tab_memory',
      no_forced_gc: true,
      status: 'FAIL',
      failures: ['missing_report'],
    };
    exitCode = 1;
  }

  let hostClean;
  try {
    hostClean = verifyHostClean(beforeHost);
  } catch (hcErr) {
    hostClean = { clean: false, diffs: [{ error: String(hcErr?.message || hcErr) }] };
  }
  if (!hostClean.clean) {
    console.error('[gate1] HOST POLLUTION DETECTED:', JSON.stringify(hostClean.diffs));
    report.host_clean = false;
    report.host_diffs = hostClean.diffs;
    report.status = 'FAIL';
    if (!Array.isArray(report.failures)) report.failures = [];
    report.failures.push(
      `host_pollution: ${hostClean.diffs.map((d) => d.dir || d.error || 'unknown').join(', ')}`,
    );
    exitCode = 1;
  } else {
    report.host_clean = true;
  }

  console.log(JSON.stringify(report, null, values.json ? 0 : 2));
  return exitCode;
}

process.exitCode = await main();

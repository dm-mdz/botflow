#!/usr/bin/env node
/**
 * BF-710 Gate 2: Follower Idle RPC Storm Redline (REAL Paired Primary + Follower Cores).
 *
 * Strictly enforces QA #40735 P1.2:
 *   - Starts an isolated real Primary core (`startIsolatedCore`) AND launches real headless
 *     Electron (`launchDesktopElectron`) with `BOTFLOW_SYNC_SEEDS=127.0.0.1:<primaryHttpPort>` so
 *     Electron's embedded core IS the paired Follower core.
 *   - Pairs both cores via real sensitive `dev.cluster.enroll` (same account & passphrase),
 *     sets Primary tier=30 (`dev.node.update`) + `preferred_primary` (`dev.cluster.policy_set`),
 *     and asserts REAL cluster convergence:
 *       * Primary `dev.cluster.status`: `role === 'PRIMARY'`, `primary_device_id === primaryDevId`
 *       * Electron Follower `dev.cluster.status`: `role === 'FOLLOWER_SYNCED'`,
 *         `primary_device_id === primaryDevId`, `local_device_id !== primaryDevId`
 *       * Both devices online in `dev.node.list`
 *       * Renderer `window.bfHost.apiBaseUrl === electron.apiBaseUrl` (observing the paired Follower!)
 *   - Seeds project/bot/conv and injects 10 rapid sync mutations (5 messages + 5 tasks) ON Primary,
 *     verifies M3 sync delivery to Follower, waits settleMs (2s), then observes a 15s pure idle
 *     window intercepting ALL HTTP POST /rpc requests from Electron renderer.
 *
 * FAIL if:
 *   - pairing or sync fails (FAIL CLOSED)
 *   - task.decision.list > 0
 *   - chat.msg.list > 0
 *   - total background /rpc POSTs > 2 in 15s
 */
import crypto from 'node:crypto';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { setTimeout as delay } from 'node:timers/promises';
import { parseArgs } from 'node:util';

const REPO_ROOT = fileURLToPath(new URL('../../', import.meta.url));
const MAX_IDLE_RPCS = 2;

function extractRpcName(req) {
  try {
    const url = new URL(req.url());
    const fromQuery = url.searchParams.get('method') || url.searchParams.get('rpc');
    if (fromQuery) return fromQuery;
  } catch {
    /* ignore */
  }
  try {
    const body = req.postDataJSON();
    return String(body?.method || body?.rpc || body?.cmd || 'unknown');
  } catch {
    return 'unknown';
  }
}

async function waitUntil(fn, timeoutMs, label) {
  const deadline = Date.now() + timeoutMs;
  let lastErr = null;
  while (Date.now() < deadline) {
    try {
      const val = await fn();
      if (val) return val;
    } catch (err) {
      lastErr = err;
    }
    await delay(250);
  }
  throw new Error(`Timed out after ${timeoutMs}ms waiting for ${label}${lastErr ? `: ${lastErr.message}` : ''}`);
}

async function main() {
  const { values } = parseArgs({
    options: {
      'window-ms': { type: 'string', default: '15000' },
      'settle-ms': { type: 'string', default: '2000' },
      'core-bin': { type: 'string', default: '' },
      'repo-root': { type: 'string', default: '' },
      json: { type: 'boolean', default: false },
      'self-check': { type: 'boolean', default: false },
    },
  });

  if (values['self-check']) {
    console.log(
      JSON.stringify({
        gate: 'gate2_follower_idle_storm',
        window_ms: Number(values['window-ms']) || 15000,
        max_idle_rpcs: MAX_IDLE_RPCS,
        forbidden_idle_rpcs: ['task.decision.list', 'chat.msg.list'],
        requires_real_pairing: true,
        status: 'READY',
      }),
    );
    return 0;
  }

  const { launchDesktopElectron } = await import(
    '../../test/e2e_desktop/playwright/lib/electron_launcher.mjs'
  );
  const { BlockedError, snapshotHostDirs, startIsolatedCore, verifyHostClean } = await import(
    '../../test/e2e_desktop/playwright/lib/isolated_core.mjs'
  );

  const windowMs = Math.max(1000, Number(values['window-ms']) || 15000);
  const settleMs = Math.max(500, Number(values['settle-ms']) || 2000);
  const repoRoot = values['repo-root'] ? path.resolve(values['repo-root']) : REPO_ROOT;
  const coreBin = values['core-bin'] || process.env.BOTFLOW_CORE_BIN || undefined;
  const beforeHost = snapshotHostDirs();
  const workParent = fs.mkdtempSync(path.join(os.tmpdir(), 'bf-gate2-storm-'));
  let primaryCore = null;
  let electron = null;
  const prevSyncSeeds = process.env.BOTFLOW_SYNC_SEEDS;
  let report = null;
  let exitCode = 1;

  try {
    if (coreBin && !fs.existsSync(coreBin)) {
      throw new BlockedError(`BLOCKED: specified --core-bin does not exist: ${coreBin}`);
    }
    // 1) Start isolated real Primary core and enroll account with SERVER tier + preferred_primary
    primaryCore = await startIsolatedCore({ repoRoot, coreBin });
    const acct = `gate2-pair-${Date.now()}@bf.local`;
    const pass = `Pass!${crypto.randomBytes(8).toString('hex')}`;
    await primaryCore.rpc(
      'dev.cluster.enroll',
      { action: 'login', account_name: acct, passphrase: pass },
      { sensitive: true },
    );
    const primInitStatus = await primaryCore.rpc('dev.cluster.status', {});
    const primaryDevId = String(primInitStatus?.local_device_id || '');
    if (!primaryDevId) {
      throw new Error(`Gate 2 FAIL_CLOSED: Primary missing local_device_id: ${JSON.stringify(primInitStatus)}`);
    }
    await primaryCore.rpc('dev.node.update', { device_id: primaryDevId, role_tier: 30 });
    await primaryCore.rpc('dev.cluster.policy_set', {
      policy_mode: 'preferred_primary',
      preferred_primary_id: primaryDevId,
      outage_timeout_sec: 300,
    });

    // 2) Launch Electron seeded with Primary's HTTP port -> Electron's core becomes paired Follower
    process.env.BOTFLOW_SYNC_SEEDS = `127.0.0.1:${primaryCore.httpPort}`;
    try {
      electron = await launchDesktopElectron({ repoRoot, coreBin });
    } finally {
      if (prevSyncSeeds === undefined) delete process.env.BOTFLOW_SYNC_SEEDS;
      else process.env.BOTFLOW_SYNC_SEEDS = prevSyncSeeds;
    }
    const { page } = electron;

    const rendererBase = await page.evaluate(() => window.bfHost?.apiBaseUrl || '');
    if (rendererBase !== electron.apiBaseUrl) {
      throw new Error(
        `Gate 2 FAIL_CLOSED: renderer not attached to Follower core (renderer=${rendererBase} vs follower=${electron.apiBaseUrl})`,
      );
    }

    // 3) Enroll Electron's Follower core into the exact same account -> real M3 pairing & role convergence
    await electron.rpc(
      'dev.cluster.enroll',
      { action: 'login', account_name: acct, passphrase: pass },
      { sensitive: true },
    );

    const paired = await waitUntil(
      async () => {
        const fSt = await electron.rpc('dev.cluster.status', {});
        const pSt = await primaryCore.rpc('dev.cluster.status', {});
        const pNodesRes = await primaryCore.rpc('dev.node.list', {});
        const nodes = pNodesRes?.items ?? pNodesRes?.nodes ?? [];
        const onlineIds = new Set(
          (Array.isArray(nodes) ? nodes : [])
            .filter((n) => n && (n.online === true || Number(n.online) === 1))
            .map((n) => String(n.device_id || '')),
        );
        const fDev = String(fSt?.local_device_id || '');
        const pRole = String(pSt?.role || '').toUpperCase();
        const fRole = String(fSt?.role || '').toUpperCase();
        const isPrimaryOk = pRole === 'PRIMARY' && String(pSt?.primary_device_id || '') === primaryDevId;
        const isFollowerOk =
          fDev !== '' &&
          fDev !== primaryDevId &&
          fRole === 'FOLLOWER_SYNCED' &&
          String(fSt?.primary_device_id || '') === primaryDevId;
        if (isPrimaryOk && isFollowerOk && onlineIds.has(primaryDevId) && onlineIds.has(fDev)) {
          return { primaryDevId, followerDevId: fDev, primaryRole: pRole, followerRole: fRole };
        }
        return null;
      },
      20000,
      'real Primary<->Follower pairing & FOLLOWER_SYNCED convergence',
    );

    // 4) Seed project/bot/conv ON Primary and verify M3 sync delivers it to paired Follower
    const workDir = path.join(workParent, 'proj-gate2');
    fs.mkdirSync(workDir, { recursive: true });
    const proj = await primaryCore.rpc('chat.proj.create', {
      name: 'Gate2-Storm',
      work_dir: workDir,
      workspace_path: workDir,
    });
    const projId = Number(proj?.id ?? proj?.proj_id ?? proj?.proj?.id);
    const bot = await primaryCore.rpc('chat.bot.create', {
      proj_id: projId,
      name: 'Gate2-Bot',
      role: 'worker',
      vendor: 'claude',
      model: '',
      perm_mode: 'default',
    });
    const botId = Number(bot?.id ?? bot?.bot_id ?? bot?.bot?.id);
    const conv = await primaryCore.rpc('chat.conv.create', {
      proj_id: projId,
      title: 'Gate2-Group',
      kind: 'named_group',
      is_group: true,
      bots: [botId],
      member_bot_ids: [botId],
    });
    const convId = Number(conv?.id ?? conv?.conv_id ?? conv?.conv?.id);

    const followerProjId = await waitUntil(
      async () => {
        const res = await electron.rpc('chat.proj.list', {});
        const items = res?.items ?? res?.projects ?? res ?? [];
        const hit = Array.isArray(items) && items.find((p) => p?.name === 'Gate2-Storm');
        return hit ? Number(hit.id) : null;
      },
      12000,
      'M3 sync of Gate2-Storm project from Primary to paired Follower',
    );

    await page.reload({ waitUntil: 'domcontentloaded' });
    await page.locator('[data-testid="rail-project-avatar-btn"]').first().waitFor({
      state: 'visible',
      timeout: 15000,
    });

    // 5) Inject 10 rapid sync events (5 messages + 5 tasks) ON Primary -> M3 sync -> Follower -> Electron
    for (let i = 0; i < 5; i += 1) {
      await primaryCore.rpc('chat.msg.send', {
        conv_id: convId,
        client_msg_id: `g2-msg-${i}`,
        sender_type: 'human',
        text: `Gate 2 burst ${i}`,
        body_text: `Gate 2 burst ${i}`,
        wake: false,
      });
      await primaryCore.rpc('task.create', {
        proj_id: projId,
        title: `Gate2-Task-${i}`,
        bot_id: botId,
        assignee_bot_id: botId,
        desc: 'Gate 2 burst task',
        accept_criteria: 'None',
      });
    }

    await waitUntil(
      async () => {
        const tl = await electron.rpc('task.list', { proj_id: followerProjId });
        const tasks = tl?.tasks ?? tl?.items ?? [];
        return Array.isArray(tasks) && tasks.length >= 5;
      },
      12000,
      'M3 sync of 5 burst tasks to paired Follower',
    );

    await delay(settleMs);

    // 6) Observe pure idle window on Electron renderer connected to the paired Follower core
    let observing = true;
    const rpcCounts = {};
    let totalIdleRpcs = 0;
    const onRequest = (req) => {
      if (!observing) return;
      if (req.method() !== 'POST') return;
      if (!req.url().includes('/rpc')) return;
      const name = extractRpcName(req);
      rpcCounts[name] = (rpcCounts[name] || 0) + 1;
      totalIdleRpcs += 1;
    };
    page.on('request', onRequest);
    await delay(windowMs);
    observing = false;
    page.off('request', onRequest);

    const decisionListCount = rpcCounts['task.decision.list'] || 0;
    const msgListCount = rpcCounts['chat.msg.list'] || 0;
    const failures = [];
    if (decisionListCount > 0) failures.push(`task.decision.list=${decisionListCount} > 0`);
    if (msgListCount > 0) failures.push(`chat.msg.list=${msgListCount} > 0`);
    if (totalIdleRpcs > MAX_IDLE_RPCS) {
      failures.push(`total_idle_rpcs=${totalIdleRpcs} > ${MAX_IDLE_RPCS}`);
    }

    report = {
      gate: 'gate2_follower_idle_storm',
      pairing_verified: true,
      primary_device_id: paired.primaryDevId,
      follower_device_id: paired.followerDevId,
      primary_role: paired.primaryRole,
      follower_role: paired.followerRole,
      follower_api_base_url: electron.apiBaseUrl,
      window_ms: windowMs,
      total_idle_rpcs: totalIdleRpcs,
      rpc_counts: rpcCounts,
      status: failures.length === 0 ? 'PASS' : 'FAIL',
      failures,
    };
    exitCode = failures.length === 0 ? 0 : 1;
  } catch (err) {
    const isBlocked = err instanceof BlockedError || err?.name === 'BlockedError';
    const errMsg = String(err?.message || err);
    report = {
      gate: 'gate2_follower_idle_storm',
      status: isBlocked ? 'BLOCKED' : 'FAIL',
      error: errMsg,
      failures: [errMsg],
    };
    exitCode = isBlocked ? 3 : 1;
  } finally {
    if (prevSyncSeeds === undefined) delete process.env.BOTFLOW_SYNC_SEEDS;
    else process.env.BOTFLOW_SYNC_SEEDS = prevSyncSeeds;
    if (electron?.close) await electron.close().catch(() => {});
    if (primaryCore?.stop) await primaryCore.stop().catch(() => {});
    try {
      fs.rmSync(workParent, { recursive: true, force: true });
    } catch (rmErr) {
      const rmMsg = `cleanup_workParent_failed: ${String(rmErr?.message || rmErr)}`;
      console.error('[gate2] CLEANUP ERROR:', rmMsg);
      if (!report) {
        report = { gate: 'gate2_follower_idle_storm', status: 'FAIL', failures: [] };
      }
      if (!Array.isArray(report.failures)) report.failures = [];
      report.failures.push(rmMsg);
      report.status = 'FAIL';
      exitCode = 1;
    }
  }

  if (!report) {
    report = {
      gate: 'gate2_follower_idle_storm',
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
    console.error('[gate2] HOST POLLUTION DETECTED:', JSON.stringify(hostClean.diffs));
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

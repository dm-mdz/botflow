import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import {
  assertReceiptClean,
  attachErrorMirror,
  createMirrorMetrics,
  formatGuiReceipt,
  writeGuiReceipt,
} from './lib/gui_e2e_mirrors.mjs';
import {
  BlockedError,
  snapshotHostDirs,
  startIsolatedCore,
  verifyHostClean,
} from './lib/isolated_core.mjs';
import { launchDesktopElectron, launchIpadElectron } from './lib/electron_launcher.mjs';
import { buildContactSheet } from './lib/contact_sheet.mjs';
import { runDesktopGoldenJourneys, seedGoldenWorkspace } from './journeys/desktop_golden.mjs';
import { runIpadGoldenJourneys } from './journeys/ipad_golden.mjs';

const THIS_DIR = path.dirname(fileURLToPath(import.meta.url));
const REPO_ROOT = path.resolve(THIS_DIR, '..', '..', '..');

function parseArgs(argv) {
  let mode = 'all';
  let outDir = path.join(os.tmpdir(), 'bf656_e2e_out');
  for (let i = 0; i < argv.length; i += 1) {
    if (argv[i] === '--mode' && argv[i + 1]) mode = argv[++i];
    else if (argv[i] === '--out-dir' && argv[i + 1]) outDir = argv[++i];
  }
  if (!['desktop', 'ipad', 'all'].includes(mode)) {
    throw new Error(`Invalid --mode "${mode}" (expected desktop | ipad | all)`);
  }
  return { mode, outDir: path.resolve(outDir) };
}

async function main() {
  const { mode, outDir } = parseArgs(process.argv.slice(2));
  fs.mkdirSync(outDir, { recursive: true });
  const shotsDir = path.join(outDir, 'shots');
  fs.mkdirSync(shotsDir, { recursive: true });

  const hostSnapBefore = snapshotHostDirs();
  const metrics = createMirrorMetrics({ runner: 'playwright', mode });
  const cleanupTasks = [];
  let signalFired = false;

  const runCleanups = async () => {
    while (cleanupTasks.length > 0) {
      const fn = cleanupTasks.pop();
      try { await fn(); } catch { /* best-effort teardown */ }
    }
  };

  for (const sig of ['SIGINT', 'SIGTERM']) {
    process.once(sig, () => {
      if (signalFired) return;
      signalFired = true;
      void runCleanups().finally(() => process.exit(130));
    });
  }

  try {
    if (mode === 'desktop' || mode === 'all') {
      const desk = await launchDesktopElectron({ repoRoot: REPO_ROOT });
      cleanupTasks.push(() => desk.close());
      const seed = await seedGoldenWorkspace(desk.rpc, path.join(desk.tmpRoot, 'proj_work'));
      const errMirror = attachErrorMirror(desk.page, metrics, { secretTokens: [desk.authToken] });
      try {
        await runDesktopGoldenJourneys({ page: desk.page, rpc: desk.rpc, metrics, outDir: shotsDir, seed });
      } finally {
        await errMirror.flush();
        errMirror.detach();
      }
      await desk.close();
      cleanupTasks.pop();
    }

    if (mode === 'ipad' || mode === 'all') {
      const core = await startIsolatedCore({ repoRoot: REPO_ROOT });
      let coreTeardown = null;
      const stopCoreOnce = async () => {
        if (!coreTeardown) coreTeardown = await core.stop();
        return coreTeardown;
      };
      cleanupTasks.push(stopCoreOnce);

      const seed = await seedGoldenWorkspace(core.rpc, path.join(core.tmpRoot, 'proj_work'));
      const ipad = await launchIpadElectron({ repoRoot: REPO_ROOT, core });
      cleanupTasks.push(() => ipad.close());

      const errMirror = attachErrorMirror(ipad.page, metrics, { secretTokens: [core.authToken] });
      try {
        await runIpadGoldenJourneys({ page: ipad.page, rpc: core.rpc, metrics, outDir: shotsDir, seed });
      } finally {
        await errMirror.flush();
        errMirror.detach();
      }

      await ipad.close();
      cleanupTasks.pop();
      await new Promise((r) => setTimeout(r, 400));
      const stopRes = await stopCoreOnce();
      cleanupTasks.pop();
      metrics.leakedBytesZero = stopRes.leakedBytesZero;
      metrics.coreExitCode = stopRes.exitCode;
      if (stopRes.exitCode !== 0) {
        throw new Error(`Isolated botflow-core exited with non-zero code ${stopRes.exitCode}`);
      }
      if (!stopRes.leakedBytesZero) {
        throw new Error(`Isolated botflow-core teardown did not report leaked_bytes=0: ${stopRes.stderrTail}`);
      }
    }

    const hostCheck = verifyHostClean(hostSnapBefore);
    metrics.hostClean = hostCheck.clean;
    if (!hostCheck.clean) {
      throw new Error(`Host pollution detected: ${JSON.stringify(hostCheck.diffs)}`);
    }

    const contactSheetPath = path.join(outDir, 'bf656_contact_sheet.png');
    const sheet = buildContactSheet(metrics.screenshots, contactSheetPath, { cols: 3 });
    metrics.contactSheet = { path: sheet.outPath, width: sheet.width, height: sheet.height, tiles: sheet.tiles };
    const blankTiles = sheet.tiles.filter((t) => !t.nonBlack || !t.nonFlat);
    if (blankTiles.length > 0) {
      throw new Error(`Blank or black screenshot tiles detected: ${JSON.stringify(blankTiles)}`);
    }

    // LINT.IfChange(gui_3mirror_receipt)
    const receiptPath = path.join(outDir, 'bf656_playwright_e2e_receipt.json');
    const { receiptLine, sha12 } = writeGuiReceipt(metrics, receiptPath);
    assertReceiptClean(metrics);
    console.log(receiptLine);
    console.log(`contact_sheet=${contactSheetPath} tiles=${sheet.tiles.length} leaked_bytes_zero=${metrics.leakedBytesZero} host_clean=${metrics.hostClean} receipt_sha12=${sha12}`);
    // LINT.ThenChange(test/e2e_desktop/playwright/lib/gui_e2e_mirrors.mjs:gui_3mirror_receipt)
  } catch (err) {
    await runCleanups();
    if (err instanceof BlockedError || err?.exitCode === 3) {
      console.error(err.message);
      process.exit(3);
    }
    const receiptPath = path.join(outDir, 'bf656_playwright_e2e_receipt.json');
    try {
      const { receiptLine } = writeGuiReceipt(metrics, receiptPath);
      console.error(receiptLine);
      console.error(`partial_receipt=${receiptPath}`);
    } catch { /* ignore */ }
    console.error(err instanceof Error ? err.stack || err.message : String(err));
    process.exit(1);
  }
}

void main();

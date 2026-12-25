import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { execFileSync } from 'node:child_process';
import { fileURLToPath, pathToFileURL } from 'node:url';
import {
  BlockedError,
  ISOLATION_ENV_BASE,
  allocateEphemeralPort,
  callCoreRpc,
  makeIsolatedIpcPath,
  resolveCoreBinary,
  stageResourcesDir,
} from './isolated_core.mjs';

const THIS_DIR = path.dirname(fileURLToPath(import.meta.url));

export async function loadPlaywright() {
  try {
    const mod = await import('playwright-core');
    if (mod?._electron) return mod;
  } catch { /* fallback below */ }
  const customDir = process.env.BOTFLOW_PLAYWRIGHT_DIR;
  if (customDir) {
    for (const rel of ['index.mjs', 'index.js']) {
      const candidate = path.join(customDir, rel);
      if (fs.existsSync(candidate)) {
        const mod = await import(pathToFileURL(candidate).href);
        if (mod?._electron || mod?.default?._electron) return mod._electron ? mod : mod.default;
      }
    }
  }
  throw new BlockedError(
    'BLOCKED: playwright-core unavailable (run: corepack pnpm --dir test/e2e_desktop/playwright install --frozen-lockfile, or set BOTFLOW_PLAYWRIGHT_DIR)',
  );
}

function findCachedElectronZip() {
  const roots = process.platform === 'win32' && process.env.LOCALAPPDATA
    ? [path.join(process.env.LOCALAPPDATA, 'electron', 'Cache')]
    : [path.join(process.env.XDG_CACHE_HOME || path.join(os.homedir(), '.cache'), 'electron'), path.join(os.homedir(), 'Library', 'Caches', 'electron')];
  const zipRe = process.platform === 'win32'
    ? /^electron-v[\d.]+-win32-x64\.zip$/i
    : process.platform === 'darwin'
      ? /^electron-v[\d.]+-darwin-(arm64|x64)\.zip$/i
      : /^electron-v[\d.]+-linux-x64\.zip$/i;
  for (const root of roots) {
    if (!fs.existsSync(root)) continue;
    const queue = [root];
    while (queue.length > 0) {
      const dir = queue.shift();
      let entries = [];
      try { entries = fs.readdirSync(dir, { withFileTypes: true }); } catch { continue; }
      for (const ent of entries) {
        const full = path.join(dir, ent.name);
        if (ent.isDirectory()) queue.push(full);
        else if (ent.isFile() && zipRe.test(ent.name)) return full;
      }
    }
  }
  return null;
}

function extractElectronZip(zipPath) {
  const stem = path.basename(zipPath, '.zip');
  const destDir = path.join(os.tmpdir(), 'bf-e2e-electron-cache', stem);
  const exeName = process.platform === 'win32' ? 'electron.exe' : process.platform === 'darwin' ? 'Electron.app/Contents/MacOS/Electron' : 'electron';
  const exePath = path.join(destDir, exeName);
  if (fs.existsSync(exePath)) return exePath;
  fs.mkdirSync(destDir, { recursive: true });
  if (process.platform === 'win32') {
    execFileSync('powershell', [
      '-NoProfile', '-NonInteractive', '-Command',
      `Expand-Archive -LiteralPath '${zipPath.replace(/'/g, "''")}' -DestinationPath '${destDir.replace(/'/g, "''")}' -Force`,
    ], { stdio: 'pipe', timeout: 120_000 });
  } else {
    execFileSync('unzip', ['-qo', zipPath, '-d', destDir], { stdio: 'pipe', timeout: 120_000 });
  }
  if (!fs.existsSync(exePath)) throw new BlockedError(`BLOCKED: extracted Electron archive missing binary at ${exePath}`);
  return exePath;
}

export function resolveElectronExe(repoRoot) {
  const binRel = process.platform === 'win32' ? 'electron.exe' : process.platform === 'darwin' ? 'Electron.app/Contents/MacOS/Electron' : 'electron';
  const direct = [
    process.env.BOTFLOW_ELECTRON_EXE || '',
    path.join(repoRoot, 'clients', 'desktop', 'shell', 'node_modules', 'electron', 'dist', binRel),
    path.join(repoRoot, 'node_modules', 'electron', 'dist', binRel),
  ].filter(Boolean);
  for (const p of direct) { if (fs.existsSync(p)) return path.resolve(p); }
  const zip = findCachedElectronZip();
  if (zip) return extractElectronZip(zip);
  throw new BlockedError('BLOCKED: Electron binary not found (set BOTFLOW_ELECTRON_EXE or populate Electron cache)');
}

async function waitForPageReady(page, checkFn, label, timeoutMs = 20000) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    try { const val = await page.evaluate(checkFn); if (val) return val; } catch { /* bootstrapping */ }
    await new Promise((r) => setTimeout(r, 150));
  }
  throw new Error(`Timed out waiting for ${label}`);
}

export async function launchDesktopElectron({ repoRoot, coreBin }) {
  const pw = await loadPlaywright();
  const electronExe = resolveElectronExe(repoRoot);
  const resolvedCore = coreBin || resolveCoreBinary(repoRoot);
  const shellEntryJs = path.join(repoRoot, 'clients', 'desktop', 'shell', 'dist', 'common', 'electron-entry.js');
  if (!fs.existsSync(shellEntryJs)) throw new BlockedError(`BLOCKED: missing built shell dist at ${shellEntryJs}`);

  const tmpRoot = fs.mkdtempSync(path.join(os.tmpdir(), 'bf-e2e-desk-'));
  const dataDir = path.join(tmpRoot, 'data'), userDataDir = path.join(tmpRoot, 'userData'), resourcesDir = path.join(tmpRoot, 'resources');
  fs.mkdirSync(dataDir, { recursive: true });
  fs.mkdirSync(userDataDir, { recursive: true });
  stageResourcesDir(repoRoot, resolvedCore, resourcesDir);

  const tcpPort = await allocateEphemeralPort();
  const httpPort = await allocateEphemeralPort(new Set([41688, 41689, 41690, tcpPort]));
  const ipcPath = makeIsolatedIpcPath(tmpRoot);

  const app = await pw._electron.launch({
    executablePath: electronExe,
    args: [shellEntryJs, '--data-dir', dataDir, '--port', String(tcpPort), '--http-port', String(httpPort), '--ipc', ipcPath],
    env: {
      ...process.env, ...ISOLATION_ENV_BASE,
      BOTFLOW_E2E_NO_VENDOR_CLI: '1',
      BOTFLOW_RESOURCES_DIR: resourcesDir, BOTFLOW_USER_DATA_DIR: userDataDir, BOTFLOW_DATA_DIR: dataDir,
      BOTFLOW_QUIT_ON_CLOSE: '1', BOTFLOW_E2E_BACKGROUND: '1',
    },
    timeout: 30_000,
  });

  const page = await app.firstWindow({ timeout: 30_000 });
  await page.waitForLoadState('domcontentloaded');
  const meta = await waitForPageReady(
    page,
    () => (window.bfHost?.apiBaseUrl && window.bfHost?.authToken ? { apiBaseUrl: window.bfHost.apiBaseUrl, authToken: window.bfHost.authToken, hidden: document.hidden } : null),
    'Desktop window.bfHost boot',
  );
  if (meta.hidden !== false) {
    await app.close();
    throw new Error(`Desktop E2E invariant violated: document.hidden=${meta.hidden} (expected false)`);
  }

  const deadline = Date.now() + 15_000;
  while (Date.now() < deadline) {
    try { await callCoreRpc(meta.apiBaseUrl, meta.authToken, 'dm.ping', {}); break; } catch { await new Promise((r) => setTimeout(r, 150)); }
  }

  const close = async () => {
    try { await app.close(); } catch { /* ignore */ }
    await new Promise((r) => setTimeout(r, 400));
    try { fs.rmSync(tmpRoot, { recursive: true, force: true }); } catch { /* ignore */ }
  };

  return {
    app, page, tmpRoot, dataDir, userDataDir, tcpPort, httpPort, apiBaseUrl: meta.apiBaseUrl, authToken: meta.authToken,
    rpc: (method, params, opts) => callCoreRpc(meta.apiBaseUrl, meta.authToken, method, params, opts),
    close,
  };
}

export async function launchIpadElectron({ repoRoot, core }) {
  const pw = await loadPlaywright();
  const electronExe = resolveElectronExe(repoRoot);
  const uiIndexPath = path.join(repoRoot, 'clients', 'desktop', 'ui', 'dist', 'index.html');
  const shimPath = path.join(repoRoot, 'clients', 'tablet_shell', 'bridge', 'bf_tablet_host_shim.js');
  if (!fs.existsSync(uiIndexPath)) throw new BlockedError(`BLOCKED: missing ${uiIndexPath}`);
  if (!fs.existsSync(shimPath)) throw new BlockedError(`BLOCKED: missing ${shimPath}`);

  const userDataDir = path.join(core.tmpRoot, 'ipad-userData');
  fs.mkdirSync(userDataDir, { recursive: true });
  const app = await pw._electron.launch({
    executablePath: electronExe,
    args: [path.join(THIS_DIR, 'ipad_host_entry.mjs')],
    env: {
      ...process.env, ...ISOLATION_ENV_BASE,
      BOTFLOW_USER_DATA_DIR: userDataDir, BOTFLOW_E2E_UI_INDEX: uiIndexPath, BOTFLOW_E2E_SHIM_PATH: shimPath,
      BOTFLOW_E2E_PRELOAD_PATH: path.join(THIS_DIR, 'ipad_preload.cjs'),
      BOTFLOW_E2E_API_BASE: core.apiBaseUrl, BOTFLOW_E2E_WS_URL: core.wsUrl, BOTFLOW_E2E_AUTH_TOKEN: core.authToken,
    },
    timeout: 30_000,
  });

  const page = await app.firstWindow({ timeout: 30_000 });
  await page.waitForLoadState('domcontentloaded');
  const meta = await waitForPageReady(
    page,
    () => (window.bfHost ? { isControlOnly: window.bfHost.isControlOnly, hostPlatform: window.bfHost.hostPlatform, openDirDialogType: typeof window.bfHost.openDirDialog, hidden: document.hidden } : null),
    'iPad ControlOnlyHost bf_tablet_host_shim boot',
  );
  if (meta.isControlOnly !== true || meta.hostPlatform !== 'ipad' || meta.openDirDialogType !== 'undefined' || meta.hidden !== false) {
    await app.close();
    throw new Error(`iPad E2E invariant violated: ${JSON.stringify(meta)}`);
  }
  return { app, page, meta, close: async () => { try { await app.close(); } catch { /* ignore */ } } };
}

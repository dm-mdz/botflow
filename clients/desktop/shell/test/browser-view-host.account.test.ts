import { EventEmitter } from 'node:events';
import fs from 'node:fs'; import os from 'node:os'; import path from 'node:path'; import vm from 'node:vm';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { BrowserViewHost, PENDING_PARTITION_WIPES_FILE, readPendingPartitionWipes, type PartitionSessionLike } from '../common/browser-view-host.js';
import type { CoreChildLike } from '../common/core-supervisor.js';
import type { BrowserWindowLike, WebContentsViewLike } from '../common/index.js';
import { IPC_CHANNELS } from '../common/ipc-bridge.js';
import { bootstrapShell } from '../common/main.js';
import { createPreloadApi } from '../common/preload.js';
import { macPlatformAdapter } from '../plat/mac/window_mac.js';

const tmpDirs: string[] = [];
const mkTmp = (p: string) => { const d = fs.mkdtempSync(path.join(os.tmpdir(), p)); tmpDirs.push(d); return d; };
afterEach(() => { while (tmpDirs.length) fs.rmSync(tmpDirs.pop()!, { recursive: true, force: true }); });

function makeHostWindow(): BrowserWindowLike {
  return {
    webContents: {
      send: vi.fn(), setZoomFactor: vi.fn(), getZoomFactor: () => 1, getURL: () => 'file:///ui/index.html',
      loadURL: vi.fn(), capturePage: vi.fn(), executeJavaScript: vi.fn(),
    },
    contentView: { addChildView: vi.fn(), removeChildView: vi.fn() },
    show: vi.fn(), hide: vi.fn(), focus: vi.fn(), restore: vi.fn(), minimize: vi.fn(),
    maximize: vi.fn(), unmaximize: vi.fn(), isMaximized: () => false, isMinimized: () => false,
    isDestroyed: () => false, close: vi.fn(), destroy: vi.fn(), on: vi.fn(),
  };
}

function makeViewTracker() {
  const created: Array<{ partition: string; destroyed: boolean; visible: boolean; view: WebContentsViewLike }> = [];
  const createView = (opts: { webPreferences: { partition?: string } }): WebContentsViewLike => {
    const rec = { partition: opts.webPreferences.partition ?? '', destroyed: false, visible: false, view: null as unknown as WebContentsViewLike };
    rec.view = {
      setBounds: vi.fn(),
      setVisible: vi.fn((v: boolean) => { rec.visible = v; }),
      webContents: {
        send: vi.fn(), setZoomFactor: vi.fn(), getZoomFactor: () => 1, getURL: () => 'https://example.com',
        loadURL: vi.fn(async () => undefined), capturePage: vi.fn(async () => ({ toDataURL: () => 'data:image/png;base64,AA==' })),
        executeJavaScript: vi.fn(async () => 0),
        destroy: vi.fn(() => { rec.destroyed = true; }),
      },
    };
    created.push(rec);
    return rec.view;
  };
  return { created, createView };
}

function seedDiskPartition(userDataDir: string, acct: string, proj: string): string {
  const dir = path.join(userDataDir, 'Partitions', `acct_${acct}_proj_${proj}`);
  fs.mkdirSync(dir, { recursive: true });
  fs.writeFileSync(path.join(dir, 'Cookies'), `cookie-${acct}-${proj}`);
  return dir;
}

describe('BF-836 Slice 3-Shell (QA P1-04): BrowserViewHost account partition isolation & crash-safe tombstone wipe', () => {
  it('enforces persist:acct_<id>_proj_<pid> format and fails closed on empty/invalid accountId or projId', async () => {
    expect(BrowserViewHost.partitionForProject(42, 'acct_01')).toBe('persist:acct_acct_01_proj_42');
    expect(() => BrowserViewHost.partitionForProject(42, '')).toThrow(/accountId/i);
    expect(() => BrowserViewHost.partitionForProject(42, '   ')).toThrow(/accountId/i);
    expect(() => BrowserViewHost.partitionForProject('', 'acct_01')).toThrow(/projId/i);

    const { created, createView } = makeViewTracker();
    const host = new BrowserViewHost(makeHostWindow(), createView);
    expect(host.getActiveAccountId()).toBeNull();
    expect(() => host.getOrCreateView(1)).toThrow(/accountId/i);
    expect(await host.navigate(1, 'https://example.com')).toMatchObject({ ok: false, code: 'ACCOUNT_UNSET' });
    expect(created).toHaveLength(0);
  });

  it('isolates same projId across Account A/B, different projects within Account A, and clears stale tabs on switch', async () => {
    const { created, createView } = makeViewTracker();
    const host = new BrowserViewHost(makeHostWindow(), createView);

    host.setActiveAccount('acctA');
    await host.createTab(1, 'https://a-proj1.example.com');
    await host.createTab(2, 'https://a-proj2.example.com');
    expect(created.map((c) => c.partition)).toEqual([
      'persist:acct_acctA_proj_1',
      'persist:acct_acctA_proj_2',
    ]);
    expect(host.listTabs(1)).toHaveLength(1);
    expect(host.listTabs(2)).toHaveLength(1);

    // Switch to Account B -> disposes all Account A pools (0 stale tabs) and opens distinct partition for same projId=1
    host.setActiveAccount('acctB');
    expect(created[0]!.destroyed).toBe(true);
    expect(created[1]!.destroyed).toBe(true);
    expect(host.listTabs(1)).toHaveLength(0);

    await host.createTab(1, 'https://b-proj1.example.com');
    expect(created[2]!.partition).toBe('persist:acct_acctB_proj_1');
    expect(host.listTabs(1)).toHaveLength(1);
  });

  it('wipes active account & last account via atomic tombstone while keeping surviving Account B partitions intact', async () => {
    const userDataDir = mkTmp('bf836-wipe-');
    const dirA1 = seedDiskPartition(userDataDir, 'acctA', '1');
    const dirA2 = seedDiskPartition(userDataDir, 'acctA', '2');
    const dirB1 = seedDiskPartition(userDataDir, 'acctB', '1');

    const { created, createView } = makeViewTracker();
    const host = new BrowserViewHost(makeHostWindow(), createView);
    host.setActiveAccount('acctA');
    host.getOrCreateView(1);

    const clearedStorage: string[] = [];
    const clearedCache: string[] = [];
    const resolver = (p: string): PartitionSessionLike => ({
      clearStorageData: async () => { clearedStorage.push(p); },
      clearCache: async () => { clearedCache.push(p); },
    });

    const wiped = await host.tombstoneAndWipeAccount('acctA', userDataDir, resolver);
    expect(wiped.sort()).toEqual(['persist:acct_acctA_proj_1', 'persist:acct_acctA_proj_2']);
    expect(created[0]!.destroyed).toBe(true);
    expect(host.getActiveAccountId()).toBeNull();
    expect(clearedStorage.sort()).toEqual(['persist:acct_acctA_proj_1', 'persist:acct_acctA_proj_2']);
    expect(clearedCache.sort()).toEqual(['persist:acct_acctA_proj_1', 'persist:acct_acctA_proj_2']);
    expect(fs.existsSync(dirA1)).toBe(false);
    expect(fs.existsSync(dirA2)).toBe(false);
    expect(readPendingPartitionWipes(userDataDir)).toEqual([]);
    // Surviving Account B partition & cookies are 100% untouched
    expect(fs.existsSync(path.join(dirB1, 'Cookies'))).toBe(true);

    // Delete last remaining account B -> cleanly wipes B and leaves activeAccountId=null
    host.setActiveAccount('acctB');
    host.getOrCreateView(1);
    await host.tombstoneAndWipeAccount('acctB', userDataDir, resolver);
    expect(fs.existsSync(dirB1)).toBe(false);
    expect(host.getActiveAccountId()).toBeNull();
  });

  it('recovers from crash/restart between tombstone write and shell wipe via startup reconcilePendingPartitionWipes', async () => {
    const userDataDir = mkTmp('bf836-crash-');
    const dirA = seedDiskPartition(userDataDir, 'acctCrash', '7');
    const dirExtra = seedDiskPartition(userDataDir, 'acctBePending', '9');
    const dirKeep = seedDiskPartition(userDataDir, 'acctAlive', '7');

    const { createView } = makeViewTracker();
    const host = new BrowserViewHost(makeHostWindow(), createView);
    host.setActiveAccount('acctCrash');
    host.getOrCreateView(7);

    // Simulate failure mid-wipe (e.g. process crash before session wipe completes) -> tombstone MUST remain on disk
    await expect(
      host.tombstoneAndWipeAccount('acctCrash', userDataDir, () => ({
        clearStorageData: async () => { throw new Error('simulated crash before wipe finish'); },
      })),
    ).rejects.toThrow(/simulated crash/);
    expect(fs.existsSync(path.join(userDataDir, PENDING_PARTITION_WIPES_FILE))).toBe(true);
    expect(readPendingPartitionWipes(userDataDir).map((e) => e.accountId)).toEqual(['acctCrash']);
    expect(fs.existsSync(dirA)).toBe(true);

    // Cold restart reconciles both persisted tombstone AND BE pending_cleanup_account_ids[]
    const wipedPartitions: string[] = [];
    const res = await BrowserViewHost.reconcilePendingPartitionWipes(userDataDir, ['acctBePending'], (p) => ({
      clearStorageData: async () => { wipedPartitions.push(p); }, clearCache: async () => undefined,
    }));
    expect(res.failedAccounts).toEqual([]);
    expect(res.wipedAccounts.sort()).toEqual(['acctBePending', 'acctCrash']);
    expect(wipedPartitions.sort()).toEqual(['persist:acct_acctBePending_proj_9', 'persist:acct_acctCrash_proj_7']);
    expect(fs.existsSync(dirA)).toBe(false);
    expect(fs.existsSync(dirExtra)).toBe(false);
    expect(fs.existsSync(path.join(dirKeep, 'Cookies'))).toBe(true);
    expect(readPendingPartitionWipes(userDataDir)).toEqual([]);
  });

  it('wires bootstrapShell cold-launch wipe, main-sender-only account IPCs, and exit-42 pool disposal', async () => {
    const userDataDir = mkTmp('bf836-main-');
    const staleDir = seedDiskPartition(userDataDir, 'acctStale', '3');
    const handlers = new Map<string, (e: unknown, ...a: unknown[]) => unknown>();
    const win = makeHostWindow();
    const { created, createView } = makeViewTracker();
    const childEv = new EventEmitter();
    const mkChild = (): CoreChildLike => ({
      pid: 4201, stdin: { write: vi.fn(), end: vi.fn() },
      kill: () => { queueMicrotask(() => childEv.emit('exit', 0, 'SIGTERM')); return true; },
      on: (e, cb) => childEv.on(e, cb), once: (e, cb) => childEv.once(e, cb),
    });

    const running = bootstrapShell({
      app: { requestSingleInstanceLock: () => true, on: vi.fn(), quit: vi.fn(), getPath: () => userDataDir },
      ipcMain: { handle: (ch, fn) => { handlers.set(ch, fn); } },
      createWindow: () => win, createView,
      createTray: () => ({ setToolTip: vi.fn(), setContextMenu: vi.fn(), on: vi.fn(), destroy: vi.fn() }),
      buildMenu: () => ({ popup: vi.fn() }), showErrorBox: vi.fn(),
      openFileDialog: async () => [], openDirDialog: async () => null, openExternalPath: async () => undefined,
      resourcesDir: mkTmp('bf836-res-'), preloadPath: '/p/preload.js', uiEntryUrl: 'http://127.0.0.1:41688',
      adapter: macPlatformAdapter, skipManifestCheck: true, spawnCoreFn: mkChild, argv: [], disableBrowserBridge: true,
      pendingCleanupAccountIds: ['acctStale'],
      getVaultKek: () => 'AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=',
    });
    expect(running).not.toBeNull();

    // Non-main sender is rejected fail-closed with DM_PERM
    const foreignEv = { sender: { foreign: true } };
    expect(await handlers.get(IPC_CHANNELS.setActiveAccount)?.(foreignEv, 'acct1')).toMatchObject({ ok: false, code: 'DM_PERM' });
    expect(await handlers.get(IPC_CHANNELS.getVaultKek)?.(foreignEv)).toMatchObject({ ok: false, code: 'DM_PERM' });

    // Main sender sets active account, awaits startup wipe, opens view, and exit 42 disposes all pools
    const mainEv = { sender: win.webContents };
    expect(await handlers.get(IPC_CHANNELS.setActiveAccount)?.(mainEv, 'acct1')).toEqual({ ok: true, activeAccountId: 'acct1' });
    expect(fs.existsSync(staleDir)).toBe(false);
    expect(await handlers.get(IPC_CHANNELS.getVaultKek)?.(mainEv)).toEqual({ ok: true, kekBase64: 'AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=' });
    running!.browserViews.getOrCreateView(1);
    expect(created[0]!.partition).toBe('persist:acct_acct1_proj_1');

    childEv.emit('exit', 42, null);
    await new Promise((r) => setTimeout(r, 15));
    expect(created[0]!.destroyed).toBe(true);
    expect(running!.browserViews.getActiveAccountId()).toBeNull();
    await running!.shutdown();
  });

  it('S5A-T3-FE-04: exposes setActiveAccount, disposeAccountViews, wipeAccountPartitions & getVaultKek in BOTH preload.ts and preload-entry.cjs', async () => {
    const meta = { windowChromeStyle: 'win' as const, apiBaseUrl: 'http://127.0.0.1:41689', wsUrl: 'ws://127.0.0.1:41689/ws', authToken: 'tok', isMainWindow: true };
    const tsInvokes: Array<{ ch: string; args: unknown[] }> = [];
    const tsApi = createPreloadApi(
      { invoke: async (ch, ...args) => { tsInvokes.push({ ch, args }); return { ok: true }; } },
      meta,
    );
    await tsApi.setActiveAccount('acct_1');
    await tsApi.disposeAccountViews(true);
    await tsApi.wipeAccountPartitions('acct_1');
    await tsApi.getVaultKek();
    expect(tsInvokes).toEqual([
      { ch: 'bf:setActiveAccount', args: ['acct_1'] },
      { ch: 'bf:disposeAccountViews', args: [true] },
      { ch: 'bf:wipeAccountPartitions', args: ['acct_1'] },
      { ch: 'bf:getVaultKek', args: [] },
    ]);

    const cjsInvokes: Array<{ ch: string; args: unknown[] }> = [];
    let exposed: Record<string, (...a: unknown[]) => Promise<unknown>> | null = null;
    const cjsSrc = fs.readFileSync(path.resolve(import.meta.dirname, '../common/preload-entry.cjs'), 'utf8');
    vm.runInNewContext(cjsSrc, {
      require: (id: string) => {
        if (id !== 'electron') throw new Error(`unexpected require: ${id}`);
        return {
          contextBridge: { exposeInMainWorld: (_k: string, api: Record<string, (...a: unknown[]) => Promise<unknown>>) => { exposed = api; } },
          ipcRenderer: {
            sendSync: () => meta,
            invoke: async (ch: string, ...args: unknown[]) => { cjsInvokes.push({ ch, args }); return { ok: true }; },
            on: vi.fn(),
            removeListener: vi.fn(),
          },
          webUtils: { getPathForFile: () => '' },
        };
      },
    });
    expect(exposed).not.toBeNull();
    await exposed!.setActiveAccount!('acct_2');
    await exposed!.disposeAccountViews!(false);
    await exposed!.wipeAccountPartitions!('acct_2');
    await exposed!.getVaultKek!();
    expect(cjsInvokes).toEqual([
      { ch: 'bf:setActiveAccount', args: ['acct_2'] },
      { ch: 'bf:disposeAccountViews', args: [false] },
      { ch: 'bf:wipeAccountPartitions', args: ['acct_2'] },
      { ch: 'bf:getVaultKek', args: [] },
    ]);
  });

  it('S5A-T3-FE-05: checks assertViewRuntime before ACCOUNT_UNSET while keeping fail-closed ACCOUNT_UNSET when runtime is present', () => {
    const { createView } = makeViewTracker();
    const missingRuntimeHost = new BrowserViewHost(makeHostWindow(), createView, undefined, {
      assertViewRuntime: () => { throw new Error('WebContentsView unavailable in Electron runtime'); },
    });
    expect(() => missingRuntimeHost.getOrCreateView(1)).toThrow('WebContentsView unavailable in Electron runtime');

    const okRuntimeHost = new BrowserViewHost(makeHostWindow(), createView, undefined, {
      assertViewRuntime: () => undefined,
    });
    expect(() => okRuntimeHost.getOrCreateView(1)).toThrow('Confirmed active accountId required before creating BrowserView');
  });
});

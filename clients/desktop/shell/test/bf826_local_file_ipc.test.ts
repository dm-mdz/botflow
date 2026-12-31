import { EventEmitter } from 'node:events';
import fs from 'node:fs';
import http from 'node:http';
import os from 'node:os';
import path from 'node:path';
import { pathToFileURL } from 'node:url';
import { afterEach, describe, expect, it, vi } from 'vitest';
import type { CoreChildLike } from '../common/core-supervisor.js';
import { createSessionLocalFileBridge, launchElectronRuntime, type ElectronModuleLike } from '../common/electron-entry.js';
import type { BrowserWindowLike } from '../common/index.js';
import { IPC_CHANNELS, MAX_LOCAL_FILE_READ_BYTES } from '../common/ipc-bridge.js';
import { createPreloadApi } from '../common/preload.js';

const tmpDirs: string[] = [];
const mkTmp = (p: string) => {
  const d = fs.mkdtempSync(path.join(os.tmpdir(), p));
  tmpDirs.push(d);
  return d;
};
afterEach(() => {
  while (tmpDirs.length) fs.rmSync(tmpDirs.pop()!, { recursive: true, force: true });
});

function buildDropFilesUtf16(paths: string[]): Buffer {
  const hdr = Buffer.alloc(20, 0);
  hdr.writeUInt32LE(20, 0);
  hdr.writeUInt32LE(1, 16);
  const body = Buffer.from(`${paths.join('\0')}\0\0`, 'utf16le');
  return Buffer.concat([hdr, body]);
}

function makeFakeWin(): BrowserWindowLike {
  const em = new EventEmitter();
  return {
    webContents: {
      send: vi.fn(), setZoomFactor: vi.fn(), getZoomFactor: () => 1, getURL: () => 'file:///ui/index.html',
      loadURL: vi.fn(), capturePage: vi.fn(), executeJavaScript: vi.fn(),
    },
    show: vi.fn(), hide: vi.fn(), focus: vi.fn(), restore: vi.fn(), minimize: vi.fn(),
    maximize: vi.fn(), unmaximize: vi.fn(), isMaximized: () => false, isMinimized: () => false,
    close: vi.fn(), destroy: vi.fn(), on: (e, fn) => { em.on(e, fn); },
  };
}

function makeFakeChild(): CoreChildLike {
  const em = new EventEmitter();
  return {
    pid: 8812, stdin: { write: vi.fn(), end: vi.fn() },
    kill: () => { queueMicrotask(() => em.emit('exit', 0, 'SIGTERM')); return true; },
    on: (ev, cb) => em.on(ev, cb), once: (ev, cb) => em.once(ev, cb),
  };
}

describe('BF-826: Electron session-allowlisted local file IPC (bf:readLocalFileBase64 & bf:uploadLocalFile)', () => {
  it('enforces session allowlist (openFileDialog + clipboard), 16 MiB clamp/limit, mimeType, alien-sender guard, and loopback streaming upload', async () => {
    const dir = mkTmp('bf826-ipc-');
    const pngFile = path.join(dir, 'shot.png');
    const clipFile = path.join(dir, 'note.txt');
    const secretFile = path.join(dir, 'unapproved.txt');
    const over16mFile = path.join(dir, 'big17m.bin');
    const pngBytes = Buffer.from([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 1, 2, 3, 4]);
    fs.writeFileSync(pngFile, pngBytes);
    fs.writeFileSync(clipFile, 'clipboard-utf8-测试', 'utf8');
    fs.writeFileSync(secretFile, 'SECRET_NO_ACCESS', 'utf8');
    fs.writeFileSync(over16mFile, Buffer.alloc(MAX_LOCAL_FILE_READ_BYTES + 1, 0x41));

    let uploadedSize = 0;
    let uploadedProjId = '';
    const srv = http.createServer((req, res) => {
      const chunks: Buffer[] = [];
      req.on('data', (c: Buffer) => chunks.push(c));
      req.on('end', () => {
        const body = Buffer.concat(chunks);
        uploadedSize = body.byteLength;
        uploadedProjId = String(req.headers['x-botflow-proj-id'] ?? '');
        res.writeHead(200, { 'Content-Type': 'application/json' });
        res.end(JSON.stringify({
          attachment_id: 'att-up-1',
          path: '/core/attach/big17m.bin',
          sha256: 'abc123',
          name: 'big17m.bin',
          mime_type: 'application/octet-stream',
          size_bytes: body.byteLength,
          delivery_mode: 'path_ref',
        }));
      });
    });
    await new Promise<void>((r) => srv.listen(0, '127.0.0.1', () => r()));
    const addr = srv.address() as { port: number };

    const resDir = mkTmp('bf826-res-');
    const entryDir = path.join(resDir, 'app', 'shell', 'common');
    fs.mkdirSync(path.join(resDir, 'bin'), { recursive: true });
    fs.mkdirSync(path.join(resDir, 'ui'), { recursive: true });
    fs.mkdirSync(entryDir, { recursive: true });
    fs.writeFileSync(path.join(resDir, 'bin', 'botflow-core.exe'), 'MZ');
    fs.writeFileSync(path.join(resDir, 'ui', 'index.html'), '<h1>ui</h1>');
    fs.writeFileSync(path.join(entryDir, 'preload-entry.cjs'), '');

    const ipcHandlers = new Map<string, (e: unknown, ...a: unknown[]) => unknown>();
    const syncHandlers = new Map<string, (e: { sender?: unknown; returnValue?: unknown }) => void>();
    const win = makeFakeWin();
    class FakeWin { constructor() { return win as unknown as FakeWin; } }
    const fileUrl = pathToFileURL(clipFile).href;

    const fakeEl: ElectronModuleLike = {
      app: {
        isPackaged: false, whenReady: async () => {}, requestSingleInstanceLock: () => true,
        on: vi.fn(), quit: vi.fn(), getPath: () => mkTmp('bf826-ud-'), setPath: vi.fn(),
      },
      BrowserWindow: FakeWin as unknown as ElectronModuleLike['BrowserWindow'],
      ipcMain: {
        handle: (ch, fn) => { ipcHandlers.set(ch, fn); },
        on: (ch, fn) => { syncHandlers.set(ch, fn); },
      },
      Menu: { buildFromTemplate: (t) => t, setApplicationMenu: vi.fn() },
      Tray: vi.fn() as unknown as ElectronModuleLike['Tray'],
      dialog: {
        showErrorBox: vi.fn(),
        showOpenDialog: async () => ({ canceled: false, filePaths: [pngFile, over16mFile] }),
      },
      shell: { openExternal: async () => {}, openPath: async () => '' },
      clipboard: {
        read: (fmt) => (fmt === 'public.file-url' || fmt === 'text/uri-list' ? fileUrl : ''),
        readBuffer: (fmt) =>
          fmt === 'CF_HDROP'
            ? buildDropFilesUtf16([clipFile])
            : fmt === 'text/uri-list'
              ? Buffer.from(`${fileUrl}\n`, 'utf8')
              : Buffer.alloc(0),
      },
    };

    const running = await launchElectronRuntime(fakeEl, {
      resourcesDir: resDir,
      entryDir,
      argv: ['--port', '42880'],
      env: { BOTFLOW_DATA_DIR: mkTmp('bf826-data-') },
      skipManifestCheck: true,
      spawnCoreFn: () => makeFakeChild(),
    });
    expect(running).not.toBeNull();

    const api = createPreloadApi(
      {
        invoke: async (ch, ...a) => ipcHandlers.get(ch)?.({ sender: win.webContents }, ...a),
        sendSync: (ch) => {
          const ev: { sender?: unknown; returnValue?: unknown } = { sender: win.webContents };
          syncHandlers.get(ch)?.(ev);
          return ev.returnValue;
        },
      },
      running!.mainHostMeta,
    );

    try {
      // 1. Non-allowlisted path fails closed with DM_PERM
      expect(await api.readLocalFileBase64(secretFile)).toMatchObject({
        ok: false,
        code: 'DM_PERM',
        error: 'path not session-allowlisted',
      });
      expect(await api.readLocalFileBase64(pngFile)).toMatchObject({
        ok: false,
        code: 'DM_PERM',
        error: 'path not session-allowlisted',
      });

      // 2. openFileDialog registers selected paths; readLocalFileBase64 returns base64 + sizeBytes + mimeType
      expect(await api.openFileDialog({ multiple: true })).toEqual([pngFile, over16mFile]);
      const okPng = await api.readLocalFileBase64(pngFile);
      expect(okPng).toMatchObject({
        ok: true,
        base64: pngBytes.toString('base64'),
        sizeBytes: pngBytes.byteLength,
        mimeType: 'image/png',
      });

      // 3. Alien sender fails closed with DM_PERM even for allowlisted path
      expect(await ipcHandlers.get(IPC_CHANNELS.readLocalFileBase64)?.({ sender: {} }, pngFile)).toMatchObject({
        ok: false,
        code: 'DM_PERM',
      });

      // 4. Oversize > clampedMaxBytes (both custom limit and >16MiB with caller passing 32MiB) fails with BF_ATTACH_REMOTE_LIMIT_16M
      expect(await api.readLocalFileBase64(pngFile, 4)).toMatchObject({
        ok: false,
        code: 'BF_ATTACH_REMOTE_LIMIT_16M',
        sizeBytes: pngBytes.byteLength,
      });
      expect(await api.readLocalFileBase64(over16mFile, 32 * 1024 * 1024)).toMatchObject({
        ok: false,
        code: 'BF_ATTACH_REMOTE_LIMIT_16M',
        sizeBytes: MAX_LOCAL_FILE_READ_BYTES + 1,
      });

      // 5. Clipboard sync read registers clipFile into allowedReadPaths
      expect(await api.readLocalFileBase64(clipFile)).toMatchObject({ ok: false, code: 'DM_PERM' });
      expect(api.readClipboardFilePathsSync()).toEqual([clipFile]);
      const okClip = await api.readLocalFileBase64(clipFile);
      expect(okClip.ok).toBe(true);
      expect(okClip.mimeType).toBe('text/plain');
      expect(Buffer.from(okClip.base64 ?? '', 'base64').toString('utf8')).toBe('clipboard-utf8-测试');

      // 6. Unapproved path remains denied; uploadLocalFile rejects unapproved & non-loopback SSRF, streams allowlisted file
      expect(await api.readLocalFileBase64(secretFile)).toMatchObject({ ok: false, code: 'DM_PERM' });
      expect(await api.uploadLocalFile({ path: secretFile, uploadUrl: `http://127.0.0.1:${addr.port}/file/upload`, projId: 1 })).toMatchObject({ ok: false, errorCode: 'DM_PERM' });
      expect(await api.uploadLocalFile({ path: over16mFile, uploadUrl: 'https://evil.test/file/upload', projId: 1 })).toMatchObject({ ok: false, errorCode: 'DM_PERM' });
      const upOk = await api.uploadLocalFile({
        path: over16mFile,
        uploadUrl: `http://127.0.0.1:${addr.port}/file/upload`,
        authToken: 'tok-826',
        projId: 9,
      });
      expect(upOk).toMatchObject({ ok: true, attachment_id: 'att-up-1', size_bytes: MAX_LOCAL_FILE_READ_BYTES + 1 });
      expect(uploadedSize).toBe(MAX_LOCAL_FILE_READ_BYTES + 1);
      expect(uploadedProjId).toBe('9');

      // 7. Traversal path rejected by createSessionLocalFileBridge
      const b = createSessionLocalFileBridge();
      expect(await b.readLocalFileBase64({ path: path.join(dir, '..', 'escape.txt') })).toMatchObject({ ok: false, code: 'DM_PERM' });
    } finally {
      await running!.shutdown();
      srv.close();
    }
  });
});

import { createHash } from 'node:crypto';
import { EventEmitter } from 'node:events';
import fs from 'node:fs';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';
import { afterEach, describe, expect, it, vi } from 'vitest';
import {
  CoreBrowserBridge,
  createNodeLoopbackWebSocket,
  TOPIC_TOOL_STATE,
  type WsLike,
} from '../common/browser-cdp-bridge.js';
import { BrowserViewHost } from '../common/browser-view-host.js';
import { buildCoreEnv, type CoreChildLike } from '../common/core-supervisor.js';
import { launchElectronRuntime, type ElectronModuleLike } from '../common/electron-entry.js';
import type { BrowserWindowLike, WebContentsViewLike } from '../common/index.js';
import { IPC_CHANNELS } from '../common/ipc-bridge.js';
import {
  createPluginProtocolHandler,
  LOCKED_PLUGIN_CSP,
  PLUGIN_PROTOCOL,
  PluginHost,
} from '../common/plugin-host.js';
import {
  discoverAndLoadPlugins,
  loadPluginEnabledConfig,
  PLUGIN_CONFIG_FILE,
} from '../common/plugin-loader.js';

const tmpDirs: string[] = [];
const mkTmp = (prefix: string) => {
  const d = fs.mkdtempSync(path.join(os.tmpdir(), prefix));
  tmpDirs.push(d);
  return d;
};
const mkPosixTmp = (prefix: string) => {
  if (process.platform !== 'win32') return mkTmp(prefix);
  const d = fs.mkdtempSync(path.join(process.cwd(), `.tmp-${prefix}`));
  tmpDirs.push(d);
  return d.replace(/^[a-zA-Z]:/, '');
};
afterEach(() => {
  while (tmpDirs.length) fs.rmSync(tmpDirs.pop()!, { recursive: true, force: true });
});

function makeFakeWindow(): BrowserWindowLike {
  const emitter = new EventEmitter();
  return {
    webContents: {
      send: vi.fn(),
      setZoomFactor: vi.fn(),
      getZoomFactor: () => 1,
      getURL: () => 'file:///ui/index.html',
      loadURL: vi.fn(),
      capturePage: vi.fn(),
      executeJavaScript: vi.fn(),
    },
    contentView: { addChildView: vi.fn(), removeChildView: vi.fn() },
    show: vi.fn(),
    hide: vi.fn(),
    focus: vi.fn(),
    restore: vi.fn(),
    minimize: vi.fn(),
    maximize: vi.fn(),
    unmaximize: vi.fn(),
    isMaximized: () => false,
    isMinimized: () => false,
    close: vi.fn(),
    destroy: vi.fn(),
    on: (e, fn) => {
      emitter.on(e, fn);
    },
  };
}

function makeFakeChild(): CoreChildLike {
  const emitter = new EventEmitter();
  return {
    pid: 8811,
    stdin: { write: vi.fn(), end: vi.fn() },
    kill: () => {
      queueMicrotask(() => emitter.emit('exit', 0, 'SIGTERM'));
      return true;
    },
    on: (ev, cb) => emitter.on(ev, cb),
    once: (ev, cb) => emitter.once(ev, cb),
  };
}

describe('P3 Wave 2 Shell: core-supervisor hygiene, bfplugin:// protocol & persistence, CDP/Autofill bridge', () => {
  it('removes hardcoded host external volume paths and supports dynamic BOTFLOW_EXTRA_BIN_DIRS', () => {
    const src = fs.readFileSync(path.resolve(import.meta.dirname, '../common/core-supervisor.ts'), 'utf8');
    const forbiddenHostVolume = ['/', 'Volumes', '/', 'External', 'SSD'].join('');
    expect(src).not.toContain(forbiddenHostVolume);

    const fakeHome = mkPosixTmp('bf-w2-home-');
    const homeBin = path.join(fakeHome, 'bin');
    const extraDir = mkPosixTmp('bf-w2-extra-');
    fs.mkdirSync(homeBin, { recursive: true });
    const env = buildCoreEnv(
      { HOME: fakeHome, PATH: '/usr/bin', BOTFLOW_EXTRA_BIN_DIRS: extraDir },
      'darwin',
      () => '',
    );
    const segs = (env.PATH ?? '').split(':');
    expect(segs).toContain(homeBin);
    expect(segs).toContain(extraDir);
  });

  it('registers bfplugin:// privileged scheme before whenReady, serves built-in workspace-notes with MIME+CSP, and persists enabled state', async () => {
    const order: string[] = [];
    let protocolHandler: ((req: Request) => Promise<Response> | Response) | null = null;
    const ipcHandlers = new Map<string, (e: unknown, ...a: unknown[]) => unknown>();

    const repoPluginsDir = path.resolve(import.meta.dirname, 'fixtures/plugins');
    const prodDemoPluginDir = path.resolve(import.meta.dirname, '../../plugins/workspace-notes');
    expect(fs.existsSync(prodDemoPluginDir)).toBe(false);
    const resDir = mkTmp('bf-w2-res-');
    const dataDir = mkTmp('bf-w2-data-');
    const entryDir = path.join(resDir, 'app', 'shell', 'common');
    fs.mkdirSync(path.join(resDir, 'bin'), { recursive: true });
    fs.mkdirSync(path.join(resDir, 'ui'), { recursive: true });
    fs.mkdirSync(entryDir, { recursive: true });
    fs.cpSync(repoPluginsDir, path.join(resDir, 'plugins'), { recursive: true });
    fs.writeFileSync(path.join(resDir, 'bin', 'botflow-core.exe'), 'MZ');
    fs.writeFileSync(path.join(resDir, 'ui', 'index.html'), '<h1>ui</h1>');
    fs.writeFileSync(path.join(entryDir, 'preload-entry.cjs'), '');

    class FakeWin {
      constructor() {
        return makeFakeWindow() as unknown as FakeWin;
      }
    }
    const fakeEl: ElectronModuleLike = {
      app: {
        isPackaged: false,
        whenReady: async () => {
          order.push('whenReady');
        },
        requestSingleInstanceLock: () => true,
        on: vi.fn(),
        quit: vi.fn(),
        getPath: () => mkTmp('bf-w2-ud-'),
        setPath: vi.fn(),
      },
      BrowserWindow: FakeWin as unknown as ElectronModuleLike['BrowserWindow'],
      ipcMain: {
        handle: (ch, fn) => {
          ipcHandlers.set(ch, fn);
        },
        on: vi.fn(),
      },
      Menu: { buildFromTemplate: (t) => t, setApplicationMenu: vi.fn() },
      Tray: vi.fn() as unknown as ElectronModuleLike['Tray'],
      dialog: { showErrorBox: vi.fn(), showOpenDialog: async () => ({ canceled: true, filePaths: [] }) },
      shell: { openExternal: async () => {}, openPath: async () => '' },
      protocol: {
        registerSchemesAsPrivileged: (schemes) => {
          order.push(`register:${schemes.map((s) => s.scheme).join(',')}`);
        },
        handle: (scheme, fn) => {
          order.push(`handle:${scheme}`);
          protocolHandler = fn;
        },
      },
    };

    const running = await launchElectronRuntime(fakeEl, {
      resourcesDir: resDir,
      entryDir,
      argv: ['--port', '42150'],
      env: { BOTFLOW_DATA_DIR: dataDir },
      skipManifestCheck: true,
      spawnCoreFn: () => makeFakeChild(),
    });
    expect(running).not.toBeNull();
    expect(order[0]).toBe(`register:${PLUGIN_PROTOCOL}`);
    expect(order[1]).toBe('whenReady');
    expect(order[2]).toBe(`handle:${PLUGIN_PROTOCOL}`);
    expect(LOCKED_PLUGIN_CSP).not.toContain("frame-ancestors 'none'");
    expect(LOCKED_PLUGIN_CSP).toContain('frame-ancestors file:');

    const listed = (await ipcHandlers.get(IPC_CHANNELS.pluginList)?.({})) as Array<{
      id: string;
      entryUrl: string;
      origin: string;
      enabled: boolean;
      trusted: boolean;
    }>;
    const notes = listed.find((p) => p.id === 'workspace-notes');
    expect(notes).toMatchObject({
      id: 'workspace-notes',
      origin: 'bfplugin://workspace-notes',
      entryUrl: 'bfplugin://workspace-notes/index.html',
      enabled: true,
      trusted: true,
    });

    // Serve HTML, JS, CSS over bfplugin:// handler
    const htmlResp = await protocolHandler!(new Request('bfplugin://workspace-notes/index.html?embed=1'));
    expect(htmlResp.status).toBe(200);
    expect(htmlResp.headers.get('Content-Type')).toBe('text/html; charset=utf-8');
    expect(htmlResp.headers.get('Content-Security-Policy')).toBe(LOCKED_PLUGIN_CSP);
    expect(await htmlResp.text()).toContain('工作区速记');

    const jsResp = await protocolHandler!(new Request('bfplugin://workspace-notes/app.js'));
    expect(jsResp.status).toBe(200);
    expect(jsResp.headers.get('Content-Type')).toBe('text/javascript; charset=utf-8');

    const cssResp = await protocolHandler!(new Request('bfplugin://workspace-notes/style.css'));
    expect(cssResp.status).toBe(200);
    expect(cssResp.headers.get('Content-Type')).toBe('text/css; charset=utf-8');

    // Disable plugin -> persisted to plugin-config.json -> restored on restart
    await ipcHandlers.get(IPC_CHANNELS.pluginEnable)?.({}, 'workspace-notes', false);
    expect(fs.existsSync(path.join(dataDir, PLUGIN_CONFIG_FILE))).toBe(true);
    expect(loadPluginEnabledConfig(dataDir)).toEqual({ 'workspace-notes': false });

    const disabledResp = await protocolHandler!(new Request('bfplugin://workspace-notes/index.html'));
    expect(disabledResp.status).toBe(403);

    // Reload into a fresh PluginHost and verify persisted state restored
    const host2 = new PluginHost();
    expect(discoverAndLoadPlugins(host2, { resourcesDir: resDir, dataDir })).toBeGreaterThanOrEqual(1);
    expect(host2.listPlugins().find((p) => p.id === 'workspace-notes')?.enabled).toBe(false);
    const handler2 = createPluginProtocolHandler(host2);
    expect((await handler2(new Request('bfplugin://workspace-notes/index.html'))).status).toBe(403);

    // Graceful empty list when built-in plugins directory is absent (BF-275)
    const emptyHost = new PluginHost();
    const emptyResDir = mkTmp('bf-w2-noplug-res-');
    const emptyDataDir = mkTmp('bf-w2-noplug-data-');
    expect(discoverAndLoadPlugins(emptyHost, { resourcesDir: emptyResDir, dataDir: emptyDataDir })).toBe(0);
    expect(emptyHost.listPlugins()).toEqual([]);

    await running!.shutdown();
  });

  it('bridges TOPIC_TOOL_STATE browser_cdp_req and browser_autofill_req to BrowserViewHost and posts bridge_reply', async () => {
    const win = makeFakeWindow();
    const dbgSend = vi.fn(async (method: string, params?: Record<string, unknown>) => ({
      method,
      params,
      result: { value: 'BotFlow Docs' },
    }));
    const execJs = vi.fn(async () => 2);
    const view: WebContentsViewLike = {
      setBounds: vi.fn(),
      setVisible: vi.fn(),
      webContents: {
        send: vi.fn(),
        setZoomFactor: vi.fn(),
        getZoomFactor: () => 1,
        getURL: () => 'https://app.example.com/login',
        loadURL: vi.fn(),
        capturePage: vi.fn(),
        executeJavaScript: execJs,
        debugger: {
          isAttached: () => true,
          attach: vi.fn(),
          detach: vi.fn(),
          sendCommand: dbgSend,
        },
      },
    };
    const browserViews = new BrowserViewHost(win, () => view);
    browserViews.setActiveAccount('acct_test');
    browserViews.getOrCreateView(7);

    const wsSent: string[] = [];
    let activeWs: WsLike | null = null;
    const rpcPosts: Array<{ url: string; headers: Record<string, string>; body: Record<string, unknown> }> = [];

    const bridge = new CoreBrowserBridge({
      apiBaseUrl: 'http://127.0.0.1:41689',
      wsUrl: 'ws://127.0.0.1:41689/ws',
      authToken: 'tok-bridge-123',
      browserViews,
      wsFactory: () => {
        activeWs = {
          onopen: null,
          onmessage: null,
          onclose: null,
          onerror: null,
          send: (d) => wsSent.push(d),
          close: vi.fn(),
        };
        return activeWs;
      },
      fetchFn: async (url, init) => {
        rpcPosts.push({ url, headers: init.headers, body: JSON.parse(init.body) as Record<string, unknown> });
        return { ok: true };
      },
    });

    bridge.start();
    activeWs!.onopen?.();
    expect(JSON.parse(wsSent[0]!)).toMatchObject({
      method: 'dm.hello',
      flags: 4,
      params: { role: 'shell', token: 'tok-bridge-123' },
    });

    // 1. Valid browser_cdp_req -> bridge_reply sent directly over authenticated role:"shell" WS
    activeWs!.onmessage?.({
      data: JSON.stringify({
        topic: TOPIC_TOOL_STATE,
        payload: {
          kind: 'browser_cdp_req',
          req_id: 'cdp-1',
          proj_id: 7,
          method: 'Runtime.evaluate',
          params: { expression: 'document.title' },
        },
      }),
    });
    await new Promise((r) => setTimeout(r, 15));
    expect(dbgSend).toHaveBeenCalledWith('Runtime.evaluate', { expression: 'document.title' });
    expect(rpcPosts).toHaveLength(0);
    expect(JSON.parse(wsSent[1]!)).toMatchObject({
      method: 'tool.browser.cdp',
      params: { bridge_reply: true, req_id: 'cdp-1', ok: true },
    });

    // 2. browser_autofill_req -> bridge_reply sent over authenticated WS
    activeWs!.onmessage?.({
      data: JSON.stringify({
        topic: TOPIC_TOOL_STATE,
        payload: {
          kind: 'browser_autofill_req',
          req_id: 'af-1',
          proj_id: 7,
          expected_origin: 'https://app.example.com',
          fields: [
            { selector: '#user', value: 'alice' },
            { selector: '#pass', value: 's3cr3t' },
          ],
        },
      }),
    });
    await new Promise((r) => setTimeout(r, 15));
    expect(execJs).toHaveBeenCalledTimes(1);
    expect(JSON.parse(wsSent[2]!)).toMatchObject({
      method: 'tool.browser.cdp',
      params: { bridge_reply: true, req_id: 'af-1', ok: true, result: { filled: 2 } },
    });

    // 3. Disallowed CDP method returns ok:false error reply over authenticated WS
    activeWs!.onmessage?.({
      data: JSON.stringify({
        topic: TOPIC_TOOL_STATE,
        payload: {
          kind: 'browser_cdp_req',
          req_id: 'cdp-bad',
          proj_id: 7,
          method: 'Network.getAllCookies',
          params: {},
        },
      }),
    });
    await new Promise((r) => setTimeout(r, 15));
    expect(JSON.parse(wsSent[3]!)).toMatchObject({
      method: 'tool.browser.cdp',
      params: { bridge_reply: true, req_id: 'cdp-bad', ok: false },
    });

    // 4. When WS closes, explicit postReply falls back cleanly to HTTP /rpc
    activeWs!.onclose?.();
    await bridge.postReply({ bridge_reply: true, req_id: 'http-fb', ok: true, result: {} });
    expect(rpcPosts[0]?.url).toBe('http://127.0.0.1:41689/rpc');
    expect(rpcPosts[0]?.headers['X-BotFlow-Token']).toBe('tok-bridge-123');
    expect(rpcPosts[0]?.headers.Authorization).toBe('Bearer tok-bridge-123');

    bridge.stop();
  });

  it('connects CoreBrowserBridge over zero-dep node:net RFC 6455 loopback WS fallback (Electron 33 / Node 20)', async () => {
    const receivedFrames: Array<{ opcode: number; text: string }> = [];
    const encodeServerFrame = (opcode: number, payload: Buffer): Buffer => {
      const len = payload.length;
      if (len < 126) return Buffer.concat([Buffer.from([0x80 | opcode, len]), payload]);
      const head = Buffer.alloc(4);
      head[0] = 0x80 | opcode;
      head[1] = 126;
      head.writeUInt16BE(len, 2);
      return Buffer.concat([head, payload]);
    };

    let serverSock: net.Socket | null = null;
    const server = net.createServer((sock) => {
      serverSock = sock;
      let upgraded = false;
      let buf = Buffer.alloc(0);
      sock.on('data', (chunk) => {
        buf = Buffer.concat([buf, chunk]);
        if (!upgraded) {
          const idx = buf.indexOf('\r\n\r\n');
          if (idx < 0) return;
          const hdr = buf.subarray(0, idx).toString('utf8');
          buf = buf.subarray(idx + 4);
          const key = /^sec-websocket-key:\s*(.+)$/im.exec(hdr)?.[1]?.trim() ?? '';
          const accept = createHash('sha1').update(`${key}258EAFA5-E914-47DA-95CA-C5AB0DC85B11`).digest('base64');
          sock.write(`HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: ${accept}\r\n\r\n`);
          upgraded = true;
        }
        while (buf.length >= 6) {
          const opcode = buf[0]! & 0x0f;
          const masked = (buf[1]! & 0x80) !== 0;
          let len = buf[1]! & 0x7f;
          let off = 2;
          if (len === 126) { if (buf.length < 8) return; len = buf.readUInt16BE(2); off = 4; }
          const maskOff = off;
          if (masked) off += 4;
          if (buf.length < off + len) return;
          const pay = Buffer.from(buf.subarray(off, off + len));
          if (masked) { for (let i = 0; i < len; i++) pay[i] = pay[i]! ^ buf[maskOff + (i & 3)]!; }
          buf = buf.subarray(off + len);
          receivedFrames.push({ opcode, text: pay.toString('utf8') });
        }
      });
    });

    await new Promise<void>((resolve) => server.listen(0, '127.0.0.1', () => resolve()));
    const addr = server.address() as net.AddressInfo;

    const win = makeFakeWindow();
    const dbgSend = vi.fn(async () => ({ result: { value: 'hello-from-node-ws' } }));
    const view: WebContentsViewLike = {
      setBounds: vi.fn(),
      setVisible: vi.fn(),
      webContents: {
        send: vi.fn(),
        setZoomFactor: vi.fn(),
        getZoomFactor: () => 1,
        getURL: () => 'https://example.com',
        loadURL: vi.fn(),
        capturePage: vi.fn(),
        executeJavaScript: vi.fn(),
        debugger: { isAttached: () => true, attach: vi.fn(), detach: vi.fn(), sendCommand: dbgSend },
      },
    };
    const browserViews = new BrowserViewHost(win, () => view);
    browserViews.setActiveAccount('acct_test');
    const replies: Array<Record<string, unknown>> = [];

    const bridge = new CoreBrowserBridge({
      apiBaseUrl: `http://127.0.0.1:${addr.port}`,
      wsUrl: `ws://127.0.0.1:${addr.port}/ws`,
      authToken: 'tok-net-ws',
      browserViews,
      wsFactory: createNodeLoopbackWebSocket,
      fetchFn: async (_u, init) => {
        replies.push(JSON.parse(init.body) as Record<string, unknown>);
        return { ok: true };
      },
    });

    try {
      bridge.start();
      await new Promise((r) => setTimeout(r, 60));
      expect(receivedFrames.length).toBeGreaterThanOrEqual(1);
      expect(JSON.parse(receivedFrames[0]!.text)).toMatchObject({
        method: 'dm.hello',
        params: { role: 'shell', token: 'tok-net-ws' },
      });

      // Server sends Ping -> client replies with masked Pong (opcode 0xa)
      serverSock!.write(encodeServerFrame(0x9, Buffer.from('hb')));
      // Server sends >126-byte unmasked text frame (16-bit extended length) with browser_cdp_req
      const bigMsg = JSON.stringify({
        topic: TOPIC_TOOL_STATE,
        payload: {
          kind: 'browser_cdp_req',
          req_id: 'net-cdp-1',
          proj_id: 9,
          method: 'Runtime.evaluate',
          params: { expression: `"${'x'.repeat(160)}"`, returnByValue: true },
        },
      });
      expect(Buffer.byteLength(bigMsg)).toBeGreaterThan(126);
      serverSock!.write(encodeServerFrame(0x1, Buffer.from(bigMsg, 'utf8')));

      await new Promise((r) => setTimeout(r, 80));
      expect(receivedFrames.some((f) => f.opcode === 0xa && f.text === 'hb')).toBe(true);
      expect(dbgSend).toHaveBeenCalledTimes(1);
      // bridge_reply sent directly over the authenticated role:"shell" WS connection
      const wsReplyFrame = receivedFrames.find(
        (f) => f.opcode === 0x1 && f.text.includes('"net-cdp-1"'),
      );
      expect(wsReplyFrame).toBeTruthy();
      expect(JSON.parse(wsReplyFrame!.text)).toMatchObject({
        method: 'tool.browser.cdp',
        params: {
          bridge_reply: true,
          req_id: 'net-cdp-1',
          ok: true,
          result: { result: { value: 'hello-from-node-ws' } },
        },
      });
      expect(replies).toHaveLength(0);
    } finally {
      bridge.stop();
      await new Promise<void>((resolve) => server.close(() => resolve()));
    }
  });
});

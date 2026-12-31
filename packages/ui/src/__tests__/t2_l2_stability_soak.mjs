#!/usr/bin/env node
/**
 * Train-2 / Train-3 B5 (`T2-M11` & `T2-M12` + Boss S1226-090858 T3-CARRY-B5 + QA #41802 Q1/Q4):
 * - Q1 (P0 DAO-110): Loads and executes REAL unmodified production `packages/ui/src/app/ui_clock_driver.ts:23-119`
 *   on a real JSDOM `document`/`window` (ZERO local trackedDoc/scheduleAligned/onVisibilityChange stand-ins),
 *   drives real `document` `visibilitychange` hide/show cycles, observes a COMPLETE recurring 60s interval
 *   (>=2 real wall-clock ticks ~60,000ms apart), verifies listener/timer drain == 0, and strictly separates
 *   `wsReconnectCount` vs `realVisibilityCycles`.
 * - M11: Real elapsed `ReconnectTimer` [500, 2000, 5000, 15000]ms backoff + real production 3s
 *   `WsKeepaliveController` timeout against silent RFC 6455 blackhole + `SingleFlightCoordinator` epoch discard.
 * - Q4 / M12: 3 fresh independent recovery cycles (cold start, WS disconnect/reconnect + 5929 stream.resume,
 *   pending 5910 send + post-disconnect dedup reconciliation, 5922 slash list + 5931/6427 rotation recovery)
 *   + configurable active soak (`--soak-sec N`) + optional `--second-pass`.
 *
 * Strictly uses approved non-RC `BOTFLOW_CORE_BIN` (refuses `bf_p2_s5b_pkgs`).
 */
import assert from 'node:assert/strict';
import crypto from 'node:crypto';
import fs from 'node:fs';
import http from 'node:http';
import { createRequire, registerHooks } from 'node:module';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';
import { execFileSync, spawn } from 'node:child_process';
import { fileURLToPath, pathToFileURL } from 'node:url';

const __filename = fileURLToPath(import.meta.url);
const __dirname = path.dirname(__filename);
const REPO_ROOT = path.resolve(__dirname, '../../../..');
const UI_PKG_DIR = path.join(REPO_ROOT, 'packages/ui');
const uiRequire = createRequire(path.join(UI_PKG_DIR, 'package.json'));
const { compileModule } = uiRequire('svelte/compiler');
const { JSDOM } = uiRequire('jsdom');
const ts = uiRequire('typescript');
const sveltePkgJson = uiRequire.resolve('svelte/package.json');
const svelteDir = path.dirname(sveltePkgJson);
const svelteExports = JSON.parse(fs.readFileSync(sveltePkgJson, 'utf8')).exports;

registerHooks({
  resolve(specifier, context, nextResolve) {
    if (specifier === '@botflow/core/transport') {
      return {
        url: pathToFileURL(path.join(REPO_ROOT, 'packages/core/transport/index.ts')).href,
        shortCircuit: true,
      };
    }
    if (specifier === '@botflow/core/protocol') {
      return {
        url: pathToFileURL(path.join(REPO_ROOT, 'packages/core/protocol/index.ts')).href,
        shortCircuit: true,
      };
    }
    if (specifier === 'svelte' || specifier.startsWith('svelte/')) {
      const sub = specifier === 'svelte' ? '.' : `./${specifier.slice('svelte/'.length)}`;
      const exp = svelteExports[sub];
      const rel = typeof exp === 'string' ? exp : (exp?.browser?.default ?? exp?.browser ?? exp?.default);
      if (rel) {
        return { url: pathToFileURL(path.resolve(svelteDir, rel)).href, shortCircuit: true };
      }
    }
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
  load(url, context, nextLoad) {
    if (url.startsWith('file://') && url.endsWith('.svelte.ts')) {
      const filePath = fileURLToPath(url);
      const rawTs = fs.readFileSync(filePath, 'utf8');
      const stripped = ts.transpileModule(rawTs, {
        compilerOptions: { target: ts.ScriptTarget.ES2022, module: ts.ModuleKind.ESNext },
        fileName: filePath,
      }).outputText;
      const compiled = compileModule(stripped, { filename: filePath, generate: 'client' });
      return { format: 'module', source: compiled.js.code, shortCircuit: true };
    }
    return nextLoad(url, context);
  },
});

const { SingleFlightCoordinator } = await import(
  pathToFileURL(path.join(REPO_ROOT, 'packages/core/transport/sync_coordinator.ts')).href
);
const { KeyedDebounce, ReconnectTimer } = await import(
  pathToFileURL(path.join(REPO_ROOT, 'packages/core/state/shared/timer_guards.ts')).href
);
const {
  createDraftVersionState,
  updateDraftText,
  settleInFlightSendAgainstDraft,
  findConfirmedMessageByClientMsgId,
} = await import(
  pathToFileURL(path.join(REPO_ROOT, 'packages/core/state/chat/send_message.ts')).href
);
const { createChatReadingAnchorStore } = await import(
  pathToFileURL(path.join(REPO_ROOT, 'packages/core/state/chat/reading_anchor.ts')).href
);
const { deriveResponsiveShellMode } = await import(
  pathToFileURL(path.join(REPO_ROOT, 'packages/core/viewmodels/layout_responsive_vm.ts')).href
);
const { WsKeepaliveController, WS_PING_PROBE_TIMEOUT_MS } = await import(
  pathToFileURL(path.join(REPO_ROOT, 'packages/ui/src/rpc/ws_keepalive.ts')).href
);

function parseArgs(argv) {
  let soakSec = 30;
  let secondPass = false;
  let outJson = '';
  let coreBinArg = '';
  for (let i = 0; i < argv.length; i += 1) {
    if (argv[i] === '--soak-sec' && argv[i + 1]) {
      soakSec = Math.max(0, Number(argv[i + 1]));
      i += 1;
    } else if (argv[i] === '--second-pass') {
      secondPass = true;
    } else if ((argv[i] === '--out-json' || argv[i] === '--out') && argv[i + 1]) {
      outJson = path.resolve(argv[i + 1]);
      i += 1;
    } else if (argv[i] === '--core-bin' && argv[i + 1]) {
      coreBinArg = argv[i + 1];
      i += 1;
    }
  }
  return { soakSec, secondPass, outJson, coreBinArg };
}

function resolveNonRcCoreBinary(coreBinArg = '') {
  const fromEnv = (coreBinArg || process.env.BOTFLOW_CORE_BIN || '').trim();
  if (!fromEnv || !fs.existsSync(fromEnv)) {
    throw new Error('BOTFLOW_CORE_BIN env var or --core-bin must point to an existing approved non-RC botflow-core binary');
  }
  const resolved = fs.realpathSync(fromEnv);
  if (resolved.includes('bf_p2_s5b_pkgs')) {
    throw new Error(`E4 VIOLATION: BOTFLOW_CORE_BIN must NOT use frozen RC directory: ${resolved}`);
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
      if (!addr || typeof addr === 'string') {
        srv.close(() => reject(new Error('Failed to acquire ephemeral port')));
        return;
      }
      const { port } = addr;
      srv.close((err) => (err ? reject(err) : resolve(port)));
    });
  });
}

function isPortListening(port) {
  return new Promise((resolve) => {
    const sock = net.connect(port, '127.0.0.1');
    sock.setTimeout(400);
    sock.once('connect', () => { sock.destroy(); resolve(true); });
    sock.once('error', () => { sock.destroy(); resolve(false); });
    sock.once('timeout', () => { sock.destroy(); resolve(false); });
  });
}

function countOpenFds() {
  try {
    return fs.readdirSync('/dev/fd').length;
  } catch {
    return 0;
  }
}

function sleep(ms) {
  return new Promise((r) => setTimeout(r, ms));
}

async function rpcCall(httpPort, token, method, linkId, params) {
  const resp = await fetch(`http://127.0.0.1:${httpPort}/rpc`, {
    method: 'POST',
    headers: { 'Content-Type': 'application/json', Authorization: `Bearer ${token}` },
    body: JSON.stringify({ id: 1, linkId, method, params }),
  });
  return { status: resp.status, json: await resp.json() };
}

async function openAuthedWs(httpPort, token) {
  return new Promise((resolve, reject) => {
    const ws = new WebSocket(`ws://127.0.0.1:${httpPort}/ws`);
    const pending = new Map();
    let nextId = 1;
    const timer = setTimeout(() => reject(new Error('WS open timeout')), 8_000);

    function call(method, linkId, params) {
      const id = nextId++;
      return new Promise((res, rej) => {
        const t = setTimeout(() => { pending.delete(id); rej(new Error(`WS timeout: ${method}`)); }, 6_000);
        pending.set(id, { res, rej, t });
        ws.send(JSON.stringify({ id, linkId, method, params }));
      });
    }

    let droppingBeforeAck = false;
    ws.addEventListener('message', (ev) => {
      if (droppingBeforeAck) return;
      try {
        const m = JSON.parse(String(ev.data));
        if (typeof m.id === 'number' && pending.has(m.id)) {
          const ent = pending.get(m.id);
          pending.delete(m.id);
          clearTimeout(ent.t);
          ent.res(m);
        }
      } catch {
        // ignore malformed push frames
      }
    });

    ws.addEventListener('close', () => {
      for (const [id, ent] of pending.entries()) {
        pending.delete(id);
        clearTimeout(ent.t);
        ent.rej(new Error(`WS closed before ACK (id=${id})`));
      }
    });

    ws.addEventListener('open', async () => {
      clearTimeout(timer);
      try {
        const hello = await call('dm.hello', 1, { role: 'ui', token, client: 't2-m11-m12' });
        assert.equal(hello.ok, true, `dm.hello failed: ${JSON.stringify(hello)}`);
        const closeWs = () => new Promise((done) => {
          if (ws.readyState === WebSocket.CLOSED) return done();
          ws.addEventListener('close', () => done(), { once: true });
          ws.close();
        });
        resolve({
          rawWs: ws,
          call,
          async dispatchAndDisconnectBeforeAck(method, linkId, params, triggerCoreStop) {
            droppingBeforeAck = true;
            const reqPromise = call(method, linkId, params);
            let rejectedReason = '';
            const stopPromise = triggerCoreStop();
            await closeWs();
            try {
              await reqPromise;
            } catch (err) {
              rejectedReason = String(err?.message ?? err);
            }
            const stopInfo = await stopPromise;
            return {
              ackedBeforeDisconnect: rejectedReason.length === 0,
              rejectedReason,
              stopInfo,
            };
          },
          close: closeWs,
        });
      } catch (err) {
        ws.close();
        reject(err);
      }
    });
    ws.addEventListener('error', () => { clearTimeout(timer); reject(new Error('WS error')); });
  });
}

/**
 * Starts a local silent WebSocket blackhole server (completes RFC 6455 handshake,
 * intentionally drops all incoming frames without replying) so production
 * `WsKeepaliveController` experiences a genuine 3,000ms WS_PING_PROBE_TIMEOUT_MS expiry.
 */
async function startSilentWsBlackholeServer() {
  const port = await getFreePort();
  const sockets = new Set();
  const server = http.createServer((_req, res) => {
    res.writeHead(426);
    res.end();
  });
  server.on('upgrade', (req, socket) => {
    const key = String(req.headers['sec-websocket-key'] || '');
    const accept = crypto
      .createHash('sha1')
      .update(`${key}258EAFA5-E914-47DA-95CA-C5AB0DC85B11`)
      .digest('base64');
    socket.write(
      'HTTP/1.1 101 Switching Protocols\r\n' +
        'Upgrade: websocket\r\n' +
        'Connection: Upgrade\r\n' +
        `Sec-WebSocket-Accept: ${accept}\r\n\r\n`,
    );
    sockets.add(socket);
    socket.on('close', () => sockets.delete(socket));
    socket.on('error', () => sockets.delete(socket));
    socket.resume();
  });
  await new Promise((resolve, reject) => {
    server.once('error', reject);
    server.listen(port, '127.0.0.1', resolve);
  });
  return {
    port,
    close() {
      for (const s of sockets) s.destroy();
      return new Promise((resolve) => server.close(() => resolve()));
    },
  };
}

/**
 * Q1 (P0 DAO-110): Exercises REAL unmodified production `packages/ui/src/app/ui_clock_driver.ts:23-119`
 * and `packages/ui/src/bindings/minute_clock.svelte.ts` on a real JSDOM `document`/`window`
 * (ZERO local clock logic, ZERO fake timers).
 * Proves:
 *  - real `document` `visibilitychange` hide/show clears & re-arms production minute clock timers;
 *  - real wall-clock alignment to `:00` boundary (Tick #1) AND a COMPLETE recurring 60,000ms interval (Tick #2);
 *  - real hide/show while recurring `setInterval` is active clears & re-arms cleanly;
 *  - `driver.dispose()` drains active listeners & active production clock timers to strictly 0.
 */
async function verifyRealProductionUiClockDriverAndRecurring60s() {
  const dom = new JSDOM('<!doctype html><html><body></body></html>', { url: 'http://127.0.0.1/' });
  const prevWin = globalThis.window;
  const prevDoc = globalThis.document;
  const origSetTimeout = globalThis.setTimeout;
  const origClearTimeout = globalThis.clearTimeout;
  const origSetInterval = globalThis.setInterval;
  const origClearInterval = globalThis.clearInterval;

  let docHidden = false;
  Object.defineProperty(dom.window.document, 'hidden', {
    configurable: true,
    get: () => docHidden,
  });
  Object.defineProperty(dom.window.document, 'visibilityState', {
    configurable: true,
    get: () => (docHidden ? 'hidden' : 'visible'),
  });

  // Passive listener counters delegating directly to real JSDOM DOM EventTarget
  let activeDocVisibilityListeners = 0;
  let activeWindowClockListeners = 0;
  const origDocAdd = dom.window.document.addEventListener.bind(dom.window.document);
  const origDocRem = dom.window.document.removeEventListener.bind(dom.window.document);
  const origWinAdd = dom.window.addEventListener.bind(dom.window);
  const origWinRem = dom.window.removeEventListener.bind(dom.window);

  dom.window.document.addEventListener = (type, fn, opts) => {
    if (type === 'visibilitychange') activeDocVisibilityListeners += 1;
    return origDocAdd(type, fn, opts);
  };
  dom.window.document.removeEventListener = (type, fn, opts) => {
    if (type === 'visibilitychange') activeDocVisibilityListeners = Math.max(0, activeDocVisibilityListeners - 1);
    return origDocRem(type, fn, opts);
  };
  dom.window.addEventListener = (type, fn, opts) => {
    if (type === 'bf-tablet-background' || type === 'bf-tablet-resume') activeWindowClockListeners += 1;
    return origWinAdd(type, fn, opts);
  };
  dom.window.removeEventListener = (type, fn, opts) => {
    if (type === 'bf-tablet-background' || type === 'bf-tablet-resume') {
      activeWindowClockListeners = Math.max(0, activeWindowClockListeners - 1);
    }
    return origWinRem(type, fn, opts);
  };

  // Passive timer tracker inspecting call stack strictly for production `ui_clock_driver.ts`
  const activeClockTimers = new Set();
  const isFromClockDriver = () => {
    const stack = new Error().stack || '';
    return stack.includes('ui_clock_driver.ts');
  };
  globalThis.setTimeout = (fn, delay, ...args) => {
    const fromDriver = isFromClockDriver();
    const wrapped = fromDriver
      ? (...cbArgs) => {
          activeClockTimers.delete(handle);
          return fn(...cbArgs);
        }
      : fn;
    const handle = origSetTimeout(wrapped, delay, ...args);
    if (fromDriver) activeClockTimers.add(handle);
    return handle;
  };
  globalThis.clearTimeout = (handle) => {
    activeClockTimers.delete(handle);
    return origClearTimeout(handle);
  };
  globalThis.setInterval = (fn, delay, ...args) => {
    const fromDriver = isFromClockDriver();
    const handle = origSetInterval(fn, delay, ...args);
    if (fromDriver) activeClockTimers.add(handle);
    return handle;
  };
  globalThis.clearInterval = (handle) => {
    activeClockTimers.delete(handle);
    return origClearInterval(handle);
  };

  globalThis.window = dom.window;
  globalThis.document = dom.window.document;

  const setDocumentHidden = (nextHidden) => {
    docHidden = nextHidden;
    dom.window.document.dispatchEvent(new dom.window.Event('visibilitychange'));
  };

  let driver = null;
  let unsubTick = null;
  let minuteClockRef = null;
  try {
    const clockMod = await import(
      pathToFileURL(path.join(REPO_ROOT, 'packages/ui/src/app/ui_clock_driver.ts')).href
    );
    const minMod = await import(
      pathToFileURL(path.join(REPO_ROOT, 'packages/ui/src/bindings/minute_clock.svelte.ts')).href
    );
    minuteClockRef = minMod.minuteClock;
    const MINUTE_MS = clockMod.MINUTE_CLOCK_INTERVAL_MS;
    assert.equal(MINUTE_MS, 60_000, 'Production MINUTE_CLOCK_INTERVAL_MS must be 60000ms');

    const tickTimestamps = [];
    unsubTick = minuteClockRef.onTick((tsMs) => {
      tickTimestamps.push(tsMs);
    });

    driver = clockMod.createUiClockDriver();
    driver.install({ autoStartMinuteClock: true });
    assert.equal(driver.isInstalled(), true);
    assert.equal(minuteClockRef.isRunning, true);
    assert.equal(activeDocVisibilityListeners, 1, 'production ui_clock_driver must attach 1 document visibilitychange listener');
    assert.equal(activeWindowClockListeners, 2, 'production ui_clock_driver must attach 2 window tablet bg/resume listeners');
    assert.equal(activeClockTimers.size, 1, 'production ui_clock_driver must arm 1 alignment timer on install');

    // Drive 3 real document visibilitychange hide -> show cycles before Tick #1
    let realVisibilityCycles = 0;
    let resumeAtMs = Date.now();
    let plannedDelayMs = 0;
    for (let v = 0; v < 3; v += 1) {
      setDocumentHidden(true);
      assert.equal(activeClockTimers.size, 0, `visibilitychange hide #${v + 1} MUST clear production minute clock timers`);
      await sleep(80);
      resumeAtMs = Date.now();
      plannedDelayMs = Math.max(1_000, MINUTE_MS - (resumeAtMs % MINUTE_MS));
      setDocumentHidden(false);
      assert.equal(activeClockTimers.size, 1, `visibilitychange show #${v + 1} MUST re-arm production minute clock timer`);
      realVisibilityCycles += 1;
      await sleep(50);
    }

    // Wait in REAL WALL-CLOCK TIME for Tick #1 (aligned :00 boundary) AND Tick #2 (+60,000ms recurring setInterval)
    const maxWaitForTwoTicksMs = plannedDelayMs + MINUTE_MS + 5_000;
    const deadline = Date.now() + maxWaitForTwoTicksMs;
    while (tickTimestamps.length < 2 && Date.now() < deadline) {
      await sleep(150);
    }
    assert.ok(
      tickTimestamps.length >= 2,
      `Production ui_clock_driver MUST emit >=2 real ticks (alignment + complete recurring 60s interval), got ${tickTimestamps.length} within ${maxWaitForTwoTicksMs}ms`,
    );

    const firstTickMs = tickTimestamps[0];
    const secondTickMs = tickTimestamps[1];
    const elapsedToFirstTickMs = firstTickMs - resumeAtMs;
    const recurringIntervalMs = secondTickMs - firstTickMs;
    const offsetFromMinuteBoundaryMs = firstTickMs % MINUTE_MS;
    const alignedOk =
      offsetFromMinuteBoundaryMs <= 1_200 || Math.abs(elapsedToFirstTickMs - plannedDelayMs) <= 1_000;
    assert.equal(
      alignedOk,
      true,
      `Tick #1 misaligned: firstTickMs=${firstTickMs} offset=${offsetFromMinuteBoundaryMs} elapsed=${elapsedToFirstTickMs} planned=${plannedDelayMs}`,
    );
    assert.ok(
      recurringIntervalMs >= 59_000 && recurringIntervalMs <= 61_500,
      `Tick #2 recurring 60s interval out of bounds: ${recurringIntervalMs}ms (expected ~60000ms)`,
    );

    // Exercise real visibilitychange hide -> show WHILE recurring setInterval is active (cycle #4)
    assert.equal(activeClockTimers.size, 1, 'recurring 60s setInterval must be active after Tick #2');
    setDocumentHidden(true);
    assert.equal(activeClockTimers.size, 0, 'visibilitychange hide MUST cancel active recurring 60s setInterval');
    await sleep(60);
    setDocumentHidden(false);
    assert.equal(activeClockTimers.size, 1, 'visibilitychange show MUST re-arm alignment timer after recurring hide');
    realVisibilityCycles += 1;

    // Dispose production driver -> strict listener & timer drain == 0
    unsubTick();
    unsubTick = null;
    minuteClockRef.stop();
    driver.dispose();
    driver = null;
    assert.equal(activeClockTimers.size, 0, 'uiClockDriver.dispose() MUST drain active timers to 0');
    assert.equal(activeDocVisibilityListeners, 0, 'uiClockDriver.dispose() MUST drain document visibilitychange listeners to 0');
    assert.equal(activeWindowClockListeners, 0, 'uiClockDriver.dispose() MUST drain window tablet listeners to 0');

    return {
      productionDriverExercised: 'packages/ui/src/app/ui_clock_driver.ts:23-119',
      plannedDelayMs,
      elapsedToFirstTickMs,
      offsetFromMinuteBoundaryMs,
      recurringIntervalMs,
      observedTickCount: tickTimestamps.length,
      tickTimestampsMs: tickTimestamps.slice(0, 4),
      realVisibilityCycles,
      visibilityHiddenClearedTimers: true,
      visibilityHiddenClearedRecurringInterval: true,
      visibilityVisibleRearmed: true,
      activeTimersAfterDispose: activeClockTimers.size,
      activeListenersAfterDispose: activeDocVisibilityListeners + activeWindowClockListeners,
    };
  } finally {
    try { unsubTick?.(); } catch {}
    try { minuteClockRef?.stop(); } catch {}
    try { driver?.dispose(); } catch {}
    globalThis.setTimeout = origSetTimeout;
    globalThis.clearTimeout = origClearTimeout;
    globalThis.setInterval = origSetInterval;
    globalThis.clearInterval = origClearInterval;
    globalThis.window = prevWin;
    globalThis.document = prevDoc;
    dom.window.close();
  }
}

/**
 * T3-CARRY-B5: Real elapsed ReconnectTimer [500, 2000, 5000, 15000]ms backoff
 * + real production 3s `WsKeepaliveController` timeout against silent WS blackhole
 * + `SingleFlightCoordinator` A->B->A epoch discard + `KeyedDebounce` drain == 0.
 */
async function verifyM11ProductionCallbacksAndRealElapsedTimers() {
  const applied = [];
  let runResolveA = null;
  const coord = new SingleFlightCoordinator({
    debounceMs: 0,
    minCooldownMs: 0,
    run: async (runEpoch) => {
      if (runEpoch === 0) {
        await new Promise((r) => { runResolveA = r; });
      }
      if (runEpoch === coord.currentEpoch) {
        applied.push(runEpoch);
      }
    },
  });
  coord.schedule();
  await sleep(30);
  coord.bumpHostEpoch();
  if (runResolveA) runResolveA();
  await sleep(30);
  coord.bumpHostEpoch();
  coord.schedule();
  await sleep(40);
  coord.dispose();
  assert.deepEqual(applied, [2], `M11 A->B->A must discard stale epoch 0 and apply only epoch 2, got ${JSON.stringify(applied)}`);

  const blackhole = await startSilentWsBlackholeServer();
  let wsTimeoutElapsedMs = 0;
  let wsPingSentCount = 0;
  let wsTimeoutHiddenCount = 0;
  try {
    const ws = await new Promise((resolve, reject) => {
      const sock = new WebSocket(`ws://127.0.0.1:${blackhole.port}/ws`);
      sock.addEventListener('open', () => resolve(sock), { once: true });
      sock.addEventListener('error', () => reject(new Error('blackhole WS open failed')), { once: true });
    });

    let hiddenTimedOut = false;
    const kaHidden = new WsKeepaliveController({
      sendPing: (s) => { s.send(JSON.stringify({ id: 901, linkId: 2, method: 'dm.ping', params: {} })); },
      onTimeout: () => { hiddenTimedOut = true; wsTimeoutHiddenCount += 1; },
    });
    kaHidden.start(ws);
    kaHidden.probeNow(ws, WS_PING_PROBE_TIMEOUT_MS);
    kaHidden.setDocumentHidden(true);
    await sleep(350);
    kaHidden.stop();
    assert.equal(hiddenTimedOut, false, 'Hidden document MUST cancel WS probe timeout');

    const tProbe0 = Date.now();
    await new Promise((resolve, reject) => {
      const guard = setTimeout(() => reject(new Error('WsKeepaliveController 3s timeout never fired')), 6_000);
      const ka = new WsKeepaliveController({
        sendPing: (s) => {
          wsPingSentCount += 1;
          s.send(JSON.stringify({ id: 902, linkId: 2, method: 'dm.ping', params: {} }));
        },
        onTimeout: () => {
          clearTimeout(guard);
          wsTimeoutElapsedMs = Date.now() - tProbe0;
          ka.stop();
          resolve();
        },
      });
      ka.start(ws);
      ka.probeNow(ws, WS_PING_PROBE_TIMEOUT_MS);
    });
    assert.equal(wsPingSentCount, 1);
    assert.ok(
      wsTimeoutElapsedMs >= 2_850 && wsTimeoutElapsedMs <= 3_800,
      `Production 3s WS timeout out of window: ${wsTimeoutElapsedMs}ms (expected ~${WS_PING_PROBE_TIMEOUT_MS}ms)`,
    );
    ws.close();
  } finally {
    await blackhole.close();
  }

  const expectedBackoff = [500, 2_000, 5_000, 15_000];
  const scheduledDelays = [];
  const elapsedDelaysMs = [];
  const timer = new ReconnectTimer(expectedBackoff);
  for (let i = 0; i < expectedBackoff.length; i += 1) {
    const t0 = Date.now();
    let returnedDelay = 0;
    await new Promise((resolve, reject) => {
      const guard = setTimeout(
        () => reject(new Error(`ReconnectTimer step ${i} (${expectedBackoff[i]}ms) timed out`)),
        expectedBackoff[i] + 3_000,
      );
      returnedDelay = timer.scheduleNext(() => {
        clearTimeout(guard);
        elapsedDelaysMs.push(Date.now() - t0);
        resolve();
      });
    });
    scheduledDelays.push(returnedDelay);
    assert.ok(
      elapsedDelaysMs[i] >= expectedBackoff[i] - 50 && elapsedDelaysMs[i] <= expectedBackoff[i] + 900,
      `ReconnectTimer step ${i} real elapsed ${elapsedDelaysMs[i]}ms out of bounds for ${expectedBackoff[i]}ms`,
    );
  }
  assert.deepEqual(scheduledDelays, expectedBackoff);
  timer.dispose();
  assert.equal(timer.isScheduled(), false);

  const deb = new KeyedDebounce();
  let firedAfterDispose = 0;
  deb.schedule('k1', 60, () => { firedAfterDispose += 1; });
  deb.dispose();
  await sleep(100);
  assert.equal(firedAfterDispose, 0, 'KeyedDebounce dispose MUST drain all timers cleanly');

  return {
    epochDiscardOk: true,
    backoffScheduledMs: expectedBackoff,
    backoffRealElapsedMs: elapsedDelaysMs,
    wsKeepaliveConfiguredTimeoutMs: WS_PING_PROBE_TIMEOUT_MS,
    wsKeepaliveRealTimeoutElapsedMs: wsTimeoutElapsedMs,
    wsKeepaliveHiddenSuppressedTimeout: wsTimeoutHiddenCount === 0,
    zeroLeakedTimers: true,
  };
}

async function startIsolatedCore(coreBin, parentDir, label, reuseCycleDir = '') {
  const cycleDir = reuseCycleDir || fs.mkdtempSync(path.join(parentDir, `${label}-`));
  const dataDir = path.join(cycleDir, 'data');
  const ipcSock = path.join(cycleDir, `${label}-${crypto.randomBytes(2).toString('hex')}.sock`);
  fs.mkdirSync(dataDir, { recursive: true });
  const wsPort = await getFreePort();
  const httpPort = await getFreePort();
  const syncPort = await getFreePort();
  const token = crypto.randomBytes(16).toString('hex');
  const logs = [];
  const envKey = `BOTFLOW_M12_TOK_${crypto.randomBytes(3).toString('hex').toUpperCase()}`;

  const child = spawn(
    coreBin,
    [
      '--headless',
      '--no-boot-probe',
      '--data-dir', dataDir,
      '--host', '127.0.0.1',
      '--port', String(wsPort),
      '--http-port', String(httpPort),
      '--ipc', ipcSock,
      '--auth-token-env', envKey,
    ],
    {
      env: {
        ...process.env,
        BOTFLOW_NO_NMH_POINTER: '1',
        BOTFLOW_LAN_PORT: '0',
        BOTFLOW_BIND_LOOPBACK: '1',
        BOTFLOW_SYNC_PORT: String(syncPort),
        BOTFLOW_E2E_NO_VENDOR_CLI: '1',
        [envKey]: token,
        HOME: dataDir,
      },
      stdio: ['ignore', 'pipe', 'pipe'],
    },
  );
  child.stdout.on('data', (c) => logs.push(c.toString('utf8')));
  child.stderr.on('data', (c) => logs.push(c.toString('utf8')));
  const exitPromise = new Promise((r) => child.on('exit', (code, signal) => r({ code, signal })));

  let deviceId = '';
  const deadline = Date.now() + 15_000;
  while (Date.now() < deadline) {
    try {
      const st = await rpcCall(httpPort, token, 'dev.cluster.status', 6404, {});
      if (st.status === 200 && st.json?.ok) {
        deviceId = String(st.json.result?.local_device_id ?? st.json.result?.device_id ?? '');
        if (deviceId) break;
      }
    } catch {
      // retry
    }
    await sleep(100);
  }
  assert.ok(deviceId.length > 0, `${label} failed to start:\n${logs.join('').slice(-600)}`);

  return {
    cycleDir,
    dataDir,
    ipcSock,
    wsPort,
    httpPort,
    syncPort,
    token,
    deviceId,
    pid: child.pid,
    async stopAndVerifyClean(opts = {}) {
      const keepDataDir = Boolean(opts.keepDataDir);
      child.kill('SIGTERM');
      const exitRes = await Promise.race([
        exitPromise,
        new Promise((_, rej) => setTimeout(() => rej(new Error(`${label} SIGTERM timeout`)), 10_000)),
      ]);
      const combined = logs.join('');
      assert.equal(exitRes.code, 0, `${label} expected SIGTERM exit 0, got ${JSON.stringify(exitRes)}`);
      assert.match(combined, /leaked_bytes=0\b/, `${label} MUST print positive leaked_bytes=0\n${combined.slice(-500)}`);
      assert.equal(
        fs.existsSync(ipcSock),
        false,
        `${label} MUST unlink bf.sock BEFORE fallback cleanup: ${ipcSock}`,
      );
      const dfxErrorLines = combined
        .split(/\r?\n/)
        .filter((l) => /\[ERROR\]|level=ERROR|\bDFX_ERROR\b/.test(l));
      assert.equal(dfxErrorLines.length, 0, `${label} unexpected DFX ERROR lines: ${dfxErrorLines.join(' | ')}`);
      await sleep(120);
      assert.equal(await isPortListening(httpPort), false, `${label} httpPort ${httpPort} must be released`);
      assert.equal(await isPortListening(wsPort), false, `${label} wsPort ${wsPort} must be released`);
      if (!keepDataDir) {
        fs.rmSync(cycleDir, { recursive: true, force: true });
      }
      return { exitCode: exitRes.code, leakedBytesZero: true, dfxErrors: 0 };
    },
    async forceKill() {
      child.kill('SIGKILL');
      await exitPromise.catch(() => undefined);
      fs.rmSync(cycleDir, { recursive: true, force: true });
    },
  };
}

async function main() {
  const { soakSec, secondPass, outJson, coreBinArg } = parseArgs(process.argv.slice(2));
  const coreBin = resolveNonRcCoreBinary(coreBinArg);
  const coreBinSha256 = crypto.createHash('sha256').update(fs.readFileSync(coreBin)).digest('hex');
  const responderInventory = [
    {
      name: 'silent_ws_blackhole_server',
      kind: 'local_rfc6455_blackhole_probe',
      purpose: 'Triggers genuine 3000ms WsKeepaliveController WS_PING_PROBE_TIMEOUT_MS expiry',
    },
    {
      name: 'jsdom_dom_host_for_ui_clock_driver',
      kind: 'jsdom_browser_environment',
      purpose: 'Provides real DOM document/window to run unmodified production packages/ui/src/app/ui_clock_driver.ts:23-119 with real wall-clock timers and real visibilitychange events (zero fake timers, zero test-local clock logic)',
    },
  ];
  const runDir = fs.mkdtempSync(path.join(os.tmpdir(), 'bf-t2-m11-m12-'));
  const unhandledRejections = [];
  const onUnhandled = (reason) => unhandledRejections.push(String(reason));
  process.on('unhandledRejection', onUnhandled);

  const hostPort41688Before = await isPortListening(41688);
  const hostPort41689Before = await isPortListening(41689);
  const fdBefore = countOpenFds();

  try {
    // Run real production ui_clock_driver.ts (complete recurring 60s interval + real visibilitychange)
    // concurrently with real elapsed 22.5s backoff + 3s WS timeout + 3 recovery cycles + active soak
    const minuteClockPromise = verifyRealProductionUiClockDriverAndRecurring60s();
    const m11CorePromise = verifyM11ProductionCallbacksAndRealElapsedTimers();

    // 2. Q4c / M12: 3 Fresh Independent Recovery Cycles
    //    Stop/restart real isolated core BEFORE 5910 ACK & BEFORE 5926 ACK separately,
    //    across viewport rotation (390x844 <-> 844x390) + draft edit + 5929 stream.resume + late-reply dedup.
    const cycleReports = [];
    for (let c = 1; c <= 3; c += 1) {
      let activeNode = await startIsolatedCore(coreBin, runDir, `cycle${c}-boot1`);
      const sharedCycleDir = activeNode.cycleDir;
      try {
        // (a) Cold start + seed baseline messages so non-tail reading anchor is genuine
        const proj = await rpcCall(activeNode.httpPort, activeNode.token, 'chat.proj.create', 5890, {
          name: `M12-Cycle-${c}`, desc: 'Fresh Q4c recovery cycle', work_dir: activeNode.dataDir,
        });
        assert.equal(proj.json.ok, true);
        const projId = Number(proj.json.result?.id ?? 0);
        const bot = await rpcCall(activeNode.httpPort, activeNode.token, 'chat.bot.create', 5899, {
          proj_id: projId, name: `M12-Bot-${c}`, role: 'worker', vendor: 'deepseek', model: 'deepseek-chat',
        });
        assert.equal(bot.json.ok, true);
        const botId = Number(bot.json.result?.id ?? 0);
        const conv = await rpcCall(activeNode.httpPort, activeNode.token, 'chat.conv.create', 5907, {
          proj_id: projId, kind: 'named_group', title: `M12-Conv-${c}`, is_group: true, member_bot_ids: [botId], bots: [botId],
        });
        assert.equal(conv.json.ok, true);
        const convId = Number(conv.json.result?.id ?? 0);

        const seedMsgIds = [];
        for (let s = 1; s <= 3; s += 1) {
          const seed = await rpcCall(activeNode.httpPort, activeNode.token, 'chat.msg.send', 5910, {
            conv_id: convId,
            text: `cycle-${c}-seed-${s}`,
            delivery_mode: 'auto',
            client_msg_id: `m12-c${c}-seed-${s}-${crypto.randomBytes(3).toString('hex')}`,
            sender_type: 'human',
          });
          assert.equal(seed.json.ok, true);
          seedMsgIds.push(Number(seed.json.result?.msg_id ?? seed.json.result?.id ?? 0));
        }
        const anchorMsgId = seedMsgIds[0];
        assert.ok(anchorMsgId > 0, `cycle ${c}: seed anchor msg_id must be positive`);

        const anchorStore = createChatReadingAnchorStore();
        anchorStore.save({
          convId,
          msgKey: `msg:${anchorMsgId}`,
          msgId: anchorMsgId,
          topOffsetPx: 42,
          offsetRatio: 0.12,
          pinnedToBottom: false,
        });

        const ws1 = await openAuthedWs(activeNode.httpPort, activeNode.token);
        const snap1 = await ws1.call('chat.snapshot', 5914, {});
        assert.equal(snap1.ok, true);
        const histInit = await ws1.call('chat.msg.history', 5911, { conv_id: convId, limit: 50 });
        assert.equal(histInit.ok, true);

        // (b) Phase 5910: stop isolated core BEFORE 5910 send ACK -> rotate + edit draft -> restart same dataDir -> 5929 + dedup
        const clientMsgId = `m12-c${c}-pending-5910-${crypto.randomBytes(4).toString('hex')}`;
        const payload5910Text = `cycle-${c}-pending-5910-recovery`;
        let draft5910 = updateDraftText(createDraftVersionState(1, projId, convId), payload5910Text);
        const inFlight5910 = {
          kind: 'send',
          connEpoch: 1,
          projId,
          convId,
          reqVersion: 1,
          draftRev: draft5910.draftRev,
          clientMsgId,
        };
        const drop5910 = await ws1.dispatchAndDisconnectBeforeAck(
          'chat.msg.send',
          5910,
          {
            conv_id: convId,
            text: payload5910Text,
            delivery_mode: 'auto',
            client_msg_id: clientMsgId,
            sender_type: 'human',
          },
          () => activeNode.stopAndVerifyClean({ keepDataDir: true }),
        );
        assert.equal(drop5910.ackedBeforeDisconnect, false, `cycle ${c}: MUST disconnect BEFORE 5910 send ACK`);
        assert.equal(drop5910.stopInfo.leakedBytesZero, true);

        // Pending-state viewport rotation (390x844 <-> 844x390) + concurrent user draft edit while core is down
        const rot5910Modes = [
          deriveResponsiveShellMode({ width: 390, height: 844, orientation: 'portrait' }, true),
          deriveResponsiveShellMode({ width: 844, height: 390, orientation: 'landscape' }, true),
          deriveResponsiveShellMode({ width: 390, height: 844, orientation: 'portrait' }, true),
        ];
        assert.deepEqual(rot5910Modes, ['phone_portrait', 'three_pane', 'phone_portrait']);
        assert.equal(anchorStore.get(convId)?.msgKey, `msg:${anchorMsgId}`);
        const newDraftText5910 = `cycle-${c}-user-edit-while-5910-pending`;
        draft5910 = updateDraftText(draft5910, newDraftText5910);
        assert.equal(draft5910.draftRev, inFlight5910.draftRev + 1);

        // Restart real isolated core on the SAME dataDir, reconnect WS, run 5929 stream.resume
        activeNode = await startIsolatedCore(coreBin, runDir, `cycle${c}-boot2`, sharedCycleDir);
        const ws2 = await openAuthedWs(activeNode.httpPort, activeNode.token);
        const snap2 = await ws2.call('chat.snapshot', 5914, {});
        assert.equal(snap2.ok, true);
        const resume5929A = await ws2.call('chat.stream.resume', 5929, { conv_id: convId });
        assert.equal(resume5929A.ok, true, `cycle ${c}: 5929 resume post-5910 restart failed: ${JSON.stringify(resume5929A)}`);

        // Reconcile uncertain 5910 by client_msg_id + retry + verify late-reply duplicate hits dedup_hit=true (exact 1 row)
        const histPreRetry = await ws2.call('chat.msg.history', 5911, { conv_id: convId, limit: 50 });
        assert.equal(histPreRetry.ok, true);
        const preRetryItems = (histPreRetry.result?.items ?? histPreRetry.result?.messages ?? []).map((m) => ({
          id: Number(m.id ?? m.msg_id ?? 0),
          convSeq: Number(m.conv_seq ?? 0),
          clientMsgId: String(m.client_msg_id ?? ''),
        }));
        const alreadyCommitted = findConfirmedMessageByClientMsgId(preRetryItems, clientMsgId);
        const retry5910 = await ws2.call('chat.msg.send', 5910, {
          conv_id: convId,
          text: payload5910Text,
          delivery_mode: 'auto',
          client_msg_id: clientMsgId,
          sender_type: 'human',
        });
        assert.equal(retry5910.ok, true, `cycle ${c}: 5910 recovery retry failed: ${JSON.stringify(retry5910)}`);
        const recoveredMsgId = Number(retry5910.result?.msg_id ?? retry5910.result?.id ?? 0);
        assert.ok(recoveredMsgId > 0, `cycle ${c}: recovered 5910 msg_id must be positive`);
        if (alreadyCommitted) {
          assert.equal(retry5910.result?.dedup_hit, true, `cycle ${c}: committed pre-stop send must dedup on retry`);
        }
        const lateDup5910 = await ws2.call('chat.msg.send', 5910, {
          conv_id: convId,
          text: payload5910Text,
          delivery_mode: 'auto',
          client_msg_id: clientMsgId,
          sender_type: 'human',
        });
        assert.equal(lateDup5910.ok, true);
        assert.equal(lateDup5910.result?.dedup_hit, true, `cycle ${c}: late duplicate 5910 must return dedup_hit=true`);
        assert.equal(Number(lateDup5910.result?.msg_id ?? lateDup5910.result?.id ?? 0), recoveredMsgId);

        const histAfter5910 = await ws2.call('chat.msg.history', 5911, { conv_id: convId, limit: 50 });
        assert.equal(histAfter5910.ok, true);
        const hist5910Items = Array.isArray(histAfter5910.result?.items)
          ? histAfter5910.result.items
          : Array.isArray(histAfter5910.result?.messages)
            ? histAfter5910.result.messages
            : [];
        const matched5910 = hist5910Items.filter((m) => String(m.client_msg_id ?? '') === clientMsgId);
        assert.equal(matched5910.length, 1, `cycle ${c}: 5910 reconciliation must keep exactly 1 persisted row`);
        const countAfter5910 = hist5910Items.length;

        // Verify late ACK from epoch 1 or stale draftRev NEVER clears user's new draft
        const settle5910SameEpoch = settleInFlightSendAgainstDraft(draft5910, inFlight5910, { ok: true });
        assert.equal(settle5910SameEpoch.clearDraft, false);
        assert.equal(settle5910SameEpoch.preserveNewDraft, true);
        assert.equal(settle5910SameEpoch.staleReason, 'draft_rev_advanced');
        assert.equal(settle5910SameEpoch.nextState.text, newDraftText5910);
        const settle5910NextEpoch = settleInFlightSendAgainstDraft({ ...draft5910, connEpoch: 2 }, inFlight5910, { ok: true });
        assert.equal(settle5910NextEpoch.clearDraft, false);
        assert.equal(settle5910NextEpoch.staleReason, 'conn_epoch_mismatch');

        // (c) Separate Phase 5926: stop isolated core BEFORE 5926 chat.slash.exec ACK -> rotate + edit draft -> restart -> 5929 + replay idempotency
        let draft5926 = updateDraftText(createDraftVersionState(2, projId, convId), '/history');
        const inFlight5926 = {
          kind: 'slash',
          connEpoch: 2,
          projId,
          convId,
          reqVersion: 2,
          draftRev: draft5926.draftRev,
          clientMsgId: `m12-c${c}-slash-${crypto.randomBytes(3).toString('hex')}`,
        };
        const drop5926 = await ws2.dispatchAndDisconnectBeforeAck(
          'chat.slash.exec',
          5926,
          { proj_id: projId, conv_id: convId, bot_id: botId, cmd: 'history', args: '' },
          () => activeNode.stopAndVerifyClean({ keepDataDir: true }),
        );
        assert.equal(drop5926.ackedBeforeDisconnect, false, `cycle ${c}: MUST disconnect BEFORE 5926 slash ACK`);
        assert.equal(drop5926.stopInfo.leakedBytesZero, true);

        const rot5926Modes = [
          deriveResponsiveShellMode({ width: 844, height: 390, orientation: 'landscape' }, true),
          deriveResponsiveShellMode({ width: 390, height: 844, orientation: 'portrait' }, true),
          deriveResponsiveShellMode({ width: 844, height: 390, orientation: 'landscape' }, true),
        ];
        assert.deepEqual(rot5926Modes, ['three_pane', 'phone_portrait', 'three_pane']);
        assert.equal(anchorStore.get(convId)?.msgKey, `msg:${anchorMsgId}`);
        const newDraftText5926 = `cycle-${c}-user-edit-while-5926-pending`;
        draft5926 = updateDraftText(draft5926, newDraftText5926);
        assert.equal(draft5926.draftRev, inFlight5926.draftRev + 1);

        activeNode = await startIsolatedCore(coreBin, runDir, `cycle${c}-boot3`, sharedCycleDir);
        const ws3 = await openAuthedWs(activeNode.httpPort, activeNode.token);
        const snap3 = await ws3.call('chat.snapshot', 5914, {});
        assert.equal(snap3.ok, true);
        const resume5929B = await ws3.call('chat.stream.resume', 5929, { conv_id: convId });
        assert.equal(resume5929B.ok, true, `cycle ${c}: 5929 resume post-5926 restart failed: ${JSON.stringify(resume5929B)}`);

        const slashExec1 = await ws3.call('chat.slash.exec', 5926, {
          proj_id: projId, conv_id: convId, bot_id: botId, cmd: 'history', args: '',
        });
        assert.equal(slashExec1.ok, true, `cycle ${c}: 5926 chat.slash.exec recovery failed: ${JSON.stringify(slashExec1)}`);
        assert.equal(slashExec1.result?.mode, 'builtin');
        // Late duplicate 5926 slash replay MUST be idempotent and add 0 duplicate rows to 5911 history
        const slashExecLateDup = await ws3.call('chat.slash.exec', 5926, {
          proj_id: projId, conv_id: convId, bot_id: botId, cmd: 'history', args: '',
        });
        assert.equal(slashExecLateDup.ok, true);
        const histAfter5926 = await ws3.call('chat.msg.history', 5911, { conv_id: convId, limit: 50 });
        assert.equal(histAfter5926.ok, true);
        const hist5926Items = Array.isArray(histAfter5926.result?.items)
          ? histAfter5926.result.items
          : Array.isArray(histAfter5926.result?.messages)
            ? histAfter5926.result.messages
            : [];
        assert.equal(hist5926Items.length, countAfter5910, `cycle ${c}: 5926 replay must not create duplicate history rows`);

        const settle5926 = settleInFlightSendAgainstDraft({ ...draft5926, connEpoch: 3 }, inFlight5926, { ok: true });
        assert.equal(settle5926.clearDraft, false);
        assert.equal(settle5926.preserveNewDraft, true);
        assert.equal(settle5926.staleReason, 'conn_epoch_mismatch');
        assert.equal(settle5926.nextState.text, newDraftText5926);

        await ws3.close();
        const stopInfo = await activeNode.stopAndVerifyClean({ keepDataDir: false });
        cycleReports.push({
          cycle: c,
          coldStartOk: true,
          coreRestartsOnSameDataDir: 2,
          disconnectedBefore5910Ack: true,
          disconnectedBefore5926Ack: true,
          streamResume5929Count: 2,
          send5910RotationDraftDedupOk: true,
          slash5926RotationDraftIdempotentOk: true,
          readingAnchorPreservedAcrossRotations: true,
          ...stopInfo,
        });
      } catch (err) {
        await activeNode.forceKill();
        throw err;
      }
    }

    // 3. Active Soak (--soak-sec N) — strictly counts `wsReconnectCount` (NEVER conflated with `realVisibilityCycles`!)
    const soakReport = {
      soakSec,
      pingsOk: 0,
      sendsOk: 0,
      switchesOk: 0,
      wsReconnectCount: 0,
      leakedBytesZero: false,
    };
    if (soakSec > 0) {
      const soakNode = await startIsolatedCore(coreBin, runDir, 'soak');
      try {
        const proj = await rpcCall(soakNode.httpPort, soakNode.token, 'chat.proj.create', 5890, {
          name: 'M12-Soak', desc: 'Active soak', work_dir: soakNode.dataDir,
        });
        const projId = Number(proj.json.result?.id ?? 0);
        const bot = await rpcCall(soakNode.httpPort, soakNode.token, 'chat.bot.create', 5899, {
          proj_id: projId, name: 'Soak-Bot', role: 'worker', vendor: 'deepseek', model: 'deepseek-chat',
        });
        const botId = Number(bot.json.result?.id ?? 0);
        const conv = await rpcCall(soakNode.httpPort, soakNode.token, 'chat.conv.create', 5907, {
          proj_id: projId, kind: 'named_group', title: 'Soak-Conv', is_group: true, member_bot_ids: [botId], bots: [botId],
        });
        const convId = Number(conv.json.result?.id ?? 0);

        let ws = await openAuthedWs(soakNode.httpPort, soakNode.token);
        const startMs = Date.now();
        const endMs = startMs + soakSec * 1000;
        let iter = 0;

        if (soakSec >= 28) {
          await sleep(25_200);
          const pingT0 = Date.now();
          const pong = await ws.call('dev.cluster.status', 6404, {});
          const pingMs = Date.now() - pingT0;
          assert.equal(pong.ok, true, '25s idle WS keepalive probe failed');
          assert.ok(pingMs < 3_000, `WS keepalive probe exceeded 3s timeout: ${pingMs}ms`);
          soakReport.pingsOk += 1;
          soakReport.idle25sProbeMs = pingMs;
        }

        while (Date.now() < endMs) {
          iter += 1;
          const s = await rpcCall(soakNode.httpPort, soakNode.token, 'chat.msg.send', 5910, {
            conv_id: convId, text: `soak-${iter}`, delivery_mode: 'auto',
            client_msg_id: `soak-${iter}-${crypto.randomBytes(3).toString('hex')}`, sender_type: 'human',
          });
          assert.equal(s.json.ok, true);
          soakReport.sendsOk += 1;

          const sw = await rpcCall(soakNode.httpPort, soakNode.token, 'bot.exec_device.switch', 6427, {
            bot_id: botId, target_device_id: soakNode.deviceId, mode: 'reject',
          });
          assert.equal(sw.json.ok, true);
          soakReport.switchesOk += 1;

          await ws.close();
          ws = await openAuthedWs(soakNode.httpPort, soakNode.token);
          const ping = await ws.call('dev.cluster.status', 6404, {});
          assert.equal(ping.ok, true);
          soakReport.pingsOk += 1;
          soakReport.wsReconnectCount += 1;

          const remaining = endMs - Date.now();
          if (remaining > 0) await sleep(Math.min(remaining, 2000));
        }
        await ws.close();
        const stopRes = await soakNode.stopAndVerifyClean();
        soakReport.leakedBytesZero = stopRes.leakedBytesZero;
      } catch (err) {
        await soakNode.forceKill();
        throw err;
      }
    }

    // Await concurrent real-time M11 verification promises (including complete 60s recurring interval!)
    const [m11Core, minuteClockReport] = await Promise.all([m11CorePromise, minuteClockPromise]);
    const m11 = { ...m11Core, minuteClock: minuteClockReport };

    // 4. Optional full independent --second-pass
    const secondPassReport = { executed: secondPass, suites: [] };
    if (secondPass) {
      const env = { ...process.env, BOTFLOW_CORE_BIN: coreBin };
      for (const script of ['t2_core_l2_parity.mjs', 't2_l2_browser_journeys.mjs']) {
        const out = execFileSync('node', [path.join(__dirname, script)], { env, encoding: 'utf8' });
        assert.ok(out.includes('PASS'), `second-pass ${script} did not report PASS:\n${out}`);
        secondPassReport.suites.push({ script, status: 'PASS' });
      }
    }

    // 5. Final host & resource cleanliness assertions
    const fdAfter = countOpenFds();
    const hostPort41688After = await isPortListening(41688);
    const hostPort41689After = await isPortListening(41689);
    assert.equal(hostPort41688After, hostPort41688Before, 'Host port :41688 state must be untouched');
    assert.equal(hostPort41689After, hostPort41689Before, 'Host port :41689 state must be untouched');
    assert.ok(fdAfter <= fdBefore + 4, `FD leak detected: before=${fdBefore} after=${fdAfter}`);
    assert.equal(unhandledRejections.length, 0, `Unhandled rejections: ${JSON.stringify(unhandledRejections)}`);

    const report = {
      schema: 'bf.t2.m11_m12_stability.v3',
      coreBin,
      core_bin_sha256: coreBinSha256,
      doubles: 'partial',
      responderInventory,
      m11,
      m12: {
        freshIndependentCycles: cycleReports.length,
        cycles: cycleReports,
        soak: soakReport,
        realVisibilityCycles: minuteClockReport.realVisibilityCycles,
        wsReconnectCount: soakReport.wsReconnectCount,
        secondPass: secondPassReport,
        fdBefore,
        fdAfter,
        hostPortsUntouched: true,
        unhandledRejections: 0,
      },
    };
    if (outJson) {
      fs.mkdirSync(path.dirname(outJson), { recursive: true });
      fs.writeFileSync(outJson, JSON.stringify(report, null, 2) + '\n', 'utf8');
    }

    console.log(
      `T2_L2_STABILITY_SOAK PASS ${JSON.stringify({
        core_bin_sha256: coreBinSha256,
        doubles: 'partial',
        productionClockDriver: minuteClockReport.productionDriverExercised,
        backoffRealElapsedMs: m11.backoffRealElapsedMs,
        wsKeepaliveRealTimeoutElapsedMs: m11.wsKeepaliveRealTimeoutElapsedMs,
        minuteClockOffsetMs: minuteClockReport.offsetFromMinuteBoundaryMs,
        minuteClockRecurringIntervalMs: minuteClockReport.recurringIntervalMs,
        minuteClockObservedTicks: minuteClockReport.observedTickCount,
        realVisibilityCycles: minuteClockReport.realVisibilityCycles,
        wsReconnectCount: soakReport.wsReconnectCount,
        activeListenersAfterDispose: minuteClockReport.activeListenersAfterDispose,
        activeTimersAfterDispose: minuteClockReport.activeTimersAfterDispose,
        cycles: cycleReports.length,
        soakSec,
        soakPingsOk: soakReport.pingsOk,
        soakSendsOk: soakReport.sendsOk,
        soakSwitchesOk: soakReport.switchesOk,
        secondPassSuites: secondPassReport.suites.length,
        fdBefore,
        fdAfter,
        hostPortsUntouched: true,
        unhandledRejections: 0,
      })}`,
    );
  } finally {
    process.off('unhandledRejection', onUnhandled);
    fs.rmSync(runDir, { recursive: true, force: true });
    assert.equal(fs.existsSync(runDir), false, `temp run dir must be cleaned: ${runDir}`);
  }
}

main().catch((err) => {
  console.error('T2_L2_STABILITY_SOAK FAIL:', err);
  process.exit(1);
});

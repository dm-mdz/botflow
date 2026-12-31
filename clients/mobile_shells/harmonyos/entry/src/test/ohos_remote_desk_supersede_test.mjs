import assert from 'node:assert/strict';
import crypto from 'node:crypto';
import fs from 'node:fs';
import { stripTypeScriptTypes } from 'node:module';
import path from 'node:path';
import vm from 'node:vm';
import { fileURLToPath } from 'node:url';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const repoRoot = path.resolve(__dirname, '../../../../../..');
const bridgePath = path.join(
  repoRoot,
  'clients/mobile_shells/harmonyos/entry/src/main/ets/bridges/OhosRemoteDeskBridge.ets',
);
const shimPath = path.join(repoRoot, 'clients/mobile_shells/bridge/bf_mobile_host_shim.js');

// 1. Test real OhosRemoteDeskBridge.ets supersede ordering, masterKey wipe & active session preservation (libafar_mobile_core.a NAPI).
const rawEts = fs.readFileSync(bridgePath, 'utf8');
const openIdx = rawEts.indexOf('h264Napi.afarOpen(');
const supersedeIdx = rawEts.indexOf("await this.closeSession('superseded')");
assert(openIdx > 0 && supersedeIdx > 0, 'Both closeSession(superseded) and afarOpen must exist');
assert(
  supersedeIdx < openIdx,
  `R-3 regression: closeSession('superseded') (${supersedeIdx}) MUST execute BEFORE afarOpen() (${openIdx})`,
);

// Strip ArkTS/TypeScript types with Node 24's native parser for faithful runtime execution.
const stripped = stripTypeScriptTypes(rawEts, { mode: 'transform' })
  .replace(/^\s*import\b[^;]+;?\s*$/gm, '')
  .replace(/\bexport\s+(?=(?:const|let|var|class|function)\b)/g, '');

const callLog = [];
let sessionActive = false;
let activeSid = '';
let lastNativeKeyRef = null;
let lastNativeCbs = null;
const inputLog = [];

const mockH264Napi = {
  afarBindSurface(sid) {
    callLog.push(`bind:${sid}`);
    return true;
  },
  afarUnbindSurface() {
    callLog.push('unbind');
  },
  afarOpen(ticket, cbs) {
    callLog.push(`open:${ticket.sessionId}`);
    assert.equal(ticket.masterKey.byteLength, 32, 'Master key must be 32 bytes');
    lastNativeKeyRef = ticket.masterKey;
    lastNativeCbs = cbs || null;
    sessionActive = true;
    activeSid = ticket.sessionId;
    return { ok: true, code: 0 };
  },
  afarClose(reason) {
    callLog.push(`close:${reason || ''}`);
    sessionActive = false;
    activeSid = '';
  },
  afarSuspend() { return sessionActive; },
  afarResume() { return sessionActive; },
  afarSetInputMode() { return sessionActive; },
  afarSetAudio() { return sessionActive; },
  afarPushMouseAbs(nx, ny) { inputLog.push(['mouse_abs', nx, ny]); return sessionActive; },
  afarPushMouseBtn(btn, down, nx, ny) { inputLog.push(['mouse_btn', btn, down, nx, ny]); return sessionActive; },
  afarPushMouseRelWheel(dx, dy, wx, wy) { inputLog.push(['wheel', dx, dy, wx, wy]); return sessionActive; },
  afarPushKey(hid, down) { inputLog.push(['key', hid, down]); return sessionActive; },
  afarPushTouch(cid, phase, nx, ny) { inputLog.push(['touch', cid, phase, nx, ny]); return sessionActive; },
  afarPushText(text) { inputLog.push(['text', text]); return sessionActive; },
  afarPushClipboard(text) { inputLog.push(['clip', text]); return sessionActive; },
  afarReqIdr() { inputLog.push(['idr']); return sessionActive; },
  afarReleaseAll() { return sessionActive; },
  afarFeedRelay() { return sessionActive; },
  afarGetMetrics() { return null; },
};

const mockSocket = {
  constructUDPSocketInstance() {
    return { async bind() {}, on() {}, async send() {}, async close() {} };
  },
};

const mockUtil = {
  Base64Helper: class {
    decodeSync(b64) {
      return new Uint8Array(Buffer.from(b64, 'base64'));
    }
  },
  TextEncoder: class {
    encodeInto(s) { return new Uint8Array(Buffer.from(s, 'utf8')); }
  },
};

const sandbox = {
  util: mockUtil,
  h264Napi: mockH264Napi,
  setInterval: () => 1,
  clearInterval: () => {},
  Uint8Array,
  DataView,
  Array,
  Number,
  String,
  Boolean,
  Date,
  Math,
  RegExp,
  Object,
  Promise,
  resultExport: null,
};

vm.runInNewContext(`${stripped}\nresultExport = OhosRemoteDeskBridge;`, sandbox);
const OhosRemoteDeskBridge = sandbox.resultExport;

const arbitrator = {
  async acquireAfarAudio() {},
  release() {},
};
const bridge = new OhosRemoteDeskBridge(arbitrator, async () => {});

const mkTicket = (sid, byteVal) => ({
  protocol: 'af_direct_proto_v6',
  sessionId: sid,
  masterKeyB64: Buffer.alloc(32, byteVal).toString('base64'),
  ticketExpiresAtMs: Date.now() + 30000,
  videoPort: 45100,
  inputPort: 45101,
  audioPort: 45102,
  hostAddrs: ['127.0.0.1'],
  inputMode: 'human_exclusive',
  audioDown: true,
  audioUp: false,
});

// Session 1 open + masterKey wipe
const r1 = await bridge.openSession(mkTicket('0123456789abcdef', 0x11), () => {}, () => {});
assert.equal(r1.ok, true, `Session 1 open failed: ${r1.error}`);
assert.equal(sessionActive, true, 'Session MUST remain active after session 1 open');
assert.equal(activeSid, '0123456789abcdef');
assert.equal(Array.from(lastNativeKeyRef).every((b) => b === 0), true, 'masterKey buffer MUST be zeroized after afarOpen');
const rel1 = await bridge.sendReleaseAll();
assert.equal(rel1.ok, true, 'Session 1 sendReleaseAll MUST succeed with active session');

// Session 2 supersedes Session 1
callLog.length = 0;
const r2 = await bridge.openSession(mkTicket('fedcba9876543210', 0x22), () => {}, () => {});
assert.equal(r2.ok, true, `Session 2 supersede failed: ${r2.error}`);
assert.deepEqual(
  callLog,
  ['close:superseded', 'open:fedcba9876543210'],
  `Expected afarClose('superseded') BEFORE afarOpen on supersede, got ${JSON.stringify(callLog)}`,
);
assert.equal(sessionActive, true, 'Session MUST remain active after superseding session 1');
assert.equal(activeSid, 'fedcba9876543210');
const rel2 = await bridge.sendReleaseAll();
assert.equal(rel2.ok, true, 'Session 2 sendReleaseAll MUST succeed after supersede');

// Invalid Session 3 masterKey (16 bytes) MUST fail without closing active Session 2
callLog.length = 0;
const badTicket = mkTicket('1111222233334444', 0x33);
badTicket.masterKeyB64 = Buffer.alloc(16, 0x33).toString('base64');
const r3 = await bridge.openSession(badTicket, () => {}, () => {});
assert.equal(r3.ok, false, 'Invalid 16B masterKey must fail');
assert.deepEqual(callLog, [], 'Invalid ticket must NOT close active session');
assert.equal(sessionActive, true, 'Session 2 MUST stay active after rejected ticket');
assert.equal(activeSid, 'fedcba9876543210');

await bridge.closeSession('test_done');
assert.equal(sessionActive, false, 'Session must be closed on final closeSession');

// 2. Verify bf_mobile_host_shim.js blocks 5665 & 5652 across all 7 spellings, plain/quoted/base64/URL/corrupt base64.
const shimSrc = fs.readFileSync(shimPath, 'utf8');
let nativeHttpCalls = 0;
const shimCtx = {
  __BF_MOBILE_BOOT__: { hostPlatform: 'android', formFactor: 'phone' },
  atob: (s) => Buffer.from(s, 'base64').toString('binary'),
  Buffer,
  console,
  BfTabletNative: {
    postMessage(raw) {
      const msg = JSON.parse(raw);
      if (msg.method === 'rpc.http') nativeHttpCalls += 1;
      shimCtx.__bfHostResolve(msg.id, true, { ok: true, status: 200, bodyText: '{"ok":true}' }, null);
    },
  },
};
shimCtx.window = shimCtx;
shimCtx.globalThis = shimCtx;
vm.runInNewContext(shimSrc, shimCtx);

const blockedPayloads = [
  '{"method":"tool.cu.lease.release","params":{}}',
  '{"code":5665}',
  '{"code":"5665"}',
  '{"rpc":5665}',
  '{"link_id":5665}',
  '{"linkId":5665}',
  '{"rpc_id":5665}',
  '{"rpcId":5665}',
  '{"method":"tool.browser.autofill","params":{}}',
  '{"code":5652}',
  '{"code":"5652"}',
  '{"rpc":5652}',
  '{"link_id":5652}',
  '{"linkId":5652}',
  '{"rpc_id":5652}',
  '{"rpcId":5652}',
];

for (const body of blockedPayloads) {
  const resPlain = await shimCtx.bfHost.nativeHttpRequest({ url: 'http://127.0.0.1:41689/rpc', bodyText: body });
  assert.equal(resPlain.ok, false, `Shim must block plain: ${body}`);
  assert.equal(resPlain.status, 403);

  const b64 = Buffer.from(body, 'utf8').toString('base64');
  const resB64 = await shimCtx.bfHost.nativeHttpRequest({ url: 'http://127.0.0.1:41689/rpc', bodyBase64: b64 });
  assert.equal(resB64.ok, false, `Shim must block base64: ${body}`);
  assert.equal(resB64.status, 403);
}

for (const badUrl of [
  'http://127.0.0.1:41689/rpc/5665',
  'http://127.0.0.1:41689/rpc/5652',
  'http://127.0.0.1:41689/rpc?link_id=5665',
  'http://127.0.0.1:41689/rpc?rpc=5652',
]) {
  const resUrl = await shimCtx.bfHost.nativeHttpRequest({ url: badUrl, bodyText: '{}' });
  assert.equal(resUrl.ok, false, `Shim must block URL: ${badUrl}`);
  assert.equal(resUrl.status, 403);
}

const resCorrupt = await shimCtx.bfHost.nativeHttpRequest({
  url: 'http://127.0.0.1:41689/rpc',
  bodyBase64: '%%%not-base64%%%',
});
assert.equal(resCorrupt.ok, false, 'Shim must fail closed on corrupt bodyBase64');
assert.equal(nativeHttpCalls, 0, 'Blocked requests must never reach native rpc.http');

const resAllowed = await shimCtx.bfHost.nativeHttpRequest({
  url: 'http://127.0.0.1:41689/rpc',
  bodyText: '{"link_id":6436,"method":"dev.remote.session.open"}',
});
assert.equal(resAllowed.ok, true, 'Allowed RPC 6436 must pass shim guard');
assert.equal(nativeHttpCalls, 1);

// 3. Cross-platform Node VM smoke test across iOS (bfHost & bfTabletBridge), Android (BfTabletNative), OHOS (BfArkHost).
const createBridgeHarness = (kind) => {
  const calls = [];
  const docStyles = Object.create(null);
  const ctx = {
    __BF_MOBILE_BOOT__: { hostPlatform: kind === 'ios_host' || kind === 'ios_tablet' ? 'ios' : kind, formFactor: 'phone' },
    atob: (s) => Buffer.from(s, 'base64').toString('binary'),
    Buffer,
    console,
    document: {
      hidden: false,
      documentElement: {
        dataset: {},
        classList: { add() {}, remove() {} },
        style: { setProperty(k, v) { docStyles[k] = v; } },
      },
    },
  };
  const onPost = (raw) => {
    const msg = JSON.parse(raw);
    calls.push(msg);
    if (msg.method === 'pair.login') {
      ctx.__bfHostResolve(msg.id, true, { ok: true, apiBaseUrl: 'http://127.0.0.1:41689', wsUrl: 'ws://127.0.0.1:41689/ws', authToken: 'tok_demo', primaryDeviceName: 'Mac' }, null);
    } else if (msg.method === 'preview.verify_isolation') {
      ctx.__bfHostResolve(msg.id, true, { ok: true, bfHostUndefined: true, nonPersistentStore: true, bridgeAbsent: true }, null);
    } else if (msg.method === 'host.haptic_impact') {
      ctx.__bfHostResolve(msg.id, true, { ok: true, style: msg.params.style }, null);
    } else {
      ctx.__bfHostResolve(msg.id, true, { ok: true, status: 200, bodyText: '{"ok":true}' }, null);
    }
  };
  if (kind === 'ios_host') ctx.webkit = { messageHandlers: { bfHost: { postMessage: onPost } } };
  if (kind === 'ios_tablet') ctx.webkit = { messageHandlers: { bfTabletBridge: { postMessage: onPost } } };
  if (kind === 'android') ctx.BfTabletNative = { postMessage: onPost };
  if (kind === 'harmonyos') ctx.BfArkHost = { postMessage: onPost };
  ctx.window = ctx;
  ctx.globalThis = ctx;
  vm.runInNewContext(shimSrc, ctx);
  return { ctx, calls, docStyles };
};

for (const kind of ['ios_host', 'ios_tablet', 'android', 'harmonyos']) {
  const { ctx, calls, docStyles } = createBridgeHarness(kind);
  const loginRes = await ctx.bfHost.nativeLoginPrimary({ host: '127.0.0.1', port: 41689 });
  assert.equal(loginRes.ok, true, `${kind}: pair.login must succeed`);
  assert.equal(ctx.bfHost.authToken, 'tok_demo', `${kind}: authToken updated on login`);

  const dlRes = await ctx.bfHost.downloadAndShareFile({ url: 'https://example.com/a.pdf', filename: 'a.pdf' });
  assert.equal(dlRes.ok, true, `${kind}: host.download_file must succeed`);

  for (const style of ['light', 'medium', 'heavy', 'soft', 'rigid', 'selection', 'success', 'warning', 'error']) {
    const h = await ctx.bfHost.triggerHaptic(style);
    assert.equal(h.ok, true, `${kind}: haptic ${style}`);
    assert.equal(h.style, style, `${kind}: haptic style echo ${style}`);
  }
  const hFallback = await ctx.bfHost.triggerHaptic('invalid_style');
  assert.equal(hFallback.style, 'medium', `${kind}: unknown haptic normalizes to medium`);

  let gotMetrics = null;
  const unsubVp = ctx.bfHost.onViewportMetrics((m) => { gotMetrics = m; });
  ctx.__bfHostViewportMetrics({
    width: 390, height: 844, formFactor: 'phone', sizeClass: 'compact',
    orientation: 'portrait', posture: 'flat', folded: false,
    safeAreaTop: 47, safeAreaBottom: 34, safeAreaLeft: 0, safeAreaRight: 0, keyboardHeight: 300,
  });
  unsubVp();
  const expectedViewportKeys = [
    'width', 'height', 'formFactor', 'sizeClass', 'orientation', 'posture', 'folded',
    'safeAreaTop', 'safeAreaBottom', 'safeAreaLeft', 'safeAreaRight', 'keyboardHeight',
    'rawKeyboardHeight',
  ];
  assert.equal(
    Object.keys(gotMetrics).length,
    13,
    `${kind}: 12 canonical ViewportMetricsPayload keys + BF-825 additive rawKeyboardHeight`,
  );
  for (const key of expectedViewportKeys) {
    assert.ok(Object.prototype.hasOwnProperty.call(gotMetrics, key), `${kind}: missing ViewportMetricsPayload key ${key}`);
  }
  assert.equal(gotMetrics.rawKeyboardHeight, 300, `${kind}: BF-825 rawKeyboardHeight`);
  assert.equal(docStyles['--bf-kb-height'], '300px', `${kind}: CSS var updated`);

  const blockedPrev = await ctx.bfHost.nativePreviewWebView.open({ url: 'javascript:alert(1)', title: 'x' });
  assert.equal(blockedPrev.ok, false, `${kind}: preview blocks javascript: scheme`);
  assert.equal(blockedPrev.error, 'PREVIEW_SCHEME_DENIED');
  const okPrev = await ctx.bfHost.nativePreviewWebView.open({ url: 'https://example.com/doc', title: 'Doc', presentation: 'sheet' });
  assert.equal(okPrev.ok, true, `${kind}: preview allows https:`);
  const iso = await ctx.bfHost.nativePreviewWebView.verifyIsolation();
  assert.equal(iso.ok && iso.bfHostUndefined && iso.nonPersistentStore && iso.bridgeAbsent, true, `${kind}: verifyIsolation`);

  let rdMetrics = null;
  let rdFatalCount = 0;
  ctx.bfHost.nativeRemoteDesk.onMetrics((m) => { rdMetrics = m; });
  ctx.bfHost.nativeRemoteDesk.onFatalError(() => { rdFatalCount += 1; });
  const rdOpen = await ctx.bfHost.nativeRemoteDesk.openSession(mkTicket('abcd0123456789ef', 0x44), { x: 0, y: 0, width: 390, height: 600 });
  assert.equal(rdOpen.ok, true, `${kind}: nativeRemoteDesk.openSession`);
  assert.equal((await ctx.bfHost.nativeRemoteDesk.setPresentationMode('mini_centered')).ok, true, `${kind}: setPresentationMode mini`);
  assert.equal((await ctx.bfHost.nativeRemoteDesk.setPresentationMode('invalid_mode')).ok, false, `${kind}: reject bad presentationMode`);
  assert.equal((await ctx.bfHost.nativeRemoteDesk.setInputMode('shared_yield')).ok, true);
  assert.equal((await ctx.bfHost.nativeRemoteDesk.setAudio({ audioDown: true, audioUp: false })).ok, true);
  assert.equal((await ctx.bfHost.nativeRemoteDesk.sendReleaseAll()).ok, true);
  assert.equal((await ctx.bfHost.nativeRemoteDesk.closeSession('done')).ok, true);
  ctx.__bfHostRemoteDeskMetrics({ connectedAddr: '127.0.0.1:45100', decodeFps: 30, rttMs: 12, packetLossPct: 0, audioActive: true });
  ctx.__bfHostRemoteDeskFatal({ code: 'E1', message: 'fatal1' });
  ctx.__bfHostRemoteDeskFatalError({ code: 'E2', message: 'fatal2' });
  assert.equal(rdMetrics.decodeFps, 30, `${kind}: remoteDesk metrics delivered`);
  assert.equal(rdFatalCount, 2, `${kind}: both fatal callback aliases delivered`);
  assert.ok(calls.some((c) => c.method === 'pair.login') && calls.some((c) => c.method === 'host.download_file'));
}

// 4. Verify HarmonyOS Index.ets desktop_ui path scoping & multi-line LAN CSP rewrite.
const indexEtsPath = path.join(repoRoot, 'clients/mobile_shells/harmonyos/entry/src/main/ets/pages/Index.ets');
const indexEtsSrc = fs.readFileSync(indexEtsPath, 'utf8');
const helperEnd = indexEtsSrc.indexOf('interface OkPayload');
assert(helperEnd > 0, 'Index.ets CSP/path helpers must precede OkPayload');
const ohosHelpersSrc = stripTypeScriptTypes(indexEtsSrc.slice(0, helperEnd), { mode: 'transform' })
  .replace(/^\s*import\b[^;]+;?\s*$/gm, '')
  .replace(/\bexport\s+(?=(?:const|function)\b)/g, '');
const ohosHelperBox = { exportsOut: null };
vm.runInNewContext(
  `${ohosHelpersSrc}\nexportsOut = { buildOhosMobileCsp, rewriteOhosHtmlForMobileCsp, resolveOhosDesktopUiRelPath };`,
  ohosHelperBox,
);
const { buildOhosMobileCsp, rewriteOhosHtmlForMobileCsp, resolveOhosDesktopUiRelPath } = ohosHelperBox.exportsOut;

assert.equal(resolveOhosDesktopUiRelPath('http://appassets.botflow.local/desktop_ui/'), 'index.html');
assert.equal(resolveOhosDesktopUiRelPath('http://appassets.botflow.local/desktop_ui/index.html'), 'index.html');
assert.equal(resolveOhosDesktopUiRelPath('http://appassets.botflow.local/desktop_ui/assets/app.js?v=1'), 'assets/app.js');
assert.equal(resolveOhosDesktopUiRelPath('http://appassets.botflow.local/desktop_ui/../secret'), null);
assert.equal(resolveOhosDesktopUiRelPath('http://appassets.botflow.local/desktop_ui/foo\\bar'), null);
assert.equal(resolveOhosDesktopUiRelPath('https://appassets.botflow.local/desktop_ui/index.html'), null);
assert.equal(resolveOhosDesktopUiRelPath('https://evil.example/desktop_ui/index.html'), null);

const sampleElectronHtml = `<!doctype html>
<html><head>
<meta name="viewport" content="width=device-width, initial-scale=1.0" />
<meta
  http-equiv="Content-Security-Policy"
  content="default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline'; connect-src 'self' http://127.0.0.1:* ws://127.0.0.1:*;"
/>
</head></html>`;
const ohosRewritten = rewriteOhosHtmlForMobileCsp(sampleElectronHtml, false);
assert.equal(ohosRewritten.includes('ws://127.0.0.1:*'), false, 'OHOS CSP must drop loopback-only ws lock');
assert.equal(ohosRewritten.includes('http: https: ws: wss:'), true, 'OHOS CSP must allow LAN HTTP/WS');
assert.equal(ohosRewritten.includes('http://appassets.botflow.local'), true, 'OHOS CSP must allow HTTP OHOS app origin');
assert.equal(ohosRewritten.includes('viewport-fit=cover'), true, 'OHOS HTML must ensure viewport-fit=cover');
assert.equal(buildOhosMobileCsp(false).includes("script-src 'self' http://appassets.botflow.local;"), true);
assert.equal(buildOhosMobileCsp(false).includes("worker-src 'self' http://appassets.botflow.local http://appassets.androidplatform.net blob:;"), true, 'OHOS CSP must allow worker-src for BF-1060 worker');
assert.equal(buildOhosMobileCsp(true).includes("script-src 'self' http://appassets.botflow.local 'unsafe-inline';"), true);
const webHostEtsSrc = fs.readFileSync(
  path.join(repoRoot, 'clients/mobile_shells/harmonyos/entry/src/main/ets/bridges/OhosPrimaryWebHost.ets'),
  'utf8',
);
assert.equal(indexEtsSrc.includes("const APP_ORIGIN: string = 'http://appassets.botflow.local';"), true);
assert.equal(webHostEtsSrc.includes('scriptRules: [this.appOrigin]'), true);
assert.equal(indexEtsSrc.includes('resp.setResponseHeader(headers)'), true, 'Index.ets must attach CSP response header');

// Verify Android mobile shell enables WebViewAssetLoader setHttpAllowed(true) on http://appassets,
// and verify mobile shell sync scripts point to packages/ui/dist + canonical bf_mobile_host_shim.js.
const androidMobileMain = fs.readFileSync(
  path.join(repoRoot, 'clients/mobile_shells/android/app/src/main/kotlin/io/botflow/mobile/shell/MainActivity.kt'),
  'utf8',
);
const androidSyncSh = fs.readFileSync(
  path.join(repoRoot, 'clients/mobile_shells/android/sync_desktop_ui.sh'),
  'utf8',
);
const ohosSyncSh = fs.readFileSync(
  path.join(repoRoot, 'clients/mobile_shells/harmonyos/sync_desktop_ui.sh'),
  'utf8',
);
assert.equal(androidMobileMain.includes('.setHttpAllowed(true)'), true, 'Android mobile shell must enable setHttpAllowed(true)');
assert.equal(androidMobileMain.includes('MIXED_CONTENT_COMPATIBILITY_MODE'), true);
assert.equal(androidMobileMain.includes('displayCutout()'), true, 'Android mobile shell must union displayCutout()');
assert.equal(androidMobileMain.includes('View.OVER_SCROLL_NEVER'), true, 'Android mobile shell must disable overscroll stretch');
assert.equal(androidMobileMain.includes('isVerticalScrollBarEnabled = false'), true);
assert.equal(androidMobileMain.includes('isAppFaviconRequest('), true, 'Android mobile shell must return 204 for favicon.ico');
assert.equal(androidSyncSh.includes('packages/ui/dist'), true, 'Android sync_desktop_ui.sh must default to packages/ui/dist');
assert.equal(androidSyncSh.includes('clients/mobile_shells/bridge/bf_mobile_host_shim.js'), true);
assert.equal(ohosSyncSh.includes('packages/ui/dist'), true, 'HarmonyOS sync_desktop_ui.sh must default to packages/ui/dist');
assert.equal(ohosSyncSh.includes('clients/mobile_shells/bridge/bf_mobile_host_shim.js'), true);

// 5. Verify OhosNetBridge.ets uses real dev.cluster.enroll linkId 6421 & parses C11 result.session_token (+ fallbacks).
const netBridgePath = path.join(
  repoRoot,
  'clients/mobile_shells/harmonyos/entry/src/main/ets/bridges/OhosNetBridge.ets',
);
const netBridgeSrc = fs.readFileSync(netBridgePath, 'utf8');
assert.equal(
  /const\s+DEV_CLUSTER_ENROLL_LINK_ID\s*:\s*number\s*=\s*6421\s*;/.test(netBridgeSrc),
  true,
  'OhosNetBridge.ets MUST set DEV_CLUSTER_ENROLL_LINK_ID = 6421 (dev.cluster.enroll)',
);
assert.equal(
  /DEV_CLUSTER_ENROLL_LINK_ID\s*:\s*number\s*=\s*6405/.test(netBridgeSrc),
  false,
  'OhosNetBridge.ets MUST NOT use stale 6405 policy_set linkId',
);
assert.equal(netBridgeSrc.includes("'session_token'"), true, 'OhosNetBridge.ets MUST parse session_token');

const netStripped = stripTypeScriptTypes(netBridgeSrc, { mode: 'transform' })
  .replace(/^\s*import\b[^;]+;?\s*$/gm, '')
  .replace(/\bexport\s+(?=(?:const|let|var|class|function)\b)/g, '');
const capturedHttpReqs = [];
const errFmtPath = path.join(
  repoRoot,
  'clients/mobile_shells/harmonyos/entry/src/main/ets/bridges/OhosErrorFormat.ets',
);
const errFmtStripped = stripTypeScriptTypes(fs.readFileSync(errFmtPath, 'utf8'), { mode: 'transform' })
  .replace(/^\s*import\b[^;]+;?\s*$/gm, '')
  .replace(/\bexport\s+(?=(?:const|let|var|class|function)\b)/g, '');
const errFmtBox = { fn: null };
vm.runInNewContext(`${errFmtStripped}\nfn = formatOhosError;`, errFmtBox);
const formatOhosError = errFmtBox.fn;

let failNextHttp = false;
const mockOhosHttp = {
  RequestMethod: { GET: 'GET', POST: 'POST', PUT: 'PUT', DELETE: 'DELETE' },
  HttpDataType: { STRING: 0 },
  createHttp() {
    return {
      async request(url, opts) {
        if (failNextHttp) {
          failNextHttp = false;
          throw { code: 2300007, message: "Couldn't connect" };
        }
        const bodyText = opts.extraData ? Buffer.from(opts.extraData).toString('utf8') : '';
        capturedHttpReqs.push({ url, opts, bodyText });
        return {
          responseCode: 200,
          result: JSON.stringify({
            id: 1,
            ok: true,
            result: {
              ok: true,
              account_name: 'mdz',
              session_token: 'tok_live_123',
              device_id: 'dev_ohos_1',
              ed25519_pub: 'abcd',
            },
          }),
        };
      },
      destroy() {},
    };
  },
};
const mockNetUtil = {
  Base64Helper: class {
    decodeSync(b64) {
      return new Uint8Array(Buffer.from(b64, 'base64'));
    }
    encodeToStringSync(bytes) {
      return Buffer.from(bytes).toString('base64');
    }
  },
  TextEncoder: class {
    encodeInto(s) {
      return new Uint8Array(Buffer.from(s, 'utf8'));
    }
  },
  TextDecoder: {
    create() {
      return { decodeToString: (b) => Buffer.from(b).toString('utf8') };
    },
  },
};
const netSandbox = {
  connection: {
    async getAllNets() {
      return [{ netId: 100 }];
    },
    async getDefaultNet() {
      return { netId: 100 };
    },
    async getConnectionProperties() {
      return { linkAddresses: [{ address: { address: '192.168.50.46' } }] };
    },
  },
  http: mockOhosHttp,
  socket: mockSocket,
  util: mockNetUtil,
  formatOhosError,
  setTimeout,
  Uint8Array,
  Array,
  Map,
  Set,
  Number,
  String,
  Boolean,
  Date,
  Math,
  RegExp,
  Object,
  JSON,
  Promise,
  netExport: null,
  lanExports: null,
};
vm.runInNewContext(
  `${netStripped}\nnetExport = OhosNetBridge; lanExports = { isPrivateLanIpv4, buildSubnetScanTargets, parseDmPingPeer, mergeAndSortLanPeers };`,
  netSandbox,
);
const OhosNetBridge = netSandbox.netExport;
const kvStore = new Map();
let failWriteString = false;
const mockSecureStorage = {
  async readString(k) {
    return kvStore.has(k) ? kvStore.get(k) : null;
  },
  async writeString(k, v) {
    if (failWriteString) return false;
    kvStore.set(k, v);
    return true;
  },
};
const netBridge = new OhosNetBridge(mockSecureStorage);
const loginOut = await netBridge.loginPrimary({
  host: '192.168.50.10',
  port: 41689,
  accountName: 'mdz',
  passphrase: 'secret-passphrase',
});
assert.equal(loginOut.ok, true, `OhosNetBridge.loginPrimary failed: ${loginOut.error}`);
assert.equal(loginOut.authToken, 'tok_live_123');
assert.equal(loginOut.accountName, 'mdz');
assert.equal(kvStore.get('bf_auth_token'), 'tok_live_123');
assert.equal(capturedHttpReqs.length, 1);
assert.equal(capturedHttpReqs[0].url, 'http://192.168.50.10:41689/rpc/sensitive');
assert.equal(capturedHttpReqs[0].opts.header['X-BF-Frame-Flags'], '4');
const sentEnrollBody = JSON.parse(capturedHttpReqs[0].bodyText);
assert.equal(sentEnrollBody.linkId, 6421);
assert.equal(sentEnrollBody.method, 'dev.cluster.enroll');
assert.equal(sentEnrollBody.params.action, 'login');
assert.equal(sentEnrollBody.params.account_name, 'mdz');
assert.equal(sentEnrollBody.params.passphrase, 'secret-passphrase');
assert.equal(
  netBridge.extractEnrollSessionToken({ ok: true, result: { auth_token: 'tok_legacy_456' } }),
  'tok_legacy_456',
);
assert.equal(
  netBridge.extractEnrollSessionToken({ ok: true, session_token: 'tok_top_789' }),
  'tok_top_789',
);

// 6. R6: OhosNetBridge must fail login if secureStorage.writeString returns false, and format BusinessError cleanly.
failWriteString = true;
const failedSave = await netBridge.loginPrimary({
  host: '192.168.50.10',
  port: 41689,
  accountName: 'mdz',
  passphrase: 'secret-passphrase',
});
failWriteString = false;
assert.equal(failedSave.ok, false, 'loginPrimary must fail if secureStorage.writeString returns false');
assert.equal(String(failedSave.error).includes('安全存储写入失败'), true);

assert.equal(formatOhosError({ code: 2300007, message: "Couldn't connect" }), "Couldn't connect (code 2300007)");
assert.equal(formatOhosError({ code: 2300028 }), 'Error code 2300028');
assert.notEqual(formatOhosError({}), '[object Object]');
failNextHttp = true;
const bizErrResp = await netBridge.proxyHttpRequest({ url: 'http://192.168.50.10:41689/rpc', method: 'POST', bodyText: '{}' });
assert.equal(bizErrResp.ok, false);
assert.equal(bizErrResp.error, "Couldn't connect (code 2300007)");

// 7. R6: OhosSecureStorageBridge 0x02 SW AES-256-GCM fallback roundtrip across cold restart when HUKS HAL throws.
const secPath = path.join(
  repoRoot,
  'clients/mobile_shells/harmonyos/entry/src/main/ets/bridges/OhosSecureStorageBridge.ets',
);
const secStripped = stripTypeScriptTypes(fs.readFileSync(secPath, 'utf8'), { mode: 'transform' })
  .replace(/^\s*import\b[^;]+;?\s*$/gm, '')
  .replace(/\bexport\s+(?=(?:const|let|var|class|function)\b)/g, '');
const virtualFiles = new Map();
let nextFd = 10;
const openFds = new Map();
const mockFileIo = {
  OpenMode: { READ_ONLY: 0, READ_WRITE: 2, CREATE: 64, TRUNC: 512 },
  accessSync: (p) => virtualFiles.has(p),
  openSync: (p, mode) => {
    const fd = nextFd++;
    if ((mode & 512) !== 0 || !virtualFiles.has(p)) virtualFiles.set(p, Buffer.alloc(0));
    openFds.set(fd, p);
    return { fd };
  },
  readSync: (fd, ab) => {
    const data = virtualFiles.get(openFds.get(fd)) ?? Buffer.alloc(0);
    const dst = Buffer.from(ab);
    const n = Math.min(data.length, dst.length);
    data.copy(dst, 0, 0, n);
    return n;
  },
  writeSync: (fd, ab) => {
    const p = openFds.get(fd);
    virtualFiles.set(p, Buffer.from(ab));
    return ab.byteLength;
  },
  fsyncSync: () => {},
  closeSync: (fd) => openFds.delete(fd),
};
const prefsMap = new Map();
let flushCount = 0;
const mockPreferences = {
  async getPreferences() {
    return {
      async put(k, v) { prefsMap.set(k, v); },
      async flush() { flushCount += 1; },
      async has(k) { return prefsMap.has(k); },
      async get(k, d) { return prefsMap.has(k) ? prefsMap.get(k) : d; },
    };
  },
};
const mockCryptoFramework = {
  CryptoMode: { ENCRYPT_MODE: 0, DECRYPT_MODE: 1 },
  createRandom: () => ({
    async generateRandom(n) { return { data: new Uint8Array(crypto.randomBytes(n)) }; },
  }),
  createSymKeyGenerator: () => ({
    async convertKey(blob) { return { _raw: Buffer.from(blob.data) }; },
  }),
  createCipher: () => {
    let impl = null;
    let mode = 0;
    return {
      async init(m, symKey, spec) {
        mode = m;
        if (m === 0) {
          impl = crypto.createCipheriv('aes-256-gcm', symKey._raw, Buffer.from(spec.iv.data));
        } else {
          impl = crypto.createDecipheriv('aes-256-gcm', symKey._raw, Buffer.from(spec.iv.data));
          impl.setAuthTag(Buffer.from(spec.authTag.data));
        }
        impl.setAAD(Buffer.from(spec.aad.data));
      },
      async update(blob) {
        return { data: new Uint8Array(impl.update(Buffer.from(blob.data))) };
      },
      async doFinal() {
        const fin = impl.final();
        return { data: new Uint8Array(mode === 0 ? Buffer.concat([fin, impl.getAuthTag()]) : fin) };
      },
    };
  },
};
const mockBrokenHuks = {
  HuksTag: {
    HUKS_TAG_ALGORITHM: 1, HUKS_TAG_KEY_SIZE: 2, HUKS_TAG_PURPOSE: 3, HUKS_TAG_BLOCK_MODE: 4,
    HUKS_TAG_PADDING: 5, HUKS_TAG_KEY_GENERATE_TYPE: 6, HUKS_TAG_NONCE: 7,
    HUKS_TAG_ASSOCIATED_DATA: 8, HUKS_TAG_AE_TAG: 9, HUKS_TAG_AUTH_STORAGE_LEVEL: 10,
  },
  HuksKeyAlg: { HUKS_ALG_AES: 1 },
  HuksKeySize: { HUKS_AES_KEY_SIZE_256: 256 },
  HuksKeyPurpose: { HUKS_KEY_PURPOSE_ENCRYPT: 1, HUKS_KEY_PURPOSE_DECRYPT: 2 },
  HuksCipherMode: { HUKS_MODE_GCM: 32 },
  HuksKeyPadding: { HUKS_PADDING_NONE: 0 },
  HuksKeyGenerateType: { HUKS_KEY_GENERATE_TYPE_DEFAULT: 0 },
  HuksAuthStorageLevel: { HUKS_AUTH_STORAGE_LEVEL_CE: 1 },
  async isKeyItemExist() { throw new Error('dlopen libhuks_ext.z.so errno=2'); },
  async generateKeyItem() { throw new Error('dlopen libhuks_ext.z.so errno=2'); },
  async initSession() { throw new Error('dlopen libhuks_ext.z.so errno=2'); },
  async finishSession() { throw new Error('dlopen libhuks_ext.z.so errno=2'); },
  async abortSession() {},
};
const secSandbox = {
  huks: mockBrokenHuks,
  cryptoFramework: mockCryptoFramework,
  preferences: mockPreferences,
  fileIo: mockFileIo,
  util: mockNetUtil,
  Uint8Array, ArrayBuffer, Array, Set, Number, String, Boolean, Error, Object, JSON, Promise,
  secExport: null,
};
vm.runInNewContext(`${secStripped}\nsecExport = OhosSecureStorageBridge;`, secSandbox);
const OhosSecureStorageBridge = secSandbox.secExport;
const secCtx = { filesDir: '/data/storage/el2/base/haps/entry/files' };
const sec1 = new OhosSecureStorageBridge(secCtx);
assert.equal(await sec1.writeString('bf_auth_token', 'tok_r6_secret_999'), true, 'SW-GCM fallback writeString must succeed');
assert.equal(await sec1.writeString('bf_paired_primary_v1', '{"apiBaseUrl":"http://10.0.2.2:41689"}'), true);
assert.equal(await sec1.writeString('unlisted_key', 'nope'), false, 'Unwhitelisted key must be rejected');
assert.ok(flushCount >= 2, 'preferences.flush must be called');
const rawStored = prefsMap.get('bf_auth_token');
assert.equal(rawStored.includes('tok_r6_secret_999'), false, 'Stored value must NOT contain plaintext');
const rawEnv = Buffer.from(rawStored, 'base64');
assert.equal(rawEnv[0], 0x02, 'SW-GCM envelope version byte must be 0x02');
assert.equal(virtualFiles.get(`${secCtx.filesDir}/.bf_sec_k1`).length, 32, '32B master key must be persisted in filesDir/.bf_sec_k1');
// Cold-restart instance reads persisted 0x02 ciphertext back cleanly
const sec2 = new OhosSecureStorageBridge(secCtx);
assert.equal(await sec2.readString('bf_auth_token'), 'tok_r6_secret_999');
assert.equal(await sec2.readString('bf_paired_primary_v1'), '{"apiBaseUrl":"http://10.0.2.2:41689"}');
// Tamper check fails closed
rawEnv[rawEnv.length - 1] ^= 0xff;
prefsMap.set('bf_auth_token', rawEnv.toString('base64'));
assert.equal(await sec2.readString('bf_auth_token'), null, 'Tampered SW-GCM tag must fail closed');

// 8. R6+R7: Index.ets Z2 sheet overlay, boot hydration, preview mount gate & <= 800L budget check.
const indexLineCount = indexEtsSrc.split('\n').length;
assert.ok(indexLineCount <= 800, `Index.ets must stay <= 800L (got ${indexLineCount})`);
assert.equal(indexEtsSrc.includes('.bindSheet('), false, 'Index.ets must replace .bindSheet with deterministic Stack sheet');
assert.equal(indexEtsSrc.includes('this.previewController = new webview.WebviewController();'), true);
assert.equal(indexEtsSrc.includes('.mediaPlayGestureAccess(false)'), true);
assert.equal(indexEtsSrc.includes("this.previewOpen && this.previewPresentation === 'sheet'"), true);
assert.equal(indexEtsSrc.includes('if (this.bootHydrated)'), true, 'Z0 Web must mount only after bootHydrated=true');
assert.equal(indexEtsSrc.includes('await this.previewMountGate.waitForMount('), true, 'preview.open must await onControllerAttached');

// 9. R7 (BF-778 #1 & #2): Boot credential hydration, preview mount gate, and HUKS decrypt round-trip fallback.
const bootPath = path.join(
  repoRoot,
  'clients/mobile_shells/harmonyos/entry/src/main/ets/bridges/OhosBootPayload.ets',
);
const bootStripped = stripTypeScriptTypes(fs.readFileSync(bootPath, 'utf8'), { mode: 'transform' })
  .replace(/^\s*import\b[^;]+;?\s*$/gm, '')
  .replace(/\bexport\s+(?=(?:const|let|var|class|function)\b)/g, '');
const bootBox = { setTimeout, clearTimeout, Promise, JSON, String, Object, Array, Math, Number, out: null };
vm.runInNewContext(
  `${bootStripped}\nout = { buildOhosBootPayloadJson, buildOhosDocumentStartScript, OhosPreviewMountGate, pxToOhosVpCeil, unionOhosAvoidEdgesVp, buildOhosViewportMetricsPayload, buildOhosPushViewportMetricsJs };`,
  bootBox,
);
const {
  buildOhosBootPayloadJson, buildOhosDocumentStartScript, OhosPreviewMountGate,
  pxToOhosVpCeil, unionOhosAvoidEdgesVp, buildOhosViewportMetricsPayload, buildOhosPushViewportMetricsJs,
} = bootBox.out;

const hydratedJson = buildOhosBootPayloadJson(
  JSON.stringify({ apiBaseUrl: 'http://10.0.2.2:41689', wsUrl: 'ws://10.0.2.2:41689/ws', primaryDeviceName: 'MacPrimary' }),
  'tok_ohos_hydrated_778',
  'phone',
);
const hydratedObj = JSON.parse(hydratedJson);
assert.equal(hydratedObj.hostPlatform, 'harmonyos');
assert.equal(hydratedObj.apiBaseUrl, 'http://10.0.2.2:41689');
assert.equal(hydratedObj.wsUrl, 'ws://10.0.2.2:41689/ws');
assert.equal(hydratedObj.primaryDeviceName, 'MacPrimary');
assert.equal(hydratedObj.authToken, 'tok_ohos_hydrated_778');
const docStart = buildOhosDocumentStartScript(hydratedJson, '/*SHIM*/');
assert.ok(docStart.indexOf('window.__BF_MOBILE_BOOT__=') < docStart.indexOf('/*SHIM*/'));

// Preview mount gate waits for onControllerAttached and fails closed on timeout or teardown.
const gate = new OhosPreviewMountGate();
let isMountedFlag = false;
const waitP = gate.waitForMount(() => isMountedFlag, 500);
setTimeout(() => { isMountedFlag = true; gate.flush(true); }, 20);
assert.equal(await waitP, true, 'waitForMount must resolve true when onControllerAttached fires');
isMountedFlag = false;
assert.equal(await gate.waitForMount(() => isMountedFlag, 30), false, 'waitForMount must fail closed on timeout');
const cancelP = gate.waitForMount(() => false, 500);
gate.flush(false);
assert.equal(await cancelP, false, 'waitForMount must resolve false on closePreviewInternal teardown');

// HUKS encrypt succeeds but HUKS decrypt fails -> must automatically fall back to 0x02 SW-GCM so cold restart works.
const asymHuks = {
  ...mockBrokenHuks,
  async isKeyItemExist() { return true; },
  async generateKeyItem() {},
  async initSession(_alias, opts) {
    const isDecrypt = opts.properties.some((p) => p.tag === 3 && p.value === 2);
    if (isDecrypt) throw new Error('HUKS decrypt failed after restart');
    return { handle: 7 };
  },
  async finishSession() { return { outData: new Uint8Array(32).fill(0x5a) }; },
};
const secBox2 = { ...secSandbox, huks: asymHuks, secExport: null };
vm.runInNewContext(`${secStripped}\nsecExport = OhosSecureStorageBridge;`, secBox2);
const secAsym = new secBox2.secExport(secCtx);
assert.equal(await secAsym.writeString('bf_auth_token', 'tok_roundtrip_fallback'), true);
const fallbackEnv = Buffer.from(prefsMap.get('bf_auth_token'), 'base64');
assert.equal(fallbackEnv[0], 0x02, 'HUKS decrypt round-trip failure must fall back to 0x02 SW-GCM');
assert.equal(await new secBox2.secExport(secCtx).readString('bf_auth_token'), 'tok_roundtrip_fallback');

// 10. R8: OHOS cold-start safe-area/cutout union (Math.max + Math.ceil), documentStart seeding, and onPageEnd/onPageShow replay.
assert.equal(pxToOhosVpCeil(127, 3.25), 40, 'pxToOhosVpCeil must round up to vp');
const mergedInsets = unionOhosAvoidEdgesVp(
  [{ top: 120, bottom: 0, left: 0, right: 0 }, { top: 131, bottom: 0, left: 16, right: 0 }, { top: 0, bottom: 91, left: 0, right: 0 }],
  3.25,
);
assert.deepEqual({ ...mergedInsets }, { top: 41, bottom: 28, left: 5, right: 0 });
const initVp = buildOhosViewportMetricsPayload(388, 862, mergedInsets, 0, null);
const seededDocStart = buildOhosDocumentStartScript(hydratedJson, shimSrc, initVp);
assert.ok(seededDocStart.includes('window.__bfInitialViewportMetrics=') && seededDocStart.includes("s.setProperty('--bf-safe-top','41px')") && seededDocStart.includes("s.setProperty('--bf-safe-bottom','28px')"));
const seededStyles = Object.create(null);
const seededCtx = {
  atob: (s) => Buffer.from(s, 'base64').toString('binary'), Buffer, console, BfArkHost: { postMessage() {} },
  document: { hidden: false, documentElement: { dataset: {}, classList: { add() {}, remove() {} }, style: { setProperty(k, v) { seededStyles[k] = v; } } } },
};
seededCtx.window = seededCtx; seededCtx.globalThis = seededCtx;
vm.runInNewContext(seededDocStart, seededCtx);
assert.equal(seededCtx.__bfInitialViewportMetrics.safeAreaTop, 41);
assert.equal(seededCtx.__bfInitialViewportMetrics.safeAreaBottom, 28);
assert.equal(seededStyles['--bf-safe-top'], '41px');
assert.equal(seededStyles['--bf-safe-bottom'], '28px');
assert.ok(buildOhosPushViewportMetricsJs(initVp).includes('window.__bfHostViewportMetrics(') && indexEtsSrc.includes('TYPE_SYSTEM') && indexEtsSrc.includes('TYPE_CUTOUT') && indexEtsSrc.includes('TYPE_NAVIGATION_INDICATOR'));
assert.ok(indexEtsSrc.indexOf('refreshCachedViewportMetrics()') < indexEtsSrc.indexOf('this.bootHydrated = true;'));
assert.ok(/\.onControllerAttached\(\(\)\s*=>\s*\{[\s\S]*?this\.onAttached\(\)/.test(webHostEtsSrc) && /\.onPageEnd\(\(\)\s*=>\s*\{[\s\S]*?this\.onPageEndCb\(\)/.test(webHostEtsSrc) && /onAttached:\s*\(\)\s*=>\s*\{[\s\S]*?this\.pushViewportMetrics\(\)/.test(indexEtsSrc) && /onPageEndCb:\s*\(\)\s*=>\s*\{[\s\S]*?this\.pushViewportMetrics\(\)/.test(indexEtsSrc) && /onPageShow\(\):\s*void\s*\{[\s\S]*?this\.pushViewportMetrics\(\)/.test(indexEtsSrc));
const abilitySrc = fs.readFileSync(path.join(repoRoot, 'clients/mobile_shells/harmonyos/entry/src/main/ets/entryability/BotFlowAbility.ets'), 'utf8');
assert.ok(abilitySrc.includes('setKeyboardAvoidMode(KeyboardAvoidMode.NONE)') && webHostEtsSrc.includes('.keyboardAvoidMode(WebKeyboardAvoidMode.OVERLAYS_CONTENT)'));

// 11. Train 3 (B1/B3/B4/BF-793): Canonical remote_desk.close across ALL 4 harnesses, ZERO fabricated {ok:true},
//     bfNativeKbOwner='1' even at 0px, 6 canonical ops, and TMR-T3-04 expiry/cancel/double-close/reopen.
for (const kind of ['ios_host', 'ios_tablet', 'android', 'harmonyos']) {
  const { ctx, calls } = createBridgeHarness(kind);
  // bfNativeKbOwner MUST be '1' immediately even at inset=0
  assert.equal(ctx.document.documentElement.dataset.bfNativeKbOwner, '1', `${kind}: bfNativeKbOwner must be 1 at boot`);
  ctx.__bfTabletSetKeyboardInset(0);
  assert.equal(ctx.document.documentElement.dataset.bfNativeKbOwner, '1', `${kind}: bfNativeKbOwner must stay 1 at inset=0`);

  // Canonical remote_desk.close MUST be emitted on ALL transports (never legacy remote_desk.close_session)
  await ctx.bfHost.nativeRemoteDesk.closeSession('t3_canonical_check');
  assert.ok(
    calls.some((c) => c.method === 'remote_desk.close'),
    `${kind}: closeSession must send canonical remote_desk.close`,
  );
  assert.equal(
    calls.some((c) => c.method === 'remote_desk.close_session'),
    false,
    `${kind}: shim must NEVER emit legacy remote_desk.close_session`,
  );

  // All 6 canonical v3:201 bridge ops route cleanly through postToNative (flat + mobileSixBridges 8/8)
  assert.equal((await ctx.bfHost.qrScan({})).ok, true);
  assert.equal((await ctx.bfHost.mediaPickAndUpload({})).ok, true);
  assert.equal((await ctx.bfHost.systemShare({ text: 'Bot card' })).ok, true);
  assert.equal((await ctx.bfHost.notifLocal({ title: 'Approval' })).ok, true);
  assert.equal((await ctx.bfHost.systemNetworkType()).ok, true);
  assert.equal((await ctx.bfHost.lifecycleState()).ok, true);
  // F1: Verify BOTH window.bfHost.mobileSixBridges AND window.botflow.mobileSixBridges expose 8/8 methods
  assert.ok(ctx.bfHost.mobileSixBridges && ctx.botflow && ctx.botflow.mobileSixBridges, `${kind}: mobileSixBridges must exist on bfHost and botflow`);
  const m6 = ctx.botflow.mobileSixBridges;
  for (const fn of ['scanQr', 'pickAndUploadMedia', 'shareSystem', 'notifyLocal', 'getNetworkType', 'onNetworkTypeChange', 'onLifecycleState', 'onNotificationTap']) {
    assert.equal(typeof m6[fn], 'function', `${kind}: mobileSixBridges.${fn} must be a function`);
  }
  assert.equal((await m6.scanQr({})).ok, true);
  assert.equal((await m6.pickAndUploadMedia({ uploadUrl: 'http://127.0.0.1:41689/file/upload' })).ok, true);
  assert.equal((await m6.shareSystem({ kind: 'bot', title: 'Bot' })).ok, true);
  assert.equal((await m6.notifyLocal({ id: 'n1', title: 'Approve', body: 'Now' })).ok, true);
  assert.equal((await m6.getNetworkType()).ok, true);
  let m6Net = ''; let m6Life = ''; let m6Tap = null;
  const u1 = m6.onNetworkTypeChange((t) => { m6Net = t; });
  const u2 = m6.onLifecycleState((s) => { m6Life = s; });
  const u3 = m6.onNotificationTap((p) => { m6Tap = p; });
  ctx.__bfHostNetworkType('wifi');
  ctx.__bfHostLifecycleState('inactive');
  ctx.__bfHostNotificationTap({ approvalId: 'ap1', route: '/approvals' });
  u1(); u2(); u3();
  assert.equal(m6Net, 'wifi', `${kind}: mobileSixBridges.onNetworkTypeChange`);
  assert.equal(m6Life, 'inactive', `${kind}: mobileSixBridges.onLifecycleState`);
  assert.equal(m6Tap && m6Tap.approvalId, 'ap1', `${kind}: mobileSixBridges.onNotificationTap`);
  for (const op of ['qr.scan', 'media.pickAndUpload', 'system.share', 'notif.local', 'system.networkType', 'lifecycle.state']) {
    assert.ok(calls.some((c) => c.method === op), `${kind}: missing canonical op ${op}`);
  }
}

// B3: Non-object / {ok:false} native returns MUST NEVER fabricate {ok:true}
{
  const badCtx = {
    __BF_MOBILE_BOOT__: { hostPlatform: 'ios', formFactor: 'phone' },
    atob: (s) => Buffer.from(s, 'base64').toString('binary'),
    Buffer,
    console,
    document: { documentElement: { dataset: {}, classList: { add() {}, remove() {} }, style: { setProperty() {} } } },
    webkit: {
      messageHandlers: {
        bfTabletBridge: {
          postMessage(raw) {
            const msg = JSON.parse(raw);
            if (msg.method === 'host.haptic_impact') badCtx.__bfHostResolve(msg.id, true, 'non_object', null);
            else if (msg.method === 'remote_desk.close') badCtx.__bfHostResolve(msg.id, true, { ok: false, error: 'close_failed' }, null);
            else badCtx.__bfHostResolve(msg.id, true, null, null);
          },
        },
      },
    },
  };
  badCtx.window = badCtx; badCtx.globalThis = badCtx;
  vm.runInNewContext(shimSrc, badCtx);
  const hBad = await badCtx.bfHost.triggerHaptic('medium');
  assert.equal(hBad.ok, false, 'triggerHaptic must NEVER fabricate ok:true on non-object return');
  assert.equal(hBad.error, 'unsupported_on_host');
  const cBad = await badCtx.bfHost.nativeRemoteDesk.closeSession('fail_test');
  assert.equal(cBad.ok, false, 'closeSession must NEVER fabricate ok:true when native returns ok:false');
  assert.equal(cBad.error, 'close_failed');
  assert.equal((await badCtx.bfHost.openExternalPath('https://example.com')).ok, false);
  assert.equal((await badCtx.bfHost.nativePreviewWebView.close()).ok, false);
  assert.equal((await badCtx.bfHost.nativeSecureStorageSet('bf_auth_token', 'x')).ok, false);
  assert.equal((await badCtx.bfHost.nativeMicStart(() => {})).ok, false);
  assert.equal((await badCtx.bfHost.nativeMicStop()).ok, false);
  assert.equal((await badCtx.bfHost.nativeH264.attach('dev1', { x: 0, y: 0, width: 10, height: 10 })).ok, false);
}

// B4 (TMR-T3-04): OhosRemoteDeskBridge real timer expiry, normal close cancel, double-close & immediate reopen
{
  const timers = new Map();
  let nextTimerId = 1;
  let fakeNow = Date.now();
  let audioHeld = false;
  const FakeDate = class extends Date {
    static now() { return fakeNow; }
  };
  const tBox = {
    util: mockUtil,
    h264Napi: mockH264Napi,
    setInterval: (fn) => { const id = nextTimerId++; timers.set(id, fn); return id; },
    clearInterval: (id) => { timers.delete(id); },
    Uint8Array, DataView, Array, Number, String, Boolean, Date: FakeDate, Math, RegExp, Object, Promise,
    resultExport: null,
  };
  vm.runInNewContext(`${stripped}\nresultExport = OhosRemoteDeskBridge;`, tBox);
  const OhosRDB = tBox.resultExport;
  const arb = {
    async acquireAfarAudio() { audioHeld = true; },
    release() { audioHeld = false; },
  };
  const b = new OhosRDB(arb, async () => {});

  // 1) Short-TTL real handshake deadline expiry -> emits TICKET_TTL_EXPIRED, cancels timer, closes native & releases audio
  let fatals = [];
  let metrics = [];
  const t1 = { ...mkTicket('aaaa1111bbbb2222', 0x55), ticketExpiresAtMs: fakeNow + 2000 };
  assert.equal((await b.openSession(t1, (m) => metrics.push(m), (f) => fatals.push(f))).ok, true);
  assert.equal(timers.size, 1);
  assert.equal(audioHeld, true);
  fakeNow += 2500;
  for (const fn of [...timers.values()]) fn();
  await new Promise((r) => setTimeout(r, 0));
  assert.equal(fatals.length, 1);
  assert.equal(fatals[0].code, 'TICKET_TTL_EXPIRED');
  assert.equal(timers.size, 0, 'Expired handshake must clear watchdogTimer');
  assert.equal(sessionActive, false, 'Expired handshake must close native session');
  assert.equal(audioHeld, false, 'Expired handshake must release audio focus');

  // 2) Immediate reopen + normal close -> cancels timer, 0 stale callbacks, idempotent double-close
  fatals = [];
  metrics = [];
  const t2 = { ...mkTicket('cccc3333dddd4444', 0x66), ticketExpiresAtMs: fakeNow + 5000 };
  assert.equal((await b.openSession(t2, (m) => metrics.push(m), (f) => fatals.push(f))).ok, true);
  assert.equal(timers.size, 1);
  const savedTimerFn = [...timers.values()][0];
  assert.equal(await b.closeSession('normal_close'), true);
  assert.equal(await b.closeSession('double_close'), false, 'Second close must be idempotent');
  assert.equal(timers.size, 0, 'closeSession must clear watchdogTimer');
  assert.equal(audioHeld, false, 'closeSession must release audio focus');
  fakeNow += 6000;
  savedTimerFn(); // simulate late tick after close
  assert.equal(fatals.length, 0, 'Closed session must emit 0 stale fatal callbacks');
  assert.equal(metrics.length, 0, 'Closed session must emit 0 stale metrics callbacks');

  // 3) Immediate reopen after double-close works cleanly and old tick cannot kill new gen
  const t3 = { ...mkTicket('eeee5555ffff6666', 0x77), ticketExpiresAtMs: fakeNow + 10000 };
  assert.equal((await b.openSession(t3, (m) => metrics.push(m), (f) => fatals.push(f))).ok, true);
  savedTimerFn(); // stale timer from gen 2 must NOT kill gen 3
  assert.equal(b.isActive(), true, 'Stale timer from prior gen must NEVER kill reopened session');
  await b.closeSession('final_cleanup');
  assert.equal(audioHeld, false);
}

// 12. R3 Q2 & Q4 (Wall-clock TMR-T3-04/05, Shim non-silent errors & cold-buffered tap, OHOS wantAgent 2-approval & fallback)
{
  // 12a. Shim non-silent setWindowTheme / updateBounds + cold-buffered 2-approval onNotificationTap
  const rejCtx = {
    __BF_MOBILE_BOOT__: { hostPlatform: 'android', formFactor: 'phone' },
    atob: (s) => Buffer.from(s, 'base64').toString('binary'),
    Buffer,
    console: { warn() {} },
    document: { documentElement: { dataset: {}, classList: { add() {}, remove() {} }, style: { setProperty() {} } } },
    BfTabletNative: {
      postMessage(raw) {
        const msg = JSON.parse(raw);
        rejCtx.__bfHostResolve(msg.id, false, null, `${msg.method}_rejected`);
      },
    },
  };
  rejCtx.window = rejCtx; rejCtx.globalThis = rejCtx;
  vm.runInNewContext(shimSrc, rejCtx);
  const themeRes = await rejCtx.bfHost.setWindowTheme('dark');
  assert.equal(themeRes.ok, false, 'setWindowTheme must NOT silently swallow rejection');
  assert.ok(String(themeRes.error).includes('host.set_window_theme_rejected'));
  const rdBoundsRes = await rejCtx.bfHost.nativeRemoteDesk.updateBounds({ x: 0, y: 0, width: 100, height: 100 });
  assert.equal(rdBoundsRes.ok, false, 'remoteDesk.updateBounds must NOT silently swallow rejection');
  const h264BoundsRes = await rejCtx.bfHost.nativeH264.updateBounds({ x: 0, y: 0, width: 100, height: 100 });
  assert.equal(h264BoundsRes.ok, false, 'nativeH264.updateBounds must NOT silently swallow rejection');

  // Cold-buffered notification tap before UI subscribes + warm second tap
  rejCtx.__bfHostNotificationTap({ id: 'ap-shim-beta', routeHint: 'approvals:ap-shim-beta' });
  const receivedTaps = [];
  const unsubTap = rejCtx.botflow.mobileSixBridges.onNotificationTap((p) => receivedTaps.push(p));
  rejCtx.__bfHostNotificationTap({ id: 'ap-shim-alpha', routeHint: 'approvals:ap-shim-alpha' });
  unsubTap();
  assert.equal(receivedTaps.length, 2);
  assert.equal(receivedTaps[0].approvalId, 'ap-shim-beta');
  assert.equal(receivedTaps[0].todoId, 'ap-shim-beta');
  assert.equal(receivedTaps[0].routeHint, 'approvals:ap-shim-beta');
  assert.equal(receivedTaps[1].approvalId, 'ap-shim-alpha');

  // 12b. Real OHOS OhosSystemBridge.postLocalNotification + BotFlowAbility wantAgent 2-approval cold+warm & unsupported fallback
  const sysBridgeRaw = fs.readFileSync(
    path.join(repoRoot, 'clients/mobile_shells/harmonyos/entry/src/main/ets/bridges/OhosSystemBridge.ets'),
    'utf8',
  );
  const abilityRaw = fs.readFileSync(
    path.join(repoRoot, 'clients/mobile_shells/harmonyos/entry/src/main/ets/entryability/BotFlowAbility.ets'),
    'utf8',
  );
  const sysBridgeStripped = stripTypeScriptTypes(
    sysBridgeRaw.replace(/^import[\s\S]*?;\s*$/gm, '').replace(/export\s+/g, ''),
    { mode: 'strip' },
  );
  const abilityTapMatch = abilityRaw.match(/export function extractOhosNotificationTapFromWant[\s\S]*?^}/m);
  assert.ok(abilityTapMatch, 'extractOhosNotificationTapFromWant must exist in BotFlowAbility.ets');
  const extractTapJs = stripTypeScriptTypes(abilityTapMatch[0].replace(/export\s+/, ''), { mode: 'strip' });

  const publishedCalls = [];
  const wantAgentCalls = [];
  let failWantAgent = false;
  const ohosNotifBox = {
    notificationManager: {
      ContentType: { NOTIFICATION_CONTENT_BASIC_TEXT: 0 },
      async isNotificationEnabled() { return true; },
      async publish(req) { publishedCalls.push(req); },
    },
    wantAgent: {
      OperationType: { START_ABILITY: 2 },
      WantAgentFlags: { UPDATE_PRESENT_FLAG: 1 },
      async getWantAgent(info) {
        if (failWantAgent) throw new Error('wantAgent_unavailable');
        wantAgentCalls.push(info);
        return { _agentFor: info.wants[0] };
      },
    },
    pasteboard: {}, fileIo: {}, picker: {}, http: {}, vibrator: {}, util: mockUtil, window: {},
    formatOhosError: (e) => (e && e.message ? String(e.message) : String(e)),
    Date, Math, String, Number, Boolean, Object, Array, Promise, Error,
    SysExport: null, extractTap: null,
  };
  vm.runInNewContext(`${sysBridgeStripped}\n${extractTapJs}\nSysExport = OhosSystemBridge; extractTap = extractOhosNotificationTapFromWant;`, ohosNotifBox);
  const ohosSys = new ohosNotifBox.SysExport(
    { abilityInfo: { bundleName: 'io.botflow.harmony', name: 'BotFlowAbility' } },
    {},
    {},
  );
  const pubAlpha = await ohosSys.postLocalNotification({ id: 'ap-ohos-alpha', title: 'Alpha', body: 'A', routeHint: 'approvals:ap-ohos-alpha' });
  const pubBeta = await ohosSys.postLocalNotification({ id: 'ap-ohos-beta', title: 'Beta', body: 'B', routeHint: 'approvals:ap-ohos-beta' });
  assert.equal(pubAlpha.ok, true);
  assert.equal(pubAlpha.approvalId, 'ap-ohos-alpha');
  assert.equal(pubBeta.ok, true);
  assert.equal(pubBeta.approvalId, 'ap-ohos-beta');
  assert.equal(publishedCalls.length, 2);
  assert.ok(publishedCalls[0].wantAgent && publishedCalls[1].wantAgent, 'OHOS publish must attach wantAgent');
  const tappedBeta = ohosNotifBox.extractTap(wantAgentCalls[1].wants[0]);
  const tappedAlpha = ohosNotifBox.extractTap(wantAgentCalls[0].wants[0]);
  assert.equal(tappedBeta.approvalId, 'ap-ohos-beta');
  assert.equal(tappedBeta.todoId, 'ap-ohos-beta');
  assert.equal(tappedBeta.routeHint, 'approvals:ap-ohos-beta');
  assert.equal(tappedAlpha.approvalId, 'ap-ohos-alpha');

  // If wantAgent creation fails on host, MUST return explicit unsupported_on_host + in_app_bell fallback and NOT publish
  failWantAgent = true;
  const pubUnsupported = await ohosSys.postLocalNotification({ id: 'ap-ohos-gamma', title: 'Gamma', body: 'C', routeHint: 'approvals:ap-ohos-gamma' });
  assert.equal(pubUnsupported.ok, false);
  assert.equal(pubUnsupported.error, 'unsupported_on_host');
  assert.equal(pubUnsupported.fallback, 'in_app_bell');
  assert.equal(publishedCalls.length, 2, 'Failed wantAgent must NEVER publish a tap-less notification');

  // 12c. Real wall-clock TMR-T3-04 + TMR-T3-05 on OhosRemoteDeskBridge (no fake clock!)
  let wcAudioHeld = false;
  const wcBox = {
    util: mockUtil,
    h264Napi: mockH264Napi,
    setInterval,
    clearInterval,
    Uint8Array, DataView, Array, Number, String, Boolean, Date, Math, RegExp, Object, Promise,
    resultExport: null,
  };
  vm.runInNewContext(`${stripped}\nresultExport = OhosRemoteDeskBridge;`, wcBox);
  const wcBridge = new wcBox.resultExport(
    { async acquireAfarAudio() { wcAudioHeld = true; }, release() { wcAudioHeld = false; } },
    async () => {},
  );
  // Real wall-clock short TTL (1100ms)
  const wcFatals = [];
  const tStart = Date.now();
  const wcT1 = { ...mkTicket('1234567890abcdef', 0x41), ticketExpiresAtMs: Date.now() + 1100 };
  assert.equal((await wcBridge.openSession(wcT1, () => {}, (f) => wcFatals.push(f))).ok, true);
  assert.equal(wcAudioHeld, true);
  await new Promise((r) => setTimeout(r, 2300));
  assert.equal(wcFatals.length, 1, 'Real wall-clock OHOS TTL must emit TICKET_TTL_EXPIRED');
  assert.equal(wcFatals[0].code, 'TICKET_TTL_EXPIRED');
  assert.equal(wcBridge.isActive(), false);
  assert.equal(wcAudioHeld, false);
  assert.ok(Date.now() - tStart >= 1000);

  // Normal close + 1300ms real wall-clock late-callback window + double-close + reopen + inactive vs <100ms paused
  const wcLateFatals = [];
  const wcLateMetrics = [];
  const wcT2 = { ...mkTicket('fedcba0987654321', 0x42), ticketExpiresAtMs: Date.now() + 1200 };
  assert.equal((await wcBridge.openSession(wcT2, (m) => wcLateMetrics.push(m), (f) => wcLateFatals.push(f))).ok, true);
  assert.equal(await wcBridge.closeSession('normal_close'), true);
  assert.equal(await wcBridge.closeSession('double_close'), false);
  const metricsBeforeWait = wcLateMetrics.length;
  await new Promise((r) => setTimeout(r, 1300));
  assert.equal(wcLateFatals.length, 0, '0 late fatal callbacks in real wall-clock window');
  assert.equal(wcLateMetrics.length, metricsBeforeWait, '0 late metrics callbacks in real wall-clock window');

  // Reopen -> inactive retains -> paused kills <100ms
  const wcT3 = { ...mkTicket('0123456789abcdef', 0x43), ticketExpiresAtMs: Date.now() + 10000 };
  assert.equal((await wcBridge.openSession(wcT3, () => {}, () => {})).ok, true);
  // inactive -> retain
  assert.equal(wcBridge.isActive(), true);
  assert.equal(wcAudioHeld, true);
  // paused -> <100ms emergencyKill
  const killT0 = performance.now();
  await wcBridge.closeSession('ability_paused');
  const killElapsedMs = performance.now() - killT0;
  assert.equal(wcBridge.isActive(), false);
  assert.equal(wcAudioHeld, false);
  assert.ok(killElapsedMs < 100, `OHOS paused emergencyKill must complete <100ms (got ${killElapsedMs.toFixed(2)}ms)`);

  // 13. BF-823: setPresentationMode, bare-IP hostAddrs normalization, clipboard TLV kind=8 (<=64KiB & skip_clipboard_sync)
  const clipTicket = { ...mkTicket('aaaa2222bbbb3333', 0x45), hostAddrs: ['127.0.0.1:41689'], view_profile: 'mini', clipboard_sync: true };
  assert.equal((await wcBridge.openSession(clipTicket, () => {}, () => {})).ok, true);
  assert.equal(wcBridge.getPresentationMode(), 'mini_centered');
  assert.equal(wcBridge.setPresentationMode('fullscreen').ok, true);
  assert.equal(wcBridge.setPresentationMode('pip').ok, false);
  assert.equal((await wcBridge.sendClipboardText('bf823-sync')).ok, true);
  assert.equal((await wcBridge.sendClipboardText('x'.repeat(65537))).error, 'CLIPBOARD_TOO_LARGE');
  wcBridge.setClipboardPolicy(true, true);
  assert.equal((await wcBridge.sendClipboardText('vault-secret')).error, 'CLIPBOARD_SYNC_DISABLED');
  const normBox = { util: mockUtil, h264Napi: mockH264Napi, Uint8Array, DataView, Array, Number, String, Boolean, Date, Math, RegExp, Object, Promise, fn: null };
  vm.runInNewContext(`${stripped}\nfn = normalizeAfarHostAddr;`, normBox);
  assert.equal(normBox.fn('192.168.50.7:41689'), '192.168.50.7');
  assert.equal(normBox.fn('[fe80::1]:41689'), 'fe80::1');
  assert.equal(normBox.fn('fd00::42'), 'fd00::42');
  await wcBridge.closeSession('bf823_done');

  // 14. P1-VIVO-LAN-DISCOVERY-BF391: OHOS RFC1918 /24 HTTP :41689/rpc dm.ping LAN discovery parity + dedupe + sort
  const { isPrivateLanIpv4, buildSubnetScanTargets, parseDmPingPeer, mergeAndSortLanPeers } = netSandbox.lanExports;
  assert.equal(isPrivateLanIpv4('10.0.0.5'), true);
  assert.equal(isPrivateLanIpv4('172.16.1.2'), true);
  assert.equal(isPrivateLanIpv4('172.31.255.1'), true);
  assert.equal(isPrivateLanIpv4('192.168.50.7'), true);
  assert.equal(isPrivateLanIpv4('172.15.0.1'), false);
  assert.equal(isPrivateLanIpv4('172.32.0.1'), false);
  assert.equal(isPrivateLanIpv4('127.0.0.1'), false);
  assert.equal(isPrivateLanIpv4('169.254.1.1'), false);
  assert.equal(isPrivateLanIpv4('8.8.8.8'), false);

  const ohosTargets = buildSubnetScanTargets(['192.168.50.46', '127.0.0.1', '8.8.8.8']);
  assert.equal(ohosTargets.length, 253);
  assert.equal(ohosTargets.includes('192.168.50.46'), false);
  assert.equal(ohosTargets.includes('192.168.50.7'), true);

  const parsedPing = parseDmPingPeer(
    '192.168.50.7',
    41689,
    200,
    JSON.stringify({
      id: 1,
      ok: true,
      result: {
        pong: true,
        device_name: 'MacPrimary',
        device_id: 'dev_mac_7',
        is_primary: true,
        role: 'primary',
        role_tier: 10,
        account_name: 'qmq',
        spki_fingerprint: 'b'.repeat(64),
        port: 41689,
      },
    }),
  );
  assert.ok(parsedPing && parsedPing.isPrimary === true && parsedPing.deviceName === 'MacPrimary' && parsedPing.accountHint === 'qmq');
  assert.equal(parseDmPingPeer('192.168.50.88', 41689, 200, JSON.stringify({ ok: true, result: { pong: true, role_tier: 1 } })), null);

  const mergedPeers = mergeAndSortLanPeers(
    [
      { host: '192.168.50.9', port: 41689, deviceName: 'Alpha-Sec', deviceId: 'd9', role: 'secondary', isPrimary: false, roleTier: 10, accountHint: '', spkiFingerprint: '' },
      parsedPing,
    ],
    [
      { host: '192.168.50.7', port: 41689, deviceName: 'StaleUDP', deviceId: 'd7', role: 'primary', isPrimary: true, roleTier: 10, accountHint: '', spkiFingerprint: '' },
    ],
  );
  assert.equal(mergedPeers.length, 2);
  assert.equal(mergedPeers[0].host, '192.168.50.7');
  assert.equal(mergedPeers[0].deviceName, 'MacPrimary');
  assert.equal(mergedPeers[0].isPrimary, true);
  assert.equal(mergedPeers[1].host, '192.168.50.9');

  // End-to-end OhosNetBridge.discoverLan() with HTTP /24 dm.ping + duplicate UDP reply
  let lanUdpHandler = null;
  const lanProbedHosts = [];
  const lanSandbox = {
    connection: {
      async getAllNets() { return [{ netId: 101 }]; },
      async getDefaultNet() { return { netId: 101 }; },
      async getConnectionProperties() { return { linkAddresses: [{ address: { address: '192.168.50.46' } }] }; },
    },
    http: {
      RequestMethod: { GET: 'GET', POST: 'POST', PUT: 'PUT', DELETE: 'DELETE' },
      HttpDataType: { STRING: 0 },
      createHttp() {
        return {
          async request(url, opts) {
            lanProbedHosts.push(url);
            if (url === 'http://192.168.50.7:41689/rpc') {
              assert.equal(JSON.parse(opts.extraData).method, 'dm.ping');
              return {
                responseCode: 200,
                result: JSON.stringify({
                  id: 1, ok: true,
                  result: { pong: true, device_name: 'Mac-Mini-Primary', is_primary: true, role: 'primary', account_hint: 'boss', port: 41689 },
                }),
              };
            }
            if (url === 'http://192.168.50.12:41689/rpc') {
              return {
                responseCode: 200,
                result: JSON.stringify({
                  id: 1, ok: true,
                  result: { pong: true, name: 'Win-Worker', is_primary: false, role: 'secondary', port: 41689 },
                }),
              };
            }
            throw { code: 2300007, message: 'refused' };
          },
          destroy() {},
        };
      },
    },
    socket: {
      constructUDPSocketInstance() {
        return {
          async bind() {},
          async setExtraOptions() {},
          on(_ev, cb) { lanUdpHandler = cb; },
          off() { lanUdpHandler = null; },
          async send() {
            if (lanUdpHandler) {
              lanUdpHandler({
                remoteInfo: { address: '192.168.50.7' },
                message: Buffer.from(JSON.stringify({ http_port: 41689, device_name: 'OldUDP', role: 'primary' })),
              });
            }
          },
          async close() {},
        };
      },
    },
    util: mockNetUtil,
    formatOhosError,
    setTimeout,
    Uint8Array, Array, Map, Set, Number, String, Boolean, Date, Math, RegExp, Object, JSON, Promise,
    NetCls: null,
  };
  vm.runInNewContext(`${netStripped}\nNetCls = OhosNetBridge;`, lanSandbox);
  const lanBridge = new lanSandbox.NetCls(mockSecureStorage);
  const discRes = await lanBridge.discoverLan();
  assert.equal(discRes.ok, true);
  assert.equal(lanProbedHosts.length, 253, 'OHOS discoverLan must scan all 253 /24 peers');
  assert.equal(discRes.peers.length, 2, 'OHOS discoverLan must dedupe HTTP + UDP by host:port');
  assert.equal(discRes.peers[0].host, '192.168.50.7');
  assert.equal(discRes.peers[0].deviceName, 'Mac-Mini-Primary');
  assert.equal(discRes.peers[0].isPrimary, true);
  assert.equal(discRes.peers[0].accountHint, 'boss');
  assert.equal(discRes.peers[1].host, '192.168.50.12');
  assert.equal(discRes.peers[1].isPrimary, false);
}

// 4. Wave2-C2 (P0 BF-1071 + P1 BF-1077): pure-C11 libafar_mobile_core.a linkage, legacy AFV6 deletion,
// unified video stage, aspect-fit + pinch-zoom/pan math, immersive bars, non-trapping Back, QA R2 P2 onNativeClosed filter.
{
  // (a) Verify legacy hand-rolled AFV6 files are physically deleted and CMakeLists links third/afar-client
  const legacyDeletedFiles = [
    'clients/mobile_shells/harmonyos/entry/src/main/cpp/afar_v6_ohos_napi.cpp',
    'clients/mobile_shells/harmonyos/entry/src/main/cpp/afar_v6_crypto_core.h',
    'clients/mobile_shells/harmonyos/entry/src/test/afar_v6_crypto_test.cpp',
  ];
  for (const rel of legacyDeletedFiles) {
    assert.equal(fs.existsSync(path.join(repoRoot, rel)), false, `Legacy hand-rolled file MUST be deleted: ${rel}`);
  }
  const cmakeSrc = fs.readFileSync(
    path.join(repoRoot, 'clients/mobile_shells/harmonyos/entry/src/main/cpp/CMakeLists.txt'),
    'utf8',
  );
  assert.equal(cmakeSrc.includes('LANGUAGES C CXX'), true, 'CMakeLists must enable C and CXX');
  assert.equal(cmakeSrc.includes('third/afar-client'), true, 'CMakeLists must add_subdirectory third/afar-client');
  assert.equal(cmakeSrc.includes('afar_mobile_core'), true, 'CMakeLists must link afar_mobile_core');
  assert.equal(cmakeSrc.includes('afar_v6_ohos_napi.cpp'), false, 'CMakeLists must NOT compile deleted afar_v6_ohos_napi.cpp');

  const napiSrc = fs.readFileSync(
    path.join(repoRoot, 'clients/mobile_shells/harmonyos/entry/src/main/cpp/h264_ohos_napi.cpp'),
    'utf8',
  );
  assert.equal(napiSrc.includes('#include "af_mob_client.h"'), true, 'h264_ohos_napi.cpp must include af_mob_client.h');
  assert.equal(napiSrc.includes('af_mob_hvcc_to_annexb'), true, 'h264_ohos_napi.cpp must use af_mob_hvcc_to_annexb');
  assert.equal(napiSrc.includes('af_mob_wipe('), true, 'h264_ohos_napi.cpp must wipe master_key after start');
  assert.equal(napiSrc.includes('napi_create_threadsafe_function'), true, 'h264_ohos_napi.cpp must use TSFN callbacks');
  assert.equal(napiSrc.includes('ForTest'), false, 'Production C++ must NOT contain ForTest symbols (BF-ARCH-15)');

  // (b) Load real OhosUnifiedVideoStage.ets in Node VM: BF-1077 unified eviction + BF-1071 aspect-fit/zoom/pan/HUD guard/immersive
  const stagePath = path.join(repoRoot, 'clients/mobile_shells/harmonyos/entry/src/main/ets/bridges/OhosUnifiedVideoStage.ets');
  const stageStripped = stripTypeScriptTypes(fs.readFileSync(stagePath, 'utf8'), { mode: 'transform' })
    .replace(/^\s*import\b[^;]+;?\s*$/gm, '')
    .replace(/\bexport\s+(?=(?:const|let|var|class|function)\b)/g, '');
  const stageBox = {
    Number, String, Boolean, Math, Array, Object, Promise,
    out: null,
  };
  vm.runInNewContext(
    `${stageStripped}\nout = { OhosUnifiedVideoStage, computeOhosAspectFitRect, mapOhosPointToNormalizedVideo, isPointInOhosHudGuardZone, mapOhosKeyCodeToHidUsage };`,
    stageBox,
  );
  const {
    OhosUnifiedVideoStage,
    computeOhosAspectFitRect,
    mapOhosPointToNormalizedVideo,
    isPointInOhosHudGuardZone,
    mapOhosKeyCodeToHidUsage,
  } = stageBox.out;

  // Portrait HBN-AL00 (388x862 vp, 16:9 1920x1080 stream) -> MUST NOT stretch vertically to 388x862!
  const fitPortrait = computeOhosAspectFitRect({ x: 0, y: 0, width: 388, height: 862 }, 1920, 1080, 1.0, 0, 0);
  assert.equal(fitPortrait.width, 388);
  assert.ok(Math.abs(fitPortrait.height - 218.25) < 0.05, `Expected 16:9 aspect-fit height ~218.25, got ${fitPortrait.height}`);
  assert.equal(fitPortrait.x, 0);
  assert.ok(Math.abs(fitPortrait.y - 321.88) < 0.05, `Expected vertically centered y ~321.88, got ${fitPortrait.y}`);

  // Landscape (862x388 vp, 1920x1080) -> height=388, width~689.78
  const fitLand = computeOhosAspectFitRect({ x: 0, y: 0, width: 862, height: 388 }, 1920, 1080, 1.0, 0, 0);
  assert.equal(fitLand.height, 388);
  assert.ok(Math.abs(fitLand.width - 689.78) < 0.05);

  // Pinch-zoom 2.0x + pan clamping
  const fitZoomed = computeOhosAspectFitRect({ x: 0, y: 0, width: 388, height: 862 }, 1920, 1080, 2.0, 9999, -9999);
  assert.equal(fitZoomed.width, 776);
  assert.ok(Math.abs(fitZoomed.height - 436.5) < 0.05);
  assert.equal(fitZoomed.x, 0, 'Pan X must clamp at left edge (maxPanX = (776-388)/2 = 194 -> x=0)');
  assert.ok(Math.abs(fitZoomed.y - (862 - 436.5) / 2) < 0.05, 'Pan Y must clamp at 0 when zoomed height < container height');

  // Touch coordinate mapping + letterbox rejection + HUD guard zone + HID key mapping
  assert.equal(mapOhosPointToNormalizedVideo(100, 10, fitPortrait), null, 'Top letterbox tap must return null');
  const centerPt = mapOhosPointToNormalizedVideo(194, fitPortrait.y + fitPortrait.height / 2, fitPortrait);
  assert.ok(centerPt && Math.abs(centerPt.nx - 0.5) < 0.01 && Math.abs(centerPt.ny - 0.5) < 0.01);
  assert.equal(isPointInOhosHudGuardZone(340, 32, 388, 36, 'fullscreen'), true, 'Top DE-01 pill strip must be guarded');
  assert.equal(isPointInOhosHudGuardZone(194, 430, 388, 36, 'fullscreen'), false, 'Video center must NOT be guarded');
  assert.equal(mapOhosKeyCodeToHidUsage(2017), 0x04, 'A -> HID 0x04');
  assert.equal(mapOhosKeyCodeToHidUsage(2054), 0x28, 'Enter -> HID 0x28');
  assert.equal(mapOhosKeyCodeToHidUsage(2070), 0x29, 'Escape -> HID 0x29');

  // Unified stage eviction (H264 <-> Afar) + immersive bar enable/restore
  const stage = new OhosUnifiedVideoStage();
  let h264Evicted = 0;
  let afarEvicted = 0;
  let lastSnap = null;
  stage.setHooks(
    () => { h264Evicted += 1; },
    () => { afarEvicted += 1; },
    () => {},
    () => {},
    (s) => { lastSnap = s; },
  );
  stage.setViewportSize(388, 862);
  stage.activate('h264', 'fullscreen');
  assert.equal(stage.getActiveKind(), 'h264');
  stage.activate('afar', 'mini_centered');
  assert.equal(h264Evicted, 1, 'Activating afar MUST evict h264 (0 competing cutouts)');
  assert.equal(stage.getActiveKind(), 'afar');
  stage.setVideoSize(1920, 1080);
  stage.setPresentationMode('fullscreen');
  assert.equal(stage.isAfarFullscreen(), true);
  assert.ok(lastSnap && Math.abs(lastSnap.renderRect.height - 218.25) < 0.05);

  const winCalls = [];
  const mockWin = {
    async setWindowSystemBarEnable(bars) { winCalls.push(['bars', Array.from(bars)]); },
    async setWindowKeepScreenOn(on) { winCalls.push(['keepOn', on]); },
  };
  await stage.applyImmersiveWindowState(mockWin, true);
  await stage.applyImmersiveWindowState(mockWin, false);
  assert.deepEqual(winCalls, [
    ['bars', []],
    ['keepOn', true],
    ['bars', ['status', 'navigation']],
    ['keepOn', false],
  ]);

  // (c) Concurrent close during openSession await + QA R2 P2 onNativeClosed filter + live onVideoSizeChanged + input forwarding
  let activeTimers = new Set();
  let nextTimerId = 10;
  let r2NativeCbs = null;
  let r2NativeOpen = false;
  let r2OpenResult = { ok: true, code: 0 };
  const r2Inputs = [];
  const r2Napi = {
    afarBindSurface() { return true; },
    afarUnbindSurface() {},
    afarOpen(_t, cbs) {
      r2NativeCbs = cbs;
      r2NativeOpen = r2OpenResult.ok;
      return r2OpenResult;
    },
    afarClose() { r2NativeOpen = false; },
    afarSuspend() { return r2NativeOpen; },
    afarResume() { return r2NativeOpen; },
    afarSetInputMode() { return r2NativeOpen; },
    afarSetAudio() { return r2NativeOpen; },
    afarPushTouch(c, p, x, y) { r2Inputs.push(['touch', c, p, x, y]); return r2NativeOpen; },
    afarPushMouseAbs(x, y) { r2Inputs.push(['abs', x, y]); return r2NativeOpen; },
    afarPushMouseBtn(b, d, x, y) { r2Inputs.push(['btn', b, d, x, y]); return r2NativeOpen; },
    afarPushMouseRelWheel(dx, dy, wx, wy) { r2Inputs.push(['wheel', dx, dy, wx, wy]); return r2NativeOpen; },
    afarPushKey(h, d) { r2Inputs.push(['key', h, d]); return r2NativeOpen; },
    afarPushText(t) { r2Inputs.push(['text', t]); return r2NativeOpen; },
    afarPushClipboard(t) { r2Inputs.push(['clip', t]); return r2NativeOpen; },
    afarReqIdr() { r2Inputs.push(['idr']); return r2NativeOpen; },
    afarReleaseAll() { return r2NativeOpen; },
    afarFeedRelay() { return r2NativeOpen; },
    afarGetMetrics() { return null; },
  };
  const r2Sandbox = {
    util: mockUtil,
    h264Napi: r2Napi,
    setInterval: (fn) => { const id = nextTimerId++; activeTimers.add(id); return id; },
    clearInterval: (id) => { activeTimers.delete(id); },
    Uint8Array, DataView, Array, Number, String, Boolean, Date, Math, RegExp, Object, Promise, Set,
    resultExport: null,
  };
  vm.runInNewContext(`${stripped}\nresultExport = OhosRemoteDeskBridge;`, r2Sandbox);
  const R2Bridge = r2Sandbox.resultExport;

  // Concurrent close during audioArbitrator await -> 0 leaked timers, active=false
  let unlockAudio;
  const audioGate = new Promise((r) => { unlockAudio = r; });
  const b1 = new R2Bridge({ async acquireAfarAudio() { await audioGate; }, release() {} }, async () => {}, stage);
  const openP = b1.openSession(mkTicket('aaaa1111bbbb2222', 0x55), () => {}, () => {});
  await new Promise((r) => setTimeout(r, 10));
  await b1.closeSession('user_cancel_mid_open');
  unlockAudio();
  const cancelRes = await openP;
  assert.equal(cancelRes.ok, false, 'Cancelled openSession must fail cleanly');
  assert.equal(activeTimers.size, 0, 'ZERO watchdog timers may leak on concurrent close');

  // IPv4 candidate prioritization + live videoSizeChanged + native input forwarding + view_only guard + QA R2 P2 onNativeClosed filter
  r2OpenResult = { ok: true, code: 0 };
  const b4 = new R2Bridge({ async acquireAfarAudio() {}, release() {} }, async () => {}, stage);
  const fatals = [];
  const metricsLog = [];
  const res4 = await b4.openSession({
    ...mkTicket('1234567890abcdef', 0x88),
    hostAddrs: ['fe80::1', '127.0.0.1', '192.168.50.7:45100'],
  }, (m) => metricsLog.push(m), (f) => fatals.push(f));
  assert.equal(res4.ok, true);
  assert.equal(b4.getConnectedAddr(), '192.168.50.7', 'IPv4 non-loopback candidate must outrank IPv6 & loopback');
  r2NativeCbs.onVideoSizeChanged(2560, 1440);
  assert.equal(stage.getSnapshot().videoWidth, 2560);
  assert.equal(stage.getSnapshot().videoHeight, 1440);
  r2NativeCbs.onMetrics({ fps: 60, rttMs: 9, lossPermille: 5, vidFramesOk: 120 });
  assert.equal(metricsLog.length, 1);
  assert.equal(metricsLog[0].decodeFps, 60);
  assert.equal(b4.pushTouch(0, 0, 0.5, 0.5), true);
  assert.equal(b4.pushKey(0x28, true), true);
  assert.equal(b4.pushText('hi'), true);
  assert.equal(b4.reqIdr(), true);
  await b4.setInputMode('view_only');
  assert.equal(b4.pushTouch(0, 0, 0.5, 0.5), false, 'view_only must block touch input');
  assert.equal(b4.pushText('blocked'), false, 'view_only must block text input');

  // Unexpected remote close -> emits 1 fatal; subsequent stale/duplicate onState(4) -> filtered out (0 extra fatals!)
  r2NativeCbs.onState(4, -5, 'peer_drop');
  await new Promise((r) => setTimeout(r, 10));
  r2NativeCbs.onState(4, 0, 'duplicate_closed');
  await new Promise((r) => setTimeout(r, 10));
  assert.equal(fatals.length, 1, 'QA R2 P2 filter: unexpected remote close emits exactly 1 fatal, stale duplicate ignored');
  assert.equal(fatals[0].code, 'AF_MOB_ERR_-5');
  assert.equal(activeTimers.size, 0);

  // (d) Verify Index.ets BF-1071 + BF-1077 + BF-1121 + BF-1124 structural invariants
  const stageEtsSrc = fs.readFileSync(
    path.join(repoRoot, 'clients/mobile_shells/harmonyos/entry/src/main/ets/bridges/OhosAfarFullscreenStage.ets'),
    'utf8',
  );
  assert.equal(indexEtsSrc.includes("id: 'bf_unified_video_surface'"), true, 'Index.ets must use ONE unified XComponent');
  assert.equal(indexEtsSrc.includes('bf_remote_desk_surface'), false, 'Index.ets must NOT keep legacy dual bf_remote_desk_surface');
  assert.equal(indexEtsSrc.includes('bf_h264_surface'), false, 'Index.ets must NOT keep legacy dual bf_h264_surface');
  assert.equal(indexEtsSrc.includes('OhosUnifiedVideoStage'), true, 'Index.ets must wire OhosUnifiedVideoStage');
  assert.equal(indexEtsSrc.includes('OhosPrimaryWebHost({'), true, 'BF-1124: Index.ets must isolate primary Web inside OhosPrimaryWebHost');
  assert.equal(indexEtsSrc.includes('.javaScriptProxy('), false, 'BF-1124: Index.ets must NOT re-bind inline .javaScriptProxy inside build()');
  assert.equal(indexEtsSrc.includes('OhosAfarFullscreenStage({'), true, 'BF-1121: Index.ets must mount native OhosAfarFullscreenStage in Stage-2');
  assert.equal(indexEtsSrc.includes('PinchGesture({ fingers: 2 })'), false, 'BF-1121: Web must NOT attach colliding parallel PinchGesture');
  assert.equal(indexEtsSrc.includes('PanGesture({ fingers: 2 })'), false, 'BF-1121: Web must NOT attach colliding parallel PanGesture');
  assert.equal(indexEtsSrc.includes("if (this.videoStage.isAfarFullscreen())"), true, 'Index.ets onBackPress must escape Stage-2 fullscreen cleanly');
  assert.equal(indexEtsSrc.includes('bf-remote-desk-presentation'), true, 'Index.ets must sync presentation exit to WebView');
  assert.equal(indexEtsSrc.includes('.onDestroy(() => {'), true, 'Index.ets XComponent must unbind surface onDestroy');
  assert.equal(indexEtsSrc.includes('unbindSurfaceId()'), true, 'Index.ets must unbindSurfaceId on close/destroy');
  assert.ok(indexEtsSrc.split('\n').length <= 800, `Index.ets must stay <= 800L (got ${indexEtsSrc.split('\n').length})`);

  // (e) QA R1 (R1230-005340) + Wave 2 Rework Regressions: P1-3, P1-5, P1-6 & P2
  // P1-3 + BF-1121: Stage-2 single-entrypoint raw onTouch routes strictly through feedGestureTouch -> af_mob_gesture (0 duplicate touch+mouse!)
  const dispatchTouchMatch = stageEtsSrc.match(/private dispatchRawTouch\([\s\S]*?^\s{2}\}/m);
  assert.ok(dispatchTouchMatch, 'BF-1121: OhosAfarFullscreenStage must define dispatchRawTouch');
  assert.equal(dispatchTouchMatch[0].includes('cb.onRawTouch('), true, 'BF-1121: dispatchRawTouch must route raw touches via single onRawTouch');
  assert.equal(stageEtsSrc.includes('feedGestureTouch('), true, 'BF-1121: OhosAfarFullscreenStage must route Stage-2 touches into af_mob_gesture via feedGestureTouch');
  assert.equal(dispatchTouchMatch[0].includes('pushMouseBtn('), false, 'P1-3: dispatchRawTouch must NOT emit duplicate pushMouseBtn');
  assert.equal(dispatchTouchMatch[0].includes('pushMouseAbs('), false, 'P1-3: dispatchRawTouch must NOT emit duplicate pushMouseAbs');

  // P1-5: AF_VFLAG_CONFIG skip in CbOnVideoFrame + IsReadyFor guard in CbOnVideoSizeChanged + 8MiB kMaxAnnexBFrameBytes
  assert.equal(napiSrc.includes('constexpr size_t kMaxAnnexBFrameBytes = 8u * 1024u * 1024u;'), true, 'P1-5: kMaxAnnexBFrameBytes must be 8MiB');
  const cbFrameMatch = napiSrc.match(/static void CbOnVideoFrame\([\s\S]*?^\s{4}\}/m);
  assert.ok(cbFrameMatch && cbFrameMatch[0].includes('if ((flags & AF_VFLAG_CONFIG) != 0u) return;'), 'P1-5: CbOnVideoFrame must skip AF_VFLAG_CONFIG before hvcc_to_annexb');
  const cbSizeMatch = napiSrc.match(/static void CbOnVideoSizeChanged\([\s\S]*?^\s{4}\}/m);
  assert.ok(cbSizeMatch && cbSizeMatch[0].includes('!s->decoder_.IsReadyFor('), 'P1-5: CbOnVideoSizeChanged must guard Init with IsReadyFor');

  // P1-6: hybridRelay read before hostAddrs/UDP port checks + strict int range checks (ZERO silent bitmasking)
  const hybridIdx = napiSrc.indexOf('ticket.hybrid_relay = GetBoolProp(');
  const hostCheckIdx = napiSrc.indexOf('if (!ticket.hybrid_relay && ticket.host_addr_cnt == 0)');
  assert.ok(hybridIdx > 0 && hostCheckIdx > hybridIdx, 'P1-6: NapiAfarOpen must read hybridRelay before checking hostAddrs/ports');
  assert.equal(napiSrc.includes('btn < 0 || btn > 255'), true, 'P1-6: NapiAfarPushMouseBtn must validate btn 0..255');
  assert.equal(napiSrc.includes('hid < 0 || hid > 65535'), true, 'P1-6: NapiAfarPushKey must validate hid 0..65535');
  assert.equal(napiSrc.includes('AF_MOB_RELAY_CH_VIDEO') && napiSrc.includes('AF_MOB_RELAY_CH_AUDIO'), true, 'P1-6: NapiAfarFeedRelay must validate ch 1..3');
  assert.equal(napiSrc.includes('& 0xFF'), false, 'P1-6: NAPI must NOT silently bitmask ints with & 0xFF');
  assert.equal(napiSrc.includes('& 0xFFFF'), false, 'P1-6: NAPI must NOT silently bitmask ints with & 0xFFFF');

  // Runtime P1-6 test on OhosRemoteDeskBridge: hybridRelay=true allows empty hostAddrs & port=0; out-of-range inputs rejected
  const bHybrid = new R2Bridge({ async acquireAfarAudio() {}, release() {} }, async () => {}, stage);
  const rHybridOk = await bHybrid.openSession({
    ...mkTicket('ab12cd34ef560198', 0x91),
    hybridRelay: true,
    hostAddrs: [],
    videoPort: 0,
    inputPort: 0,
  }, () => {}, () => {});
  assert.equal(rHybridOk.ok, true, 'P1-6: hybridRelay=true must allow empty hostAddrs and port=0');
  assert.equal(bHybrid.getConnectedAddr(), 'relay');
  assert.equal(bHybrid.pushMouseBtn(-1, true, 0.5, 0.5), false, 'P1-6: btn < 0 must be rejected');
  assert.equal(bHybrid.pushMouseBtn(256, true, 0.5, 0.5), false, 'P1-6: btn > 255 must be rejected');
  assert.equal(bHybrid.pushKey(70000, true), false, 'P1-6: hid > 65535 must be rejected');
  assert.equal(bHybrid.feedRelay(0, new Uint8Array([1])), false, 'P1-6: relay ch=0 must be rejected');
  assert.equal(bHybrid.feedRelay(4, new Uint8Array([1])), false, 'P1-6: relay ch=4 must be rejected');
  assert.equal(bHybrid.feedRelay(1, new Uint8Array([1])), true, 'P1-6: relay ch=1 must succeed');
  await bHybrid.closeSession('hybrid_done');
  const rNonHybridFail = await bHybrid.openSession({
    ...mkTicket('ab12cd34ef560199', 0x92),
    hybridRelay: false,
    hostAddrs: [],
    videoPort: 0,
    inputPort: 0,
  }, () => {}, () => {});
  assert.equal(rNonHybridFail.ok, false, 'P1-6: non-hybrid ticket with empty hostAddrs must fail');

  // P2: RAII KeyWipeGuard in NapiAfarOpen + onBackPress {detail:{reason:'user_close'}}
  assert.equal(napiSrc.includes('struct KeyWipeGuard'), true, 'P2: NapiAfarOpen must use RAII KeyWipeGuard wiping js_key_ptr on all paths');
  assert.equal(
    indexEtsSrc.includes("window.dispatchEvent(new CustomEvent('bf-remote-desk-closed',{detail:{reason:'user_close'}}));"),
    true,
    "P2: Index.ets onBackPress must pass {detail:{reason:'user_close'}}",
  );

  // (f) P0 BF-1095 + BF-1121 Regressions: macrotask deferral, stable Stack zIndex/HitTestMode, Stage-2 zIndex(6) isolation, 300ms Back failsafe
  const runJsFnMatch = indexEtsSrc.match(/private runPrimaryJs\([\s\S]*?^\s{2}\}/m);
  assert.ok(runJsFnMatch && runJsFnMatch[0].includes('setTimeout('), 'BF-1095: runPrimaryJs must defer runJavaScript via setTimeout macrotask');
  assert.match(indexEtsSrc, /new BfArkHostProxy\(\(raw: string\) => \{\s*setTimeout\(/, 'BF-1095: BfArkHostProxy must defer onBridgeMessage via setTimeout macrotask');
  assert.equal(indexEtsSrc.includes('if (this.stageFullscreen) { Column()'), false, 'BF-1095: must NOT conditionally insert Column ahead of XComponent');
  assert.equal(indexEtsSrc.includes('.zIndex(0).hitTestBehavior(HitTestMode.None)'), true, 'BF-1095/BF-1141: backdrop & XComponent must stay permanently at zIndex(0)+HitTestMode.None');
  assert.equal(indexEtsSrc.includes(".width('100%').height('100%').zIndex(1)"), true, 'BF-1095: OhosPrimaryWebHost container must set explicit zIndex(1)');
  assert.equal(indexEtsSrc.includes(".width('100%').height('100%').zIndex(6)"), true, 'BF-1121: OhosAfarFullscreenStage must mount above Web at zIndex(6)');
  const backFnMatch = indexEtsSrc.match(/onBackPress\(\): boolean \{[\s\S]*?^\s{2}\}/m);
  assert.ok(backFnMatch && backFnMatch[0].includes("closeRemoteDeskSession('user_close')"), 'BF-1141: Stage-1 onBackPress must deterministically close session immediately');

  // (g) P0 BF-1114: OHOS ticketTtlMs / ticket_ttl_ms clock-skew immunity (negative & positive skew + fail-closed)
  const ttlSandbox = { ...sandbox, ttlFnExport: null };
  vm.runInNewContext(`${stripped}\nttlFnExport = resolveOhosHandshakeTtlMs;`, ttlSandbox);
  const resolveTtl = ttlSandbox.ttlFnExport;
  const fixedNow = 1_760_000_000_000;
  assert.equal(resolveTtl(fixedNow - 120000, 45000, fixedNow), 45000, 'BF-1114: negative skew with explicit ticketTtlMs must honor 45000ms');
  assert.equal(resolveTtl(fixedNow + 240000, 180000, fixedNow), 60000, 'BF-1114: positive skew explicit TTL must clamp to 60000ms');
  assert.equal(resolveTtl(fixedNow + 30000, 200, fixedNow), 1000, 'BF-1114: small explicit TTL must clamp up to 1000ms');
  assert.equal(resolveTtl(fixedNow + 30000, 0, fixedNow), 0, 'BF-1114: explicit TTL=0 must fail closed');
  assert.equal(resolveTtl(fixedNow + 30000, 300001, fixedNow), 0, 'BF-1114: explicit TTL>300000 must fail closed');
  assert.equal(resolveTtl(fixedNow + 180000, null, fixedNow), 60000, 'BF-1114: legacy expiresAtMs behind-host skew clamps to 60000ms');
  assert.equal(resolveTtl(fixedNow - 5000, null, fixedNow), 1, 'BF-1114: legacy past expiresAtMs clamps to 1ms');
  assert.equal(resolveTtl(0, null, fixedNow), 20000, 'BF-1114: missing expiresAtMs falls back to 20000ms');

  const bSkew = new R2Bridge({ async acquireAfarAudio() {}, release() {} }, async () => {}, stage);
  const rNegSkew = await bSkew.openSession({
    ...mkTicket('0011223344556677', 0x41),
    ticketExpiresAtMs: Date.now() - 120000,
    ticketTtlMs: 45000,
  }, () => {}, () => {});
  assert.equal(rNegSkew.ok, true, 'BF-1114: openSession must succeed under negative clock skew when ticketTtlMs is valid');
  const rBadTtl = await bSkew.openSession({
    ...mkTicket('7766554433221100', 0x42),
    ticketExpiresAtMs: Date.now() + 30000,
    ticketTtlMs: 0,
  }, () => {}, () => {});
  assert.equal(rBadTtl.ok, false, 'BF-1114: openSession must reject invalid explicit ticketTtlMs=0');
  assert.equal(rBadTtl.error, 'TICKET_EXPIRED');
  await bSkew.closeSession('bf1114_done');

  // (h) OHOS Mic P1 (#44672): OhosMicBridge onError + Index.ets bf-native-mic-error dispatch + <=800L budget
  const micEtsSrc = fs.readFileSync(
    path.join(repoRoot, 'clients/mobile_shells/harmonyos/entry/src/main/ets/bridges/OhosMicBridge.ets'),
    'utf8',
  );
  assert.equal(micEtsSrc.includes('onError?: (message: string) => void'), true, 'OHOS Mic P1: OhosMicBridge.startCapture must accept onError');
  assert.equal(micEtsSrc.includes("cap.on('stateChange'"), true, 'OHOS Mic P1: OhosMicBridge must monitor AudioCapturer stateChange');
  assert.equal(micEtsSrc.includes('reportRuntimeError('), true, 'OHOS Mic P1: OhosMicBridge must report runtime read/state errors');
  assert.equal(indexEtsSrc.includes('__bfTabletNativeMicError'), true, 'OHOS Mic P1: Index.ets must invoke __bfTabletNativeMicError');
  assert.equal(indexEtsSrc.includes('bf-native-mic-error'), true, 'OHOS Mic P1: Index.ets must dispatch bf-native-mic-error');
  const indexLines = indexEtsSrc.trimEnd().split('\n').length;
  assert.ok(indexLines <= 800, `OHOS Index.ets must stay <= 800L (got ${indexLines}L)`);
}

console.log('OHOS_SUPERSEDE_AND_SHIM_GUARD_TEST: PASS');

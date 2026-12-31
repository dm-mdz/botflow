import assert from 'node:assert/strict';
import fs from 'node:fs';
import { stripTypeScriptTypes } from 'node:module';
import path from 'node:path';
import vm from 'node:vm';
import { fileURLToPath } from 'node:url';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const entryRoot = path.resolve(__dirname, '../..');
const readEntry = (rel) => fs.readFileSync(path.join(entryRoot, rel), 'utf8');

const indexSrc = readEntry('src/main/ets/pages/Index.ets');
const webHostSrc = readEntry('src/main/ets/bridges/OhosPrimaryWebHost.ets');
const stageSrc = readEntry('src/main/ets/bridges/OhosAfarFullscreenStage.ets');
const hudSrc = readEntry('src/main/ets/bridges/OhosAfarHudOverlay.ets');
const unifiedSrc = readEntry('src/main/ets/bridges/OhosUnifiedVideoStage.ets');
const bridgeSrc = readEntry('src/main/ets/bridges/OhosRemoteDeskBridge.ets');
const napiSrc = readEntry('src/main/cpp/h264_ohos_napi.cpp');
const cmakeSrc = readEntry('src/main/cpp/CMakeLists.txt');
const dtsSrc = readEntry('src/main/cpp/types/libh264_ohos_napi/index.d.ts');

// 1. P0 BF-1124: Primary Web + BfArkHost proxy isolation (ZERO inline .javaScriptProxy in Index.ets)
assert.equal(indexSrc.includes('.javaScriptProxy('), false, 'BF-1124: Index.ets must NOT re-bind .javaScriptProxy inside build()');
assert.equal(indexSrc.includes('OhosPrimaryWebHost({'), true, 'BF-1124: Index.ets must mount isolated OhosPrimaryWebHost');
assert.match(webHostSrc, /@Component\s+export\s+struct\s+OhosPrimaryWebHost/, 'BF-1124: OhosPrimaryWebHost must be a dedicated @Component');
assert.equal(webHostSrc.includes('.javaScriptProxy(this.proxySpec)'), true, 'BF-1124: OhosPrimaryWebHost must pass frozen proxySpec');
assert.equal(webHostSrc.includes("name: 'BfArkHost'"), true, 'BF-1124: OhosPrimaryWebHost must register BfArkHost once');
assert.equal(webHostSrc.includes('.onTouch('), false, 'BF-1121: OhosPrimaryWebHost must NOT steal Stage-2 touches');
assert.equal(webHostSrc.includes('PinchGesture'), false, 'BF-1121: OhosPrimaryWebHost must NOT attach PinchGesture');
assert.equal(webHostSrc.includes('PanGesture'), false, 'BF-1121: OhosPrimaryWebHost must NOT attach PanGesture');

// 2. Native Stage-2 ArkUI Fullscreen + Liquid-Glass HUD + Orientation + Zero top-bar occlusion
assert.equal(indexSrc.includes('isPointInOhosHudGuardZone'), false, 'BF-1121: Index.ets must NOT use hardcoded top-strip guard blocking macOS menu bar');
assert.equal(stageSrc.includes('isPointInOhosHudGuardZone'), false, 'BF-1121: OhosAfarFullscreenStage must use native ArkUI hit-testing, not hardcoded guard strip');
assert.equal(stageSrc.includes('.onTouch((ev: TouchEvent) => { this.dispatchRawTouch(ev); })'), true, 'BF-1121: Stage-2 must have single-entrypoint raw onTouch');
assert.equal(stageSrc.includes('ProgressType.Ring'), true, 'BF-1121: Stage-2 must render native 0.30s..0.90s hold-ring');
assert.equal(stageSrc.includes('Mac 处于安全输入状态'), true, 'BF-1121: Stage-2 must render Afar_C secure-input yellow banner');
assert.equal(hudSrc.includes('.backdropBlur(20)'), true, 'BF-1121: HUD must use native ArkUI .backdropBlur(20) Liquid Glass');
assert.equal(hudSrc.includes('batteryInfo.batterySOC'), true, 'BF-1121: HUD must show live HarmonyOS battery indicator');
assert.equal(hudSrc.includes('buildAudioOverlay()'), true, 'BF-1121: HUD must provide native Speaker + Mic audio overlay');
assert.equal(hudSrc.includes('buildQualityOverlay()'), true, 'BF-1121: HUD must provide native Quality/FPS/Display popover');
assert.equal(hudSrc.includes('buildFloatingShortcutBar()'), true, 'BF-1121: HUD must provide draggable floating shortcut bar');
assert.equal(hudSrc.includes('buildImeAccessoryBar()'), true, 'BF-1121: HUD must provide live IME + keyboard avoidance accessory bar');
assert.equal(unifiedSrc.includes('setPreferredOrientation'), true, 'BF-1121: OhosUnifiedVideoStage must support landscape orientation toggle');
assert.equal(indexSrc.includes('PAUSE_SUSPEND_GRACE_MS'), true, 'BF-1121: Index.ets must use suspend/resume grace window on brief pause');

// 3. CMake + N-API: af_mob_gesture.c link + OH_AudioCodec/OHAudio + dynamic codec + mic uplink + N-API exports
assert.equal(cmakeSrc.includes('af_mob_gesture.c'), true, 'CMakeLists.txt must link read-only shared_c/af_mob_gesture.c');
assert.equal(cmakeSrc.includes('libnative_media_acodec.so'), true, 'CMakeLists.txt must link libnative_media_acodec.so');
assert.equal(cmakeSrc.includes('libohaudio.so'), true, 'CMakeLists.txt must link libohaudio.so');
assert.equal(napiSrc.includes('#include "af_mob_gesture.h"'), true, 'h264_ohos_napi.cpp must include af_mob_gesture.h');
assert.equal(napiSrc.includes('cbs.on_audio_opus = &CbOnAudioOpus;'), true, 'h264_ohos_napi.cpp must register cbs.on_audio_opus');
assert.equal(napiSrc.includes('OH_AVCODEC_MIMETYPE_AUDIO_OPUS'), true, 'h264_ohos_napi.cpp must decode/encode Opus via OH_AudioCodec');
assert.equal(napiSrc.includes('AUDIOSTREAM_LATENCY_MODE_FAST'), true, 'h264_ohos_napi.cpp must configure low-latency OHAudio streams');
assert.equal(napiSrc.includes('OH_AudioCapturer_Start'), true, 'h264_ohos_napi.cpp must wire OH_AudioCapturer mic uplink');
assert.equal(napiSrc.includes('af_mob_push_mic_opus('), true, 'h264_ohos_napi.cpp must call af_mob_push_mic_opus');
assert.equal(napiSrc.includes('const bool is_hevc = (cfg->vps != nullptr && cfg->vps_len > 0);'), true, 'h264_ohos_napi.cpp must detect HEVC vs AVC dynamically from VPS');
assert.equal(napiSrc.includes('afarPushMicOpus') && dtsSrc.includes('afarPushMicOpus'), true, 'afarPushMicOpus must be exported in C++ & index.d.ts');
assert.equal(napiSrc.includes('afarGesturePointerDown') && dtsSrc.includes('afarGesturePointerDown'), true, 'afarGesture* must be exported in C++ & index.d.ts');
assert.ok(napiSrc.split('\n').length <= 1350, `h264_ohos_napi.cpp must stay cleanly <= 1350L (got ${napiSrc.split('\n').length}L)`);
assert.ok(indexSrc.split('\n').length <= 800, `Index.ets must stay <= 800L (got ${indexSrc.split('\n').length}L)`);

// 3b. QA R1230-093049 regressions: P0-1 Audio UAF/Race + Close ordering + atomic IsRunning; P1-2 Mic pcm_accum_ cap & pts_us_ reset
const audioPlayerBlock = napiSrc.slice(
  napiSrc.indexOf('class OhosOpusAudioPlayer'),
  napiSrc.indexOf('class OhosOpusMicCapturer'),
);
const micCapturerBlock = napiSrc.slice(
  napiSrc.indexOf('class OhosOpusMicCapturer'),
  napiSrc.indexOf('// ---- TSFN Payloads'),
);
const closeStart = napiSrc.indexOf('void Close(const char *reason)');
const closeBlock = napiSrc.slice(closeStart, napiSrc.indexOf('bool Suspend()', closeStart));

// P0-1a: FeedOpus / Start / Stop serialized by codec_mu_, holding lock across OH_AudioCodec_PushInputBuffer & StopLocked
assert.equal(audioPlayerBlock.includes('std::mutex codec_mu_;'), true, 'P0-1: OhosOpusAudioPlayer must declare codec_mu_');
const feedBlock = audioPlayerBlock.slice(audioPlayerBlock.indexOf('void FeedOpus('), audioPlayerBlock.indexOf('private:'));
assert.equal(feedBlock.includes('std::lock_guard<std::mutex> codec_lock(codec_mu_);'), true, 'P0-1: FeedOpus must hold codec_mu_ across PushInputBuffer');
assert.ok(
  feedBlock.indexOf('codec_lock(codec_mu_)') < feedBlock.indexOf('OH_AudioCodec_PushInputBuffer(codec_'),
  'P0-1: FeedOpus must acquire codec_mu_ before PushInputBuffer',
);
assert.equal(audioPlayerBlock.includes('StopLocked();'), true, 'P0-1: OhosOpusAudioPlayer Start/Stop must share codec_mu_ via StopLocked()');

// P0-1b: running_=true set ONLY post-start & IsRunning() reads ONLY atomic running_ (zero non-atomic pointer reads)
const playerStartBlock = audioPlayerBlock.slice(audioPlayerBlock.indexOf('bool Start()'), audioPlayerBlock.indexOf('void Stop()'));
assert.ok(
  playerStartBlock.indexOf('OH_AudioRenderer_Start(renderer_)') < playerStartBlock.indexOf('running_.store(true, std::memory_order_release)'),
  'P0-1: OhosOpusAudioPlayer::Start must set running_=true ONLY post-start',
);
assert.equal(
  audioPlayerBlock.includes('bool IsRunning() const { return running_.load(std::memory_order_acquire); }'),
  true,
  'P0-1: OhosOpusAudioPlayer::IsRunning must check ONLY atomic running_',
);
const micStartBlock = micCapturerBlock.slice(micCapturerBlock.indexOf('bool Start('), micCapturerBlock.indexOf('void Stop()'));
assert.ok(
  micStartBlock.indexOf('OH_AudioCapturer_Start(capturer_)') < micStartBlock.indexOf('running_.store(true, std::memory_order_release)'),
  'P0-1: OhosOpusMicCapturer::Start must set running_=true ONLY post-start',
);
assert.equal(
  micCapturerBlock.includes('bool IsRunning() const { return running_.load(std::memory_order_acquire); }'),
  true,
  'P0-1: OhosOpusMicCapturer::IsRunning must check ONLY atomic running_',
);

// P0-1c: Close() stops af_mob_session BEFORE tearing down audio pipelines
assert.ok(
  closeBlock.indexOf('af_mob_session_stop(old') >= 0 &&
    closeBlock.indexOf('SyncAudioPipelines(false, false)') > closeBlock.indexOf('af_mob_session_stop(old'),
  'P0-1: OhosAfarMobEngine::Close must call af_mob_session_stop(old) BEFORE SyncAudioPipelines(false, false)',
);

// P1-2: Mic capturer caps pcm_accum_ at 19200B (200ms @ 48kHz mono s16le) and resets pts_us_ = 0 on Stop
assert.equal(
  napiSrc.includes('constexpr size_t kMicAccumMaxBytes = 48000u * 1u * 2u * 200u / 1000u;'),
  true,
  'P1-2: kMicAccumMaxBytes must cap pcm_accum_ at 19200B (200ms @ 48kHz mono s16le)',
);
assert.equal(micCapturerBlock.includes('kMicAccumMaxBytes'), true, 'P1-2: OnCapturerReadData must bound pcm_accum_ by kMicAccumMaxBytes');
assert.equal(micCapturerBlock.includes('pts_us_ = 0;'), true, 'P1-2: OhosOpusMicCapturer::Stop must reset pts_us_ = 0');

// 3c. BF-1141 regressions: 0-frame black video fix, Stage-1 deterministic Back/Close exit, and 360vp HUD pinned Disconnect
// (1) C++ N-API: BindSurface & Open request IDR + inline cached_csd_ on IDR keyframes + raised input wait timeout
const bindSurfBlock = napiSrc.slice(napiSrc.indexOf('bool BindSurface(uint64_t sid)'), napiSrc.indexOf('void UnbindSurface()'));
assert.equal(bindSurfBlock.includes('ReqIdr()'), true, 'BF-1141: BindSurface must request IDR when surface binds');
assert.equal(napiSrc.includes('if (has_surface) af_mob_req_idr(ns);'), true, 'BF-1141: Open must request IDR if surface already bound');
const cbVidFrameBlock = napiSrc.slice(napiSrc.indexOf('static void CbOnVideoFrame('), napiSrc.indexOf('static void CbOnAudioOpus('));
assert.equal(cbVidFrameBlock.includes('csd_prefix'), true, 'BF-1141: CbOnVideoFrame must prepend cached_csd_ on IDR keyframes for HW decoders');
assert.equal(napiSrc.includes('constexpr int kInputWaitTimeoutMs = 150;'), true, 'BF-1141: kInputWaitTimeoutMs must be >= 150ms');

// (2) Bridge + Index: closeSession('superseded') preserves stage/XComponent;
//     BF-1151: XComponent mounts permanently at zIndex(3) ABOVE OhosPrimaryWebHost zIndex(1) (below preview zIndex(4) & Stage-2 zIndex(6)),
//     gated by stageVideoLive + stageMiniBoundsReady so ArkWeb opaque dark backing NEVER occludes live HEVC pixels!
assert.equal(bridgeSrc.includes("if (reason !== 'superseded')"), true, 'BF-1141: closeSession(superseded) must NOT deactivate XComponent stage or wipe miniRect');
assert.equal(indexSrc.includes('.zIndex(this.stageFullscreen ? 5 : 0)'), false, 'BF-1141: XComponent/backdrop must NOT dynamically toggle zIndex(5<->0)');
assert.equal(indexSrc.includes('.opacity(this.isStageVideoShown() ? 1 : 0).zIndex(3).hitTestBehavior(HitTestMode.None)'), true, 'BF-1151: XComponent must render statically at zIndex(3) above Web zIndex(1) with stageVideoLive/bounds opacity gate');
assert.equal(indexSrc.includes("backgroundColor('#000000').zIndex(2)"), true, 'BF-1151: Stage-2 fullscreen backdrop must sit at zIndex(2) directly beneath zIndex(3) XComponent');
assert.equal(indexSrc.includes('this.afarOpenGen'), true, 'BF-1151: Index.ets must guard remote_desk.open against Back/close cancellation via afarOpenGen');
assert.equal(indexSrc.includes('if (this.videoStage.isAfarFullscreen() && this.stageVideoLive)'), true, 'BF-1151: Back while connecting must close in 1 press instead of stepping down to stuck Stage-1');
assert.equal(indexSrc.includes('window.__bfHostRemoteDeskState'), true, 'BF-1151: Index.ets must push native streaming state via window.__bfHostRemoteDeskState');
assert.equal(napiSrc.includes('if (surface_changed) decoder_.Release();'), true, 'BF-1151: BindSurface must release stale decoder bound to previous surface before rebinding');
assert.equal(napiSrc.includes('decoder_.SetFirstFrameCallback(&CbOnFirstFrame, this);'), true, 'BF-1151: OhosAfarMobEngine must emit AF_MOB_ST_STREAMING on first rendered HEVC frame');
assert.equal(webHostSrc.includes('.backgroundColor(Color.Transparent)'), true, 'BF-1151: OhosPrimaryWebHost must keep Web.backgroundColor(Color.Transparent) permanently');
assert.equal(webHostSrc.includes('@Prop webBgColor'), false, 'BF-1151: OhosPrimaryWebHost must NOT declare @Prop webBgColor');
assert.equal(indexSrc.includes('webBgColor:'), false, 'BF-1151: Index.ets must NOT pass dynamic webBgColor prop into OhosPrimaryWebHost');
assert.equal(webHostSrc.includes('.onRenderExited('), true, 'BF-1151: OhosPrimaryWebHost must wire .onRenderExited() render crash recovery');
assert.equal(webHostSrc.includes('onRenderExitedCb:'), true, 'BF-1151: OhosPrimaryWebHost must expose onRenderExitedCb');
assert.equal(indexSrc.includes('onRenderExitedCb:'), true, 'BF-1151: Index.ets must handle onRenderExitedCb');
assert.equal(indexSrc.includes('handleWebRenderExited'), true, 'BF-1151: Index.ets must define handleWebRenderExited with cooldown reload');
assert.equal(indexSrc.includes('.visibility(this.stageFullscreen ? Visibility.Hidden : Visibility.Visible)'), true, 'BF-1141: Stage-2 hides primary WebHost wrapper without unmounting BfArkHost');

// (3) Stage-1 Back & Close (BF-1141 + BF-1151): direct runJavaScript notify BEFORE closeRemoteDeskSession + 120ms follow-up guard
const onBackStart = indexSrc.indexOf('onBackPress(): boolean');
const onBackBlock = indexSrc.slice(onBackStart, indexSrc.indexOf('private refreshCachedViewportMetrics', onBackStart));
const stage1Branch = onBackBlock.slice(
  onBackBlock.indexOf('if (this.videoStage.isAfarActive()'),
  onBackBlock.indexOf('this.primaryController.runJavaScript(buildOhosSystemBackJs())'),
);
const idxNotifyImmediate = stage1Branch.indexOf("notifyRemoteDeskClosed('user_close', true)");
const idxCloseSess = stage1Branch.indexOf("closeRemoteDeskSession('user_close')");
assert.ok(idxNotifyImmediate >= 0, 'BF-1151: Stage-1 Back must call immediate notifyRemoteDeskClosed(user_close, true)');
assert.ok(idxCloseSess > idxNotifyImmediate, 'BF-1151: Stage-1 Back must notify WebView BEFORE closeRemoteDeskSession');
assert.equal(stage1Branch.includes('120'), true, 'BF-1151: Stage-1 Back must schedule 120ms follow-up runPrimaryJs guard');
assert.equal(stage1Branch.includes('buildOhosSystemBackJs'), false, 'BF-1141: Stage-1 Back must NOT defer to buildOhosSystemBackJs preventDefault');
const notifyBlock = indexSrc.slice(indexSrc.indexOf('private notifyRemoteDeskClosed('), indexSrc.indexOf('private handleWebRenderExited('));
assert.equal(notifyBlock.includes('this.primaryController.runJavaScript(js)'), true, 'BF-1151: immediate notifyRemoteDeskClosed must call direct primaryController.runJavaScript');
const closeSessBlock = indexSrc.slice(indexSrc.indexOf('private async closeRemoteDeskSession('), indexSrc.indexOf('private armNativeSplashFailSafe('));
assert.ok(
  closeSessBlock.indexOf('this.stageVisible = false;') < closeSessBlock.indexOf('await this.remoteDeskBridge?.closeSession('),
  'BF-1141: closeRemoteDeskSession must hide stageVisible immediately before awaiting native close',
);

// (3b) BF-1151: bf_mobile_host_shim.js bounded 4000ms timeout on remote_desk.close / remote_desk.release_all
const shimSrc = fs.readFileSync(path.resolve(entryRoot, '../../bridge/bf_mobile_host_shim.js'), 'utf8');
assert.equal(shimSrc.includes("method === 'remote_desk.close' || method === 'remote_desk.release_all'"), true, 'BF-1151: shim must guard remote_desk.close/release_all with bounded timeout');
assert.equal(shimSrc.includes('4000'), true, 'BF-1151: shim remote_desk close/release_all timeout must be 4000ms');
{
  const timers = [];
  const shimSandbox = {
    window: null,
    console,
    Object, Array, String, Number, Boolean, Date, Math, Error, Promise, JSON,
    setTimeout: (fn, ms) => { const id = timers.length + 1; timers.push({ id, fn, ms, cleared: false }); return id; },
    clearTimeout: (id) => { const t = timers.find((x) => x.id === id); if (t) t.cleared = true; },
    BfArkHost: { postMessage: () => {} },
    __BF_MOBILE_BOOT_CONFIG__: { hostPlatform: 'harmonyos', formFactor: 'phone' },
  };
  shimSandbox.window = shimSandbox;
  vm.runInNewContext(shimSrc, shimSandbox);
  const closePromise = shimSandbox.bfHost.nativeRemoteDesk.closeSession('user_close');
  const releasePromise = shimSandbox.bfHost.nativeRemoteDesk.sendReleaseAll();
  assert.equal(timers.filter((t) => t.ms === 4000 && !t.cleared).length, 2, 'BF-1151: shim must arm 4000ms timers for close & release_all');
  for (const t of timers) { if (!t.cleared) t.fn(); }
  const [closeRes, releaseRes] = await Promise.all([closePromise, releasePromise]);
  assert.equal(closeRes.ok, false, 'BF-1151: stalled remote_desk.close must settle cleanly on 4s timeout');
  assert.match(String(closeRes.error ?? ''), /timeout/i);
  assert.equal(releaseRes.ok, false, 'BF-1151: stalled remote_desk.release_all must settle cleanly on 4s timeout');
}

// (4) 360vp Portrait HUD: Disconnect pinned OUTSIDE horizontal Scroll right next to collapse '—' with padding(0)
const expandedHudBlock = hudSrc.slice(hudSrc.indexOf("this.buildCapsuleBtn(this.useChineseUI ? '软键盘'"), hudSrc.indexOf('if (this.expanded && this.activeOverlay'));
assert.ok(
  expandedHudBlock.indexOf('.layoutWeight(1)') < expandedHudBlock.indexOf("this.useChineseUI ? '断开' : 'Exit'"),
  'BF-1141: Disconnect/Exit button must be pinned OUTSIDE horizontal Scroll on 360vp portrait HUD',
);
assert.equal(expandedHudBlock.includes("Button('—').width(26).height(26).padding(0)"), true, 'BF-1141: Collapse button must set padding(0) so glyph is never clipped');

// 4. Runtime VM behavioral tests on OhosRemoteDeskBridge (host_os defaults, hybrid transportMode, relayTx, chords, gesture, suspend/resume)
const stripped = stripTypeScriptTypes(bridgeSrc, { mode: 'transform' })
  .replace(/^\s*import\b[^;]+;?\s*$/gm, '')
  .replace(/\bexport\s+(?=(?:const|let|var|class|function)\b)/g, '');

const events = [];
let openedTicket = null;
let openedCbs = null;
const mockNapi = {
  afarBindSurface: () => true,
  afarUnbindSurface: () => {},
  afarOpen: (t, cbs) => { openedTicket = t; openedCbs = cbs; return { ok: true, code: 0 }; },
  afarClose: (r) => { events.push(['close', r]); },
  afarSuspend: () => { events.push(['suspend']); return true; },
  afarResume: () => { events.push(['resume']); return true; },
  afarSetInputMode: () => true,
  afarSetAudio: () => true,
  afarPushKey: (hid, down) => { events.push(['key', hid, down]); return true; },
  afarReleaseAll: () => { events.push(['release_all']); return true; },
  afarReqIdr: () => { events.push(['req_idr']); return true; },
  afarFeedRelay: (ch, data) => { events.push(['feed_relay', ch, data.byteLength]); return true; },
  afarGestureSetMode: (m) => { events.push(['g_mode', m]); return true; },
  afarGestureSetViewport: (w, h) => { events.push(['g_vp', w, h]); return true; },
  afarGesturePointerDown: (p, x, y, nx, ny) => { events.push(['g_down', p, x, y, nx, ny]); return true; },
  afarGesturePointerMove: (p) => { events.push(['g_move', p]); return true; },
  afarGesturePointerUp: (p) => { events.push(['g_up', p]); return true; },
  afarGesturePointerCancel: (p) => { events.push(['g_cancel', p]); return true; },
  afarGestureCancelAll: () => { events.push(['g_cancel_all']); return true; },
  afarGestureTick: () => false,
};

const sandbox = {
  util: { Base64Helper: class { decodeSync(b64) { return new Uint8Array(Buffer.from(b64, 'base64')); } } },
  h264Napi: mockNapi,
  setInterval: () => 1,
  clearInterval: () => {},
  Uint8Array, Array, Number, String, Boolean, Date, Math, RegExp, Object, Promise,
  out: null,
};
vm.runInNewContext(`${stripped}\nout = { OhosRemoteDeskBridge, resolveOhosIsMacHost, resolveOhosDefaultTouchMode };`, sandbox);
const { OhosRemoteDeskBridge, resolveOhosIsMacHost, resolveOhosDefaultTouchMode } = sandbox.out;

assert.equal(resolveOhosIsMacHost('darwin'), true);
assert.equal(resolveOhosIsMacHost('macOS'), true);
assert.equal(resolveOhosIsMacHost('windows'), false);
assert.equal(resolveOhosDefaultTouchMode(true, null), 'direct_mouse');
assert.equal(resolveOhosDefaultTouchMode(false, null), 'native_touch');
assert.equal(resolveOhosDefaultTouchMode(true, true), 'native_touch');

const arb = { async acquireAfarAudio() {}, release() {} };
const bridge = new OhosRemoteDeskBridge(arb, async () => {});
const relayTxLog = [];
const holdLog = [];
const hapticLog = [];
bridge.setUiHooks({
  onRelayTx: (ch, fl, d) => relayTxLog.push([ch, fl, d.byteLength]),
  onHoldRing: (ph, x, y, pr) => holdLog.push([ph, x, y, pr]),
  onHaptic: (st) => hapticLog.push(st),
});

// Open Mac host with transportMode='hybrid' (even without explicit hybridRelay bool)
const rMac = await bridge.openSession({
  sessionId: '0123456789abcdef',
  masterKeyB64: Buffer.alloc(32, 0xaa).toString('base64'),
  ticketTtlMs: 30000,
  hostOs: 'darwin',
  transportMode: 'hybrid',
  hostAddrs: [],
  videoPort: 0,
  inputPort: 0,
  audioPort: 45102,
  audioDown: true,
  audioUpAvailable: true,
}, () => {}, () => {});
assert.equal(rMac.ok, true, `Mac hybrid open failed: ${rMac.error}`);
assert.equal(openedTicket.hybridRelay, true, 'transportMode=hybrid must enable native hybridRelay');
assert.equal(openedTicket.isMacHost, true);
assert.equal(openedTicket.touchMode, 0, 'Mac host must default to direct_mouse (0)');
assert.equal(bridge.getAudioUpAvailable(), true);

// Relay TX & RX
openedCbs.onRelayTx(2, 1, new Uint8Array([1, 2, 3, 4]));
assert.deepEqual(relayTxLog, [[2, 1, 4]], 'onRelayTx must forward datagrams cleanly');
assert.equal(bridge.handleInputMethod('remote_desk.feed_relay', { ch: 1, datagramB64: Buffer.from([9, 8, 7]).toString('base64') }), true);

// Hold ring + haptic + gesture forwarding
openedCbs.onHoldRing(2, 120, 240, 1.0);
openedCbs.onHaptic(1);
assert.deepEqual(holdLog, [[2, 120, 240, 1.0]]);
assert.deepEqual(hapticLog, [1]);
assert.equal(bridge.feedGestureTouch(0, 0, 0.5, 0.5, 195, 422, 1000), true);

// Shortcut chords & string push_key
events.length = 0;
assert.equal(bridge.handleInputMethod('remote_desk.push_key', { keys: 'Cmd+C' }), true);
assert.deepEqual(events, [['key', 0xe3, true], ['key', 0x06, true], ['key', 0x06, false], ['key', 0xe3, false]]);

// Suspend / Resume lifecycle
events.length = 0;
assert.equal(bridge.suspend(), true);
assert.equal(bridge.isSuspended(), true);
assert.equal(bridge.resume(), true);
assert.equal(bridge.isSuspended(), false);
assert.ok(events.some((e) => e[0] === 'suspend') && events.some((e) => e[0] === 'resume'));

// Real audioActive from native metrics (never falsely reporting true when native audio failed!)
let lastMetrics = null;
const bWin = new OhosRemoteDeskBridge(arb, async () => {});
const rWin = await bWin.openSession({
  sessionId: 'fedcba9876543210',
  masterKeyB64: Buffer.alloc(32, 0xbb).toString('base64'),
  ticketTtlMs: 30000,
  hostOs: 'windows',
  hostAddrs: ['192.168.50.7'],
  videoPort: 45100,
  inputPort: 45101,
  audioPort: 45102,
  audioDown: true,
}, (m) => { lastMetrics = m; }, () => {});
assert.equal(rWin.ok, true);
assert.equal(openedTicket.isMacHost, false);
assert.equal(openedTicket.touchMode, 1, 'Windows host must default to native_touch (1)');
openedCbs.onMetrics({ fps: 60, rttMs: 7, lossPermille: 0, vidFramesOk: 10, audioDownActive: false, audioUpActive: false });
assert.equal(lastMetrics.audioActive, false, 'Metrics must report REAL native audioActive=false when audio pipeline is stopped');
openedCbs.onMetrics({ fps: 60, rttMs: 7, lossPermille: 0, vidFramesOk: 20, audioDownActive: true, audioUpActive: false });
assert.equal(lastMetrics.audioActive, true, 'Metrics must report audioActive=true when OH_AudioRenderer is running');

await bridge.closeSession('done');
await bWin.closeSession('done');

// BF-1141 runtime regression: openSession('superseded') MUST preserve active stage/XComponent & bindSurfaceId triggers reqIdr
let stageDeactivateCalls = 0;
let stageActivateCalls = 0;
const mockStage = {
  getSurfaceId: () => '998877',
  setVideoSize: () => {},
  activate: () => { stageActivateCalls += 1; },
  deactivate: () => { stageDeactivateCalls += 1; },
  setPresentationMode: () => {},
};
const bStage = new OhosRemoteDeskBridge(arb, async () => {}, mockStage);
events.length = 0;
const rStage = await bStage.openSession({
  sessionId: '0123456789abcdef',
  masterKeyB64: Buffer.alloc(32, 0xcc).toString('base64'),
  ticketTtlMs: 30000,
  hostOs: 'darwin',
  hostAddrs: ['192.168.50.7'],
  videoPort: 45100,
  inputPort: 45101,
  audioPort: 45102,
  audioDown: true,
}, () => {}, () => {});
assert.equal(rStage.ok, true);
assert.equal(stageDeactivateCalls, 0, 'BF-1141: openSession must NOT call stage.deactivate during internal supersede');
assert.equal(stageActivateCalls, 1, 'BF-1141: openSession must activate stage once');
bStage.bindSurfaceId('998877');
assert.ok(events.some((e) => e[0] === 'req_idr'), 'BF-1141: bindSurfaceId on active session must request IDR');
await bStage.closeSession('user_close');
assert.equal(stageDeactivateCalls, 1, 'BF-1141: explicit user_close MUST deactivate stage');

// BF-1151 runtime regression: AF_MOB_ST_STREAMING & first metrics push onState('streaming') once + reset cleanly on close
const statePushLog = [];
const bState = new OhosRemoteDeskBridge(arb, async () => {}, mockStage);
bState.setUiHooks({ onState: (st, reason) => statePushLog.push([st, reason ?? '']) });
const rState = await bState.openSession({
  sessionId: '0123456789abcdef',
  masterKeyB64: Buffer.alloc(32, 0xdd).toString('base64'),
  ticketTtlMs: 30000,
  hostOs: 'darwin',
  hostAddrs: ['192.168.50.7'],
  videoPort: 45100,
  inputPort: 45101,
  audioPort: 45102,
  audioDown: true,
}, () => {}, () => {});
assert.equal(rState.ok, true);
assert.equal(bState.isHandshakeCompleted(), false);
openedCbs.onState(2, 0, 'first_frame');
assert.equal(bState.isHandshakeCompleted(), true);
assert.deepEqual(statePushLog, [['streaming', 'first_frame']], 'BF-1151: AF_MOB_ST_STREAMING must immediately push streaming state to UI hooks');
openedCbs.onMetrics({ fps: 60, rttMs: 5, lossPermille: 0, vidFramesOk: 12, audioDownActive: true, audioUpActive: false });
assert.equal(statePushLog.length, 1, 'BF-1151: streaming state notification must be idempotent per session');
await bState.closeSession('user_close');
assert.equal(bState.isHandshakeCompleted(), false);

// 5. BF-1197 regressions: one-shot streamingPushedToWeb (no update_bounds IPC loop), typed OhosRemoteOpenPayload, generation-guarded Back fail-safe, and sticky shim onState replay
assert.equal(indexSrc.includes('interface OhosRemoteOpenPayload'), true, 'BF-1197: Index.ets must declare typed OhosRemoteOpenPayload (ArkTS strict)');
assert.equal(indexSrc.includes('private streamingPushedToWeb: boolean = false;'), true, 'BF-1197: Index.ets must track streamingPushedToWeb one-shot flag');
const updateBoundsBlock = indexSrc.slice(indexSrc.indexOf("case 'remote_desk.update_bounds':"), indexSrc.indexOf("case 'remote_desk.set_presentation_mode':"));
assert.equal(updateBoundsBlock.includes('this.stageVideoLive && !this.streamingPushedToWeb'), true, 'BF-1197: update_bounds must NOT blindly echo streaming on every call (prevents IPC storm)');
const openCaseBlock = indexSrc.slice(indexSrc.indexOf("case 'remote_desk.open':"), indexSrc.indexOf("case 'remote_desk.update_bounds':"));
assert.equal(openCaseBlock.includes('if (this.backCloseFailSafeTimer >= 0)'), true, 'BF-1197: remote_desk.open must cancel stale backCloseFailSafeTimer');
assert.equal(openCaseBlock.includes('if (myOpenGen !== this.afarOpenGen || !this.videoStage.isAfarActive()) return;'), true, 'BF-1197: onMetrics callback must guard against stale afarOpenGen');
assert.equal(onBackBlock.includes('this.videoStage.isAfarActive() || this.remoteDeskBridge?.isActive()'), true, 'BF-1197: onBackPress must catch active remoteDeskBridge even before stage activates');
assert.equal(onBackBlock.includes('this.afarOpenGen === closedGen'), true, 'BF-1197: 120ms Back fail-safe must guard against killing a reopened session');
{
  const shimSandbox2 = {
    window: null, console, Object, Array, String, Number, Boolean, Date, Math, Error, Promise, JSON,
    setTimeout: () => 1, clearTimeout: () => {},
    BfArkHost: { postMessage: () => {} },
    __BF_MOBILE_BOOT__: { hostPlatform: 'harmonyos', formFactor: 'phone' },
  };
  shimSandbox2.window = shimSandbox2;
  vm.runInNewContext(shimSrc, shimSandbox2);
  // Early streaming before onState listener attaches -> replayed immediately on subscribe
  shimSandbox2.__bfHostRemoteDeskState({ state: 'streaming', reason: 'first_frame' });
  const seenStates = [];
  const unsub = shimSandbox2.bfHost.nativeRemoteDesk.onState((s) => seenStates.push(s.state));
  assert.deepEqual(seenStates, ['streaming'], 'BF-1197: shim onState must sticky-replay early streaming emitted before listener attached');
  unsub();
  // Exit clears sticky state so stale streaming NEVER leaks into next session
  shimSandbox2.__bfHostRemoteDeskExit({ reason: 'user_close' });
  const seenAfterExit = [];
  const unsub2 = shimSandbox2.bfHost.nativeRemoteDesk.onState((s) => seenAfterExit.push(s.state));
  assert.deepEqual(seenAfterExit, [], 'BF-1197: __bfHostRemoteDeskExit must clear sticky lastRemoteDeskState');
  unsub2();
}

console.log('[PASS] ohos_bf1124_and_afar_stage_test: BF-1124 Web proxy isolation + Stage-2 native HUD + OHAudio/Opus + af_mob_gesture + relay + suspend/resume + BF-1141/BF-1151/BF-1197 video/handshake/back/sticky-state/360vp HUD');

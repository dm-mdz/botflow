import { common, Configuration, ConfigurationConstant, EnvironmentCallback } from '@kit.AbilityKit';
import { window } from '@kit.ArkUI';
import { webview } from '@kit.ArkWeb';
import { util } from '@kit.ArkTS';
import { OhosMemoryPressureLevel, OhosShellRuntimeHub, OhosViewportMetricsPayload } from '../entryability/BotFlowAbility';
import { OhosAudioArbitrator } from '../bridges/OhosAudioArbitrator';
import { OhosSecureStorageBridge } from '../bridges/OhosSecureStorageBridge';
import { OhosQrScannerBridge } from '../bridges/OhosQrScannerBridge';
import { OhosNetworkTypeBridge } from '../bridges/OhosNetworkTypeBridge';
import { OhosH264SurfaceBridge } from '../bridges/OhosH264SurfaceBridge';
import { HttpProxyResult, OhosNetBridge } from '../bridges/OhosNetBridge';
import { OhosMicBridge, OhosMicChunk } from '../bridges/OhosMicBridge';
import { OhosAsrEvent, OhosSpeechBridge } from '../bridges/OhosSpeechBridge';
import { OhosOrientationMode, OhosRemoteDeskBridge, OhosRemoteDeskFatal, OhosRemoteDeskMetrics, OhosTouchMode } from '../bridges/OhosRemoteDeskBridge';
import { OhosSystemBridge } from '../bridges/OhosSystemBridge';
import { formatOhosError } from '../bridges/OhosErrorFormat';
import { OhosStageRect, OhosUnifiedVideoStage, OhosVideoStageKind, OhosVideoStageSnapshot } from '../bridges/OhosUnifiedVideoStage';
import { BfArkHostProxy, buildOhosBootPayloadJson, buildOhosDocumentStartScript, buildOhosKeyboardInsetJs, buildOhosPushViewportMetricsJs, guessOhosMimeType, makeOkPayload as okPayload, normalizePreviewPresentation as normalizePresentation, OhosOkPayload, OhosPreviewIsolationPayload as PreviewIsolationPayload, OhosPreviewMountGate, OhosPreviewOpenResult as PreviewOpenResult } from '../bridges/OhosBootPayload';
import { buildOhosLifecycleJs, buildOhosSystemBackJs, computeOhosViewportMetricsSnapshot, normalizeOhosThemePref, OhosThemePreference, resolveOhosIsDark, resolveOhosWebDarkMode, verifyOhosPreviewIsolation } from '../bridges/OhosWebHostHelpers';
import { OhosPrimaryWebHost } from '../bridges/OhosPrimaryWebHost';
import { cloneOhosAfarStageUiState, createDefaultOhosAfarStageUiState, createOhosAfarStageCallbacks, OhosAfarFullscreenStage, OhosAfarStageCallbacks, OhosAfarStageUiState } from '../bridges/OhosAfarFullscreenStage';

const APP_ORIGIN: string = 'http://appassets.botflow.local';
const APP_PREFIX: string = `${APP_ORIGIN}/desktop_ui/`;
const PAUSE_SUSPEND_GRACE_MS: number = 15000;
const OHOS_MOBILE_CSP_BASE: string =
  "default-src 'self' http://appassets.botflow.local http://appassets.androidplatform.net botflow:; " +
  "script-src 'self' http://appassets.botflow.local; worker-src 'self' http://appassets.botflow.local http://appassets.androidplatform.net blob:; style-src 'self' http://appassets.botflow.local 'unsafe-inline'; " +
  "img-src 'self' http://appassets.botflow.local http://appassets.androidplatform.net botflow: data: blob: http: https:; " +
  "media-src 'self' http://appassets.botflow.local http://appassets.androidplatform.net botflow: data: blob: http: https:; " +
  "connect-src 'self' http://appassets.botflow.local http://appassets.androidplatform.net botflow: http: https: ws: wss:; " +
  "frame-src 'self' bfplugin: http: https:; font-src 'self' http://appassets.botflow.local http://appassets.androidplatform.net botflow: data:; " +
  "object-src 'none'; base-uri 'self';";
const OHOS_META_CSP_RE: RegExp = /<meta\s+http-equiv\s*=\s*["']Content-Security-Policy["'][^>]*>/i;

export function buildOhosMobileCsp(allowInlineScript: boolean): string {
  return allowInlineScript
    ? OHOS_MOBILE_CSP_BASE.replace("script-src 'self' http://appassets.botflow.local;", "script-src 'self' http://appassets.botflow.local 'unsafe-inline';")
    : OHOS_MOBILE_CSP_BASE;
}

export function rewriteOhosHtmlForMobileCsp(html: string, allowInlineScript: boolean): string {
  let out = html.replace(OHOS_META_CSP_RE, `<meta http-equiv="Content-Security-Policy" content="${buildOhosMobileCsp(allowInlineScript)}" />`);
  if (!out.toLowerCase().includes('viewport-fit=cover')) {
    out = out.replace('width=device-width, initial-scale=1.0', 'width=device-width, initial-scale=1.0, viewport-fit=cover');
  }
  return out;
}

export function resolveOhosDesktopUiRelPath(url: string): string | null {
  if (!url.startsWith(APP_PREFIX)) return null;
  const raw = url.substring(APP_PREFIX.length).split('?')[0].split('#')[0];
  for (let i = 0; i < raw.length; i += 1) {
    const code = raw.charCodeAt(i);
    if (code < 0x20 || code === 0x7f || raw[i] === '\\') return null;
  }
  const rel = raw.length === 0 || raw.endsWith('/') ? `${raw}index.html` : raw;
  if (rel.includes('..')) return null;
  const parts = rel.split('/');
  for (let i = 0; i < parts.length; i += 1) {
    if (parts[i].length === 0 || parts[i] === '.' || parts[i] === '..') return null;
  }
  return rel;
}

interface OhosNetworkTypePayload { ok: boolean; networkType: string; }
interface OhosLifecycleStatePayload { ok: boolean; state: string; }
interface OhosPresentationPayload { ok: boolean; presentation: string; error?: string; }
interface OhosRemoteOpenPayload { ok: boolean; state: string; }
interface OkPayload extends OhosOkPayload {}

@Entry
@Component
struct Index {
  private primaryController: webview.WebviewController = new webview.WebviewController();
  private previewController: webview.WebviewController = new webview.WebviewController();
  private unifiedXController: XComponentController = new XComponentController();

  private audioArbitrator: OhosAudioArbitrator = new OhosAudioArbitrator();
  private videoStage: OhosUnifiedVideoStage = new OhosUnifiedVideoStage();
  private secureStorage: OhosSecureStorageBridge | null = null;
  private qrBridge: OhosQrScannerBridge | null = null;
  private netTypeBridge: OhosNetworkTypeBridge = new OhosNetworkTypeBridge();
  private h264Bridge: OhosH264SurfaceBridge = new OhosH264SurfaceBridge();
  private netBridge: OhosNetBridge | null = null;
  private micBridge: OhosMicBridge | null = null;
  private speechBridge: OhosSpeechBridge | null = null;
  private remoteDeskBridge: OhosRemoteDeskBridge | null = null;
  private sysBridge: OhosSystemBridge | null = null;
  private arkProxy: BfArkHostProxy = new BfArkHostProxy((raw: string) => {
    setTimeout(() => { this.onBridgeMessage(raw); }, 0);
  });

  @State private stageVisible: boolean = false;
  @State private stageFullscreen: boolean = false;
  @State private stageVideoLive: boolean = false;
  @State private stageMiniBoundsReady: boolean = false;
  @State private stageX: number = 0; @State private stageY: number = 0;
  @State private stageW: number = 388; @State private stageH: number = 218;
  @State private stageUi: OhosAfarStageUiState = createDefaultOhosAfarStageUiState();

  @State private splashVisible: boolean = true; @State private splashOpacity: number = 1.0;
  @State private bootHydrated: boolean = false; @State private previewOpen: boolean = false;
  @State private previewPresentation: string = 'sheet'; @State private previewUrl: string = ''; @State private previewTitle: string = '';
  @State private shimScript: string = ''; @State private webDarkMode: WebDarkMode = WebDarkMode.Auto; @State private rootBgColor: string = '#0D0D0D';

  private splashDismissed: boolean = false;
  private splashFailSafeTimer: number = -1; private backCloseFailSafeTimer: number = -1;
  private afarOpenGen: number = 0; private streamingPushedToWeb: boolean = false; private lastRenderExitReloadMs: number = 0;
  private pauseGraceTimer: number = -1; private toastTimer: number = -1; private capsuleTimer: number = -1;
  private pageDisappeared: boolean = false;
  private themePref: OhosThemePreference = 'system';
  private envCallbackId: number = -1;
  private bootPayloadJson: string = '{"hostPlatform":"harmonyos","formFactor":"phone"}';
  private rawShimJs: string = '';
  private latestViewportMetrics: OhosViewportMetricsPayload | null = null;
  private previewMounted: boolean = false;
  private previewMountGate: OhosPreviewMountGate = new OhosPreviewMountGate();
  private lastRejectedScheme: string = '';
  private currentLifecycleState: 'inactive' | 'paused' | 'resumed' = 'resumed';
  private base64Helper: util.Base64Helper = new util.Base64Helper();
  private stageCallbacks: OhosAfarStageCallbacks | null = null;

  private isStageVideoShown(): boolean { return this.stageFullscreen || (this.stageVideoLive && this.stageMiniBoundsReady); }
  private patchStageUi(mutator: (u: OhosAfarStageUiState) => void): void {
    const next = cloneOhosAfarStageUiState(this.stageUi); mutator(next); this.stageUi = next;
  }

  aboutToAppear(): void {
    const ctx = getContext(this) as common.UIAbilityContext;
    this.syncThemeColorsFromColorMode(ctx.config?.colorMode);
    this.secureStorage = new OhosSecureStorageBridge(ctx);
    this.qrBridge = new OhosQrScannerBridge(ctx);
    this.netBridge = new OhosNetBridge(this.secureStorage);
    this.micBridge = new OhosMicBridge(ctx);
    this.speechBridge = new OhosSpeechBridge(ctx);
    this.h264Bridge = new OhosH264SurfaceBridge(this.videoStage);
    this.remoteDeskBridge = new OhosRemoteDeskBridge(this.audioArbitrator, async () => { await this.micBridge?.stopCapture(); }, this.videoStage);
    this.stageCallbacks = createOhosAfarStageCallbacks({
      getUi: () => this.stageUi,
      patchUi: (m) => { this.patchStageUi(m); },
      getBridge: () => this.remoteDeskBridge,
      setKeyboardShiftVp: (s: number) => { this.videoStage.setKeyboardShiftVp(s); },
      dismissCapsule: () => { this.dismissSelectionCapsule(); },
      triggerHaptic: (st: string) => { this.sysBridge?.triggerHaptic(st); },
      showToast: (txt: string) => { this.showToast(txt); },
      onTouchModeToast: (m: OhosTouchMode) => {
        const zh = this.stageUi.useChineseUI;
        this.showToast(m === 'trackpad' ? (zh ? '已切换触控板模式' : 'Trackpad mode')
          : (m === 'native_touch' ? (zh ? '已切换原生触控' : 'Native touch mode') : (zh ? '已切换直触鼠标' : 'Direct mouse mode')));
      },
      onOrientationApplied: (next: OhosOrientationMode) => {
        void this.videoStage.applyOrientationMode(OhosShellRuntimeHub.instance.mainWindow, next);
        this.showToast(next === 'landscape' ? (this.stageUi.useChineseUI ? '已切换横屏' : 'Landscape') : (this.stageUi.useChineseUI ? '已恢复自动旋转' : 'Auto rotate'));
      },
      exitToMini: () => {
        this.remoteDeskBridge?.setPresentationMode('mini_centered');
        void this.videoStage.applyImmersiveWindowState(OhosShellRuntimeHub.instance.mainWindow, false).then(() => { this.refreshCachedViewportMetrics(); this.pushViewportMetrics(); });
        this.runPrimaryJs("window.__bfHostRemoteDeskPresentation ? window.__bfHostRemoteDeskPresentation({mode:'mini_centered'}) : window.dispatchEvent(new CustomEvent('bf-remote-desk-presentation',{detail:{presentation:'mini_centered'}}));");
      },
      disconnect: () => { this.notifyRemoteDeskClosed('user_close', true); void this.closeRemoteDeskSession('user_close'); },
      emitDisplaySet: (displayId: number, maxW: number, maxH: number, fps: number) => {
        const req = JSON.stringify({ displayId: displayId, maxWidth: maxW, maxHeight: maxH, fps: fps });
        this.runPrimaryJs(`window.__bfHostRemoteDeskDisplaySet ? window.__bfHostRemoteDeskDisplaySet(${req}) : window.dispatchEvent(new CustomEvent('bf-remote-desk-display-set',{detail:${req}}));`);
      },
    });
    this.remoteDeskBridge.setUiHooks({
      onState: (st: string, reason?: string) => {
        if (!this.videoStage.isAfarActive()) return;
        if (st === 'streaming') { this.stageVideoLive = true; this.streamingPushedToWeb = true; }
        this.runPrimaryJs(`window.__bfHostRemoteDeskState && window.__bfHostRemoteDeskState(${JSON.stringify(reason ? { state: st, reason: reason } : { state: st })});`);
      },
      onVideoSize: (w: number, h: number) => { this.videoStage.setVideoSize(w, h); },
      onSecInput: (secActive: boolean) => {
        this.patchStageUi((u) => { u.secInputActive = secActive; });
        this.runPrimaryJs(`window.__bfHostRemoteDeskSecInput && window.__bfHostRemoteDeskSecInput(${JSON.stringify({ active: secActive })});`);
      },
      onRelayTx: (ch: number, flags: number, datagram: Uint8Array) => {
        try { this.runPrimaryJs(`window.dispatchEvent(new CustomEvent('bf-remote-desk-relay-tx',{detail:${JSON.stringify({ ch: ch, flags: flags, datagramB64: this.base64Helper.encodeToStringSync(datagram) })}}));`); } catch (_err) {}
      },
      onHoldRing: (phase: number, xPt: number, yPt: number, progress: number) => {
        this.patchStageUi((u) => { u.holdRingVisible = phase !== 0; u.holdRingX = xPt; u.holdRingY = yPt; u.holdRingProgress = phase === 0 ? 0 : progress; });
        if (phase === 2) this.showSelectionCapsule(xPt, yPt);
      },
      onHaptic: (style: number) => { this.sysBridge?.triggerHaptic(style === 1 ? 'medium' : (style === 2 ? 'selection' : 'light')); },
      onCursorMoved: (nx: number, ny: number) => { this.patchStageUi((u) => { u.cursorVisible = u.touchMode === 'trackpad'; u.cursorNx = nx; u.cursorNy = ny; }); },
    });
    this.videoStage.setHooks(
      () => { this.h264Bridge.detach(); },
      () => { void this.remoteDeskBridge?.closeSession('evicted_by_h264'); },
      (kind: OhosVideoStageKind, sid: string) => { if (kind === 'afar') this.remoteDeskBridge?.bindSurfaceId(sid); else if (kind === 'h264') this.h264Bridge.bindSurfaceId(sid); },
      (kind: OhosVideoStageKind) => { if (kind === 'afar') this.remoteDeskBridge?.unbindSurfaceId(); else if (kind === 'h264') this.h264Bridge.unbindSurfaceId(); },
      (snap: OhosVideoStageSnapshot) => { this.applyVideoStageSnapshot(snap); },
    );
    this.sysBridge = new OhosSystemBridge(ctx, this.netBridge, this.secureStorage);
    this.netTypeBridge.startMonitoring((netType: string) => {
      this.runPrimaryJs(`window.__bfHostNetworkType && window.__bfHostNetworkType(${JSON.stringify(netType)});`);
    });
    const hub = OhosShellRuntimeHub.instance;
    if (hub.mainWindow !== null) this.sysBridge.setMainWindow(hub.mainWindow);
    hub.onViewportMetrics = (payload: OhosViewportMetricsPayload) => {
      this.latestViewportMetrics = payload;
      this.syncViewportState(payload);
      this.pushViewportMetrics();
    };
    hub.onKeyboardHeightChange = (kbVp: number) => {
      if (this.stageFullscreen && this.stageUi.imeVisible && kbVp > 0 && this.stageUi.kbShifted) {
        this.videoStage.setKeyboardShiftVp(Math.round(kbVp * 0.55));
      } else if (kbVp <= 0 && !this.stageUi.kbShifted) {
        this.videoStage.setKeyboardShiftVp(0);
      }
      this.pushKeyboardInset(kbVp);
    };
    hub.onNotificationTap = (payload) => { this.runPrimaryJs(`window.__bfHostNotificationTap && window.__bfHostNotificationTap(${JSON.stringify(payload)});`); };
    hub.onMemoryPressure = (level: OhosMemoryPressureLevel) => { this.runPrimaryJs(`window.__bfHostMemoryPressure && window.__bfHostMemoryPressure(${JSON.stringify(level)});`); };
    hub.onLifecycleState = (state: 'inactive' | 'paused' | 'resumed') => { this.handleLifecycleState(state); };
    try {
      const rawBytes = ctx.resourceManager.getRawFileContentSync('desktop_ui/bf_mobile_host_shim.js');
      this.rawShimJs = util.TextDecoder.create('utf-8').decodeToString(rawBytes);
    } catch (_err) { this.rawShimJs = ''; }
    this.shimScript = buildOhosDocumentStartScript(this.bootPayloadJson, this.rawShimJs);
    this.registerEnvironmentColorModeObserver(ctx);
    void this.applyThemeState(ctx.config?.colorMode);
    this.armNativeSplashFailSafe();
    void this.hydrateBootPayload();
  }

  private handleLifecycleState(state: 'inactive' | 'paused' | 'resumed'): void {
    this.currentLifecycleState = state;
    if (state === 'paused') {
      void this.sysBridge?.setPrivacyCover(true);
      this.micBridge?.stopCapture(); void this.speechBridge?.cancel(); this.audioArbitrator.release('voice_asr');
      this.h264Bridge.detach(); this.patchStageUi((u) => { u.imeVisible = false; });
      if (this.remoteDeskBridge?.isActive()) {
        this.remoteDeskBridge.suspend(); this.clearPauseGraceTimer();
        this.pauseGraceTimer = setTimeout(() => {
          this.pauseGraceTimer = -1;
          if (this.currentLifecycleState === 'paused' && this.remoteDeskBridge?.isActive()) void this.closeRemoteDeskSession('ability_paused_timeout');
        }, PAUSE_SUSPEND_GRACE_MS);
      }
    } else if (state === 'resumed') {
      this.clearPauseGraceTimer(); void this.sysBridge?.setPrivacyCover(false);
      if (this.remoteDeskBridge?.isActive() && this.remoteDeskBridge.isSuspended()) { this.remoteDeskBridge.resume(); this.remoteDeskBridge.reqIdr(); }
    }
    this.runPrimaryJs(buildOhosLifecycleJs(state));
  }

  private syncViewportState(payload: OhosViewportMetricsPayload): void {
    this.patchStageUi((u) => { u.viewportW = payload.width; u.viewportH = payload.height; u.safeTop = payload.safeAreaTop; u.safeBottom = payload.safeAreaBottom; });
    this.videoStage.setViewportSize(payload.width, payload.height);
    this.remoteDeskBridge?.setGestureViewport(payload.width, payload.height);
  }
  private clearPauseGraceTimer(): void { if (this.pauseGraceTimer >= 0) { clearTimeout(this.pauseGraceTimer); this.pauseGraceTimer = -1; } }
  private showToast(text: string): void {
    if (this.toastTimer >= 0) clearTimeout(this.toastTimer);
    this.patchStageUi((u) => { u.toastText = text; });
    this.toastTimer = setTimeout(() => { this.toastTimer = -1; this.patchStageUi((u) => { u.toastText = ''; }); }, 2000);
  }
  private showSelectionCapsule(xPt: number, yPt: number): void {
    if (this.capsuleTimer >= 0) clearTimeout(this.capsuleTimer);
    this.patchStageUi((u) => { u.capsuleX = xPt; u.capsuleY = yPt; u.capsuleVisible = true; });
    this.capsuleTimer = setTimeout(() => { this.capsuleTimer = -1; this.patchStageUi((u) => { u.capsuleVisible = false; }); }, 2500);
  }
  private dismissSelectionCapsule(): void {
    if (this.capsuleTimer >= 0) { clearTimeout(this.capsuleTimer); this.capsuleTimer = -1; }
    this.patchStageUi((u) => { u.capsuleVisible = false; });
  }

  private applyVideoStageSnapshot(snap: OhosVideoStageSnapshot): void {
    this.stageVisible = snap.visible;
    if (!snap.visible) { this.stageVideoLive = false; this.stageMiniBoundsReady = false; }
    this.stageFullscreen = snap.visible && snap.kind === 'afar' && snap.presentationMode === 'fullscreen';
    this.stageX = snap.renderRect.x; this.stageY = snap.renderRect.y;
    this.stageW = snap.renderRect.width; this.stageH = snap.renderRect.height;
    this.patchStageUi((u) => {
      u.renderRect = snap.renderRect;
      if (!this.stageFullscreen) {
        u.imeVisible = false; u.kbShifted = false; u.holdRingVisible = false;
        u.capsuleVisible = false; u.orientationMode = 'auto';
      }
    });
    void this.videoStage.applyImmersiveWindowState(OhosShellRuntimeHub.instance.mainWindow, this.stageFullscreen);
  }

  private notifyRemoteDeskClosed(reason: string, immediate: boolean = false): void {
    const js = reason === 'user_close'
      ? "window.__bfHostRemoteDeskExit ? window.__bfHostRemoteDeskExit({reason:'user_close'}) : window.dispatchEvent(new CustomEvent('bf-remote-desk-closed',{detail:{reason:'user_close'}}));"
      : `window.__bfHostRemoteDeskExit ? window.__bfHostRemoteDeskExit({reason:${JSON.stringify(reason)}}) : window.dispatchEvent(new CustomEvent('bf-remote-desk-closed',{detail:{reason:${JSON.stringify(reason)}}}));`;
    if (immediate) { try { this.primaryController.runJavaScript(js).catch(() => {}); } catch (_err) {} }
    else this.runPrimaryJs(js);
  }

  private handleWebRenderExited(_reason: number): void {
    if (this.pageDisappeared) return;
    if (this.videoStage.isAfarActive() || this.remoteDeskBridge?.isActive()) void this.closeRemoteDeskSession('render_exited');
    const now = Date.now(); if (now - this.lastRenderExitReloadMs < 1500) return;
    this.lastRenderExitReloadMs = now; try { this.primaryController.loadUrl(`${APP_PREFIX}index.html`); } catch (_err) {}
  }

  private async closeRemoteDeskSession(reason: string): Promise<void> {
    this.afarOpenGen += 1; this.streamingPushedToWeb = false; this.clearPauseGraceTimer();
    if (this.backCloseFailSafeTimer >= 0) { clearTimeout(this.backCloseFailSafeTimer); this.backCloseFailSafeTimer = -1; }
    this.dismissSelectionCapsule();
    this.stageVisible = false; this.stageFullscreen = false; this.stageVideoLive = false; this.stageMiniBoundsReady = false;
    this.patchStageUi((u) => { u.imeVisible = false; u.kbShifted = false; u.secInputActive = false; u.holdRingVisible = false; u.orientationMode = 'auto'; });
    this.videoStage.deactivate('afar');
    try { await this.remoteDeskBridge?.closeSession(reason); } finally {
      this.remoteDeskBridge?.unbindSurfaceId();
      await this.videoStage.applyImmersiveWindowState(OhosShellRuntimeHub.instance.mainWindow, false);
      this.refreshCachedViewportMetrics(); this.pushViewportMetrics();
    }
  }

  private armNativeSplashFailSafe(): void {
    if (this.splashFailSafeTimer >= 0) clearTimeout(this.splashFailSafeTimer);
    this.splashFailSafeTimer = setTimeout(() => { this.splashFailSafeTimer = -1; this.dismissNativeSplash(); }, 1200);
  }
  private dismissNativeSplash(): void {
    if (this.splashDismissed) return;
    this.splashDismissed = true;
    if (this.splashFailSafeTimer >= 0) { clearTimeout(this.splashFailSafeTimer); this.splashFailSafeTimer = -1; }
    try { animateTo({ duration: 160, curve: Curve.EaseOut, onFinish: () => { this.splashVisible = false; } }, () => { this.splashOpacity = 0.0; }); }
    catch (_err) { this.splashOpacity = 0.0; this.splashVisible = false; }
  }
  private resolveRemoteDeskOk(reqId: string, ok: boolean, err?: string): void { this.resolveJs(reqId, ok, okPayload(ok, err), err ?? null); }
  private registerEnvironmentColorModeObserver(ctx: common.UIAbilityContext): void {
    try { this.envCallbackId = ctx.getApplicationContext().on('environment', { onConfigurationUpdated: (c: Configuration) => { void this.applyThemeState(c.colorMode); }, onMemoryLevel: (_l) => {} }); }
    catch (_err) { this.envCallbackId = -1; }
  }
  private syncThemeColorsFromColorMode(colorMode?: ConfigurationConstant.ColorMode): boolean {
    this.webDarkMode = resolveOhosWebDarkMode(this.themePref);
    const isDark = resolveOhosIsDark(this.themePref, colorMode);
    this.rootBgColor = isDark ? '#0D0D0D' : '#F8F9FA';
    return isDark;
  }
  private async applyThemeState(colorMode?: ConfigurationConstant.ColorMode): Promise<void> {
    const isDark = this.syncThemeColorsFromColorMode(colorMode);
    try { OhosShellRuntimeHub.instance.mainWindow?.setWindowBackgroundColor(this.rootBgColor); } catch (_err) {}
    await this.sysBridge?.setWindowTheme(isDark ? 'dark' : 'light');
  }

  onPageShow(): void { this.refreshCachedViewportMetrics(); this.pushViewportMetrics(); }

  onBackPress(): boolean {
    if (this.stageUi.imeVisible) { this.patchStageUi((u) => { u.imeVisible = false; u.kbShifted = false; }); this.videoStage.setKeyboardShiftVp(0); return true; }
    if (this.previewOpen) { this.closePreviewInternal(); return true; }
    if (this.videoStage.isAfarFullscreen() && this.stageVideoLive) {
      this.remoteDeskBridge?.setPresentationMode('mini_centered');
      void this.videoStage.applyImmersiveWindowState(OhosShellRuntimeHub.instance.mainWindow, false).then(() => {
        this.refreshCachedViewportMetrics(); this.pushViewportMetrics();
      });
      this.runPrimaryJs("window.__bfHostRemoteDeskPresentation ? window.__bfHostRemoteDeskPresentation({mode:'mini_centered'}) : window.dispatchEvent(new CustomEvent('bf-remote-desk-presentation',{detail:{presentation:'mini_centered'}}));");
      return true;
    }
    if (this.videoStage.isAfarActive() || this.remoteDeskBridge?.isActive()) {
      // BF-1151/BF-1197: Direct runJavaScript BEFORE native close so ArkWeb resets at 0ms + generation-guarded 120ms follow-up.
      this.notifyRemoteDeskClosed('user_close', true);
      void this.closeRemoteDeskSession('user_close');
      const closedGen = this.afarOpenGen;
      if (this.backCloseFailSafeTimer >= 0) clearTimeout(this.backCloseFailSafeTimer);
      this.backCloseFailSafeTimer = setTimeout(() => { this.backCloseFailSafeTimer = -1; if (this.afarOpenGen === closedGen && !this.videoStage.isAfarActive()) this.notifyRemoteDeskClosed('user_close'); }, 120);
      return true;
    }
    this.primaryController.runJavaScript(buildOhosSystemBackJs()).then((raw: string) => {
      if (String(raw ?? '').trim() !== 'true') {
        const ctx = getContext(this) as common.UIAbilityContext;
        ctx.moveAbilityToBackground().catch(() => { void ctx.terminateSelf().catch(() => {}); });
      }
    }).catch(() => {});
    return true;
  }

  private refreshCachedViewportMetrics(): OhosViewportMetricsPayload {
    const hub = OhosShellRuntimeHub.instance;
    const payload = computeOhosViewportMetricsSnapshot(hub, this.latestViewportMetrics, [
      window.AvoidAreaType.TYPE_SYSTEM, window.AvoidAreaType.TYPE_CUTOUT, window.AvoidAreaType.TYPE_NAVIGATION_INDICATOR,
    ]);
    if (hub.lastKeyboardHeightVp > payload.keyboardHeight) payload.keyboardHeight = hub.lastKeyboardHeightVp;
    this.latestViewportMetrics = payload;
    hub.lastViewportMetrics = payload;
    this.syncViewportState(payload);
    return payload;
  }

  private pushKeyboardInset(kbVp: number): void { this.runPrimaryJs(buildOhosKeyboardInsetJs(kbVp)); }

  private pushViewportMetrics(): void {
    const payload = this.latestViewportMetrics ?? OhosShellRuntimeHub.instance.lastViewportMetrics;
    if (payload !== null) this.runPrimaryJs(buildOhosPushViewportMetricsJs(payload));
  }

  private async hydrateBootPayload(): Promise<void> {
    let pairedMeta: string | null = null; let authToken: string | null = null; let vaultV2: string | null = null;
    try {
      pairedMeta = await this.secureStorage?.readString('bf_paired_primary_v1') ?? null;
      authToken = await this.secureStorage?.readString('bf_auth_token') ?? null;
      vaultV2 = await this.secureStorage?.readString('bf_accounts_vault_v2') ?? null;
    } catch (_err) { pairedMeta = null; authToken = null; vaultV2 = null; }
    const hub = OhosShellRuntimeHub.instance;
    if (hub.mainWindow === null && hub.windowReadyPromise !== null) {
      await Promise.race([hub.windowReadyPromise, new Promise<void>((r) => setTimeout(r, 300))]);
    }
    if (hub.mainWindow !== null) {
      this.sysBridge?.setMainWindow(hub.mainWindow);
      const ctx = getContext(this) as common.UIAbilityContext;
      void this.applyThemeState(ctx.config?.colorMode);
    }
    const initialMetrics = this.refreshCachedViewportMetrics();
    this.bootPayloadJson = buildOhosBootPayloadJson(pairedMeta, authToken, initialMetrics.formFactor, vaultV2);
    this.shimScript = buildOhosDocumentStartScript(this.bootPayloadJson, this.rawShimJs, initialMetrics);
    this.bootHydrated = true;
  }

  aboutToDisappear(): void {
    this.pageDisappeared = true;
    this.clearPauseGraceTimer();
    if (this.splashFailSafeTimer >= 0) { clearTimeout(this.splashFailSafeTimer); this.splashFailSafeTimer = -1; }
    if (this.backCloseFailSafeTimer >= 0) { clearTimeout(this.backCloseFailSafeTimer); this.backCloseFailSafeTimer = -1; }
    if (this.toastTimer >= 0) { clearTimeout(this.toastTimer); this.toastTimer = -1; }
    if (this.capsuleTimer >= 0) { clearTimeout(this.capsuleTimer); this.capsuleTimer = -1; }
    if (this.envCallbackId >= 0) {
      try { void (getContext(this) as common.UIAbilityContext).getApplicationContext().off('environment', this.envCallbackId); } catch (_err) {}
      this.envCallbackId = -1;
    }
    OhosShellRuntimeHub.instance.onKeyboardHeightChange = null;
    this.netTypeBridge.stopMonitoring();
    this.closePreviewInternal();
    this.micBridge?.stopCapture();
    void this.speechBridge?.cancel();
    this.audioArbitrator.release('voice_asr');
    this.h264Bridge.detach();
    void this.closeRemoteDeskSession('page_disappear');
  }

  private runPrimaryJs(script: string): void {
    setTimeout(() => { if (!this.pageDisappeared) { try { this.primaryController.runJavaScript(script).catch(() => {}); } catch (_err) {} } }, 0);
  }

  private resolveJs(reqId: string, ok: boolean, result: Object | string | null, error: string | null): void {
    this.runPrimaryJs(`window.__bfHostResolve(${JSON.stringify(reqId)},${ok ? 'true' : 'false'},${JSON.stringify(result)},${JSON.stringify(error)});`);
  }

  private closePreviewInternal(): void {
    this.previewMounted = false; this.previewOpen = false; this.previewUrl = ''; this.previewTitle = '';
    this.previewMountGate.flush(false);
    try {
      this.previewController.stop(); this.previewController.removeCache(true);
      this.previewController.clearHistory(); webview.WebCookieManager.clearAllCookiesSync(true);
    } catch (_err) {}
  }

  private async verifyPreviewIsolation(): Promise<PreviewIsolationPayload> {
    return verifyOhosPreviewIsolation(
      this.previewOpen, () => this.previewMounted, this.previewMountGate,
      this.previewController, this.lastRejectedScheme,
    );
  }

  private onBridgeMessage(rawJson: string): void {
    let req: Record<string, Object>;
    try { req = JSON.parse(rawJson) as Record<string, Object>; } catch (_err) { return; }
    const reqId = String(req['id'] ?? '');
    const method = String(req['method'] ?? '');
    const params = (req['params'] as Record<string, Object> | undefined) ?? {};
    if (reqId.length === 0 || method.length === 0) return;
    if (!(this.primaryController.getUrl() ?? '').startsWith(APP_PREFIX)) {
      this.resolveJs(reqId, false, null, 'Rejected bridge call from untrusted origin');
      return;
    }
    this.dispatchBridgeCall(reqId, method, params).catch((err: Object) => {
      this.resolveJs(reqId, false, null, formatOhosError(err));
    });
  }

  private parseRectParam(params: Record<string, Object>): OhosStageRect {
    const r = (params['rect'] as Record<string, Object> | undefined) ?? {};
    return { x: Math.max(0, Number(r['x'] ?? 0)), y: Math.max(0, Number(r['y'] ?? 0)), width: Math.max(0, Number(r['width'] ?? 0)), height: Math.max(0, Number(r['height'] ?? 0)) };
  }

  private async dispatchBridgeCall(reqId: string, method: string, params: Record<string, Object>): Promise<void> {
    switch (method) {
      case 'pair.primary': {
        const rawQr = await this.qrBridge?.scanQrCode();
        if (rawQr === null || rawQr === undefined) { this.resolveJs(reqId, false, null, 'QR scan canceled or unavailable'); return; }
        const res = await this.netBridge?.loginPrimary(JSON.parse(rawQr) as Record<string, Object>);
        const ok = Boolean(res && res['ok'] === true);
        this.resolveJs(reqId, ok, res ?? null, ok ? null : String(res?.['error'] ?? 'pair failed')); return;
      }
      case 'pair.login': {
        const res = await this.netBridge?.loginPrimary(params);
        const ok = Boolean(res && res['ok'] === true);
        this.resolveJs(reqId, ok, res ?? null, ok ? null : String(res?.['error'] ?? 'login failed')); return;
      }
      case 'pair.discover_lan': {
        const res = await this.netBridge?.discoverLan();
        this.resolveJs(reqId, Boolean(res?.ok), (res as Object) ?? null, res?.error ?? null); return;
      }
      case 'rpc.http': {
        const res = await this.netBridge?.proxyHttpRequest(params);
        const fallback: HttpProxyResult = { ok: false, status: 0, bodyText: '', error: 'Net bridge unavailable' };
        this.resolveJs(reqId, true, (res ?? fallback) as Object, null); return;
      }
      case 'secure_storage.get': { this.resolveJs(reqId, true, (await this.secureStorage?.readString(String(params['key'] ?? ''))) ?? null, null); return; }
      case 'secure_storage.set': {
        const ok = Boolean(await this.secureStorage?.writeString(String(params['key'] ?? ''), String(params['value'] ?? '')));
        this.resolveJs(reqId, ok, okPayload(ok), ok ? null : 'Secure storage key rejected'); return;
      }
      case 'mic.start': {
        const arbErr = await this.audioArbitrator.acquireVoiceAsr(async () => { await this.remoteDeskBridge?.setAudio(false, false); });
        if (arbErr !== null) { this.resolveJs(reqId, false, null, arbErr); return; }
        const err = await this.micBridge?.startCapture(
          (chunk: OhosMicChunk) => { this.runPrimaryJs(`window.__bfTabletNativeMicChunk && window.__bfTabletNativeMicChunk(${JSON.stringify(chunk)});`); },
          (msg: string) => {
            this.audioArbitrator.release('voice_asr');
            const detail = JSON.stringify({ code: 'MIC_RUNTIME_ERROR', message: msg });
            this.runPrimaryJs(`if(window.__bfTabletNativeMicError){window.__bfTabletNativeMicError(${detail});}else{window.dispatchEvent(new CustomEvent('bf-native-mic-error',{detail:${detail}}));}`);
          },
        );
        if (err !== null && err !== undefined) this.audioArbitrator.release('voice_asr');
        const ok = err === null || err === undefined;
        this.resolveJs(reqId, ok, okPayload(ok), err ?? null); return;
      }
      case 'mic.stop': { await this.micBridge?.stopCapture(); this.audioArbitrator.release('voice_asr'); this.resolveJs(reqId, true, okPayload(true), null); return; }
      case 'asr.probe': { this.resolveJs(reqId, true, (await this.speechBridge?.probe() as Object) ?? okPayload(false, 'unsupported_on_host'), null); return; }
      case 'asr.start': {
        const arbErr = await this.audioArbitrator.acquireVoiceAsr(async () => { await this.remoteDeskBridge?.setAudio(false, false); });
        if (arbErr !== null) { this.resolveJs(reqId, false, null, arbErr); return; }
        const res = await this.speechBridge?.start(params, (ev: OhosAsrEvent) => { this.runPrimaryJs(`window.__bfHostAsrEvent && window.__bfHostAsrEvent(${JSON.stringify(ev)});`); });
        const ok = Boolean(res?.ok); if (!ok) this.audioArbitrator.release('voice_asr');
        this.resolveJs(reqId, ok, (res as Object) ?? okPayload(false), res?.error ?? null); return;
      }
      case 'asr.stop':
      case 'asr.cancel': {
        const sid = String(params['sessionId'] ?? '');
        if (method === 'asr.cancel') await this.speechBridge?.cancel(sid); else await this.speechBridge?.stop(sid);
        this.audioArbitrator.release('voice_asr'); this.resolveJs(reqId, true, okPayload(true), null); return;
      }
      case 'h264.attach': {
        const r = this.parseRectParam(params);
        const ok = this.h264Bridge.attach(String(params['targetDeviceId'] ?? ''), r.width || 1280, r.height || 720);
        this.resolveJs(reqId, ok, okPayload(ok), ok ? null : 'OHOS AVCodec surface attach unavailable'); return;
      }
      case 'h264.update_bounds': { this.resolveJs(reqId, true, okPayload(true), null); return; }
      case 'h264.detach': { this.h264Bridge.detach(); this.resolveJs(reqId, true, okPayload(true), null); return; }
      case 'remote_desk.open': {
        const myOpenGen = ++this.afarOpenGen;
        if (this.backCloseFailSafeTimer >= 0) { clearTimeout(this.backCloseFailSafeTimer); this.backCloseFailSafeTimer = -1; }
        const ticket = (params['ticket'] as Record<string, Object> | undefined) ?? {};
        const r = this.parseRectParam(params);
        const vp = String(ticket['view_profile'] ?? ticket['viewProfile'] ?? 'mini').trim();
        this.stageVideoLive = false; this.streamingPushedToWeb = false;
        const inViewport = r.width > 1 && r.height > 1 && r.width <= this.stageUi.viewportW + 2 && r.height <= this.stageUi.viewportH + 2;
        if (inViewport) { this.videoStage.setMiniRect(r); this.stageMiniBoundsReady = true; } else { this.stageMiniBoundsReady = false; }
        const zh = typeof ticket['useChineseUI'] === 'boolean' ? Boolean(ticket['useChineseUI'])
          : (typeof ticket['locale'] === 'string' ? !String(ticket['locale']).toLowerCase().startsWith('en') : this.stageUi.useChineseUI);
        this.videoStage.activate('afar', vp === 'full' ? 'fullscreen' : 'mini_centered');
        const res = await this.remoteDeskBridge?.openSession(
          ticket,
          (metrics: OhosRemoteDeskMetrics) => {
            if (myOpenGen !== this.afarOpenGen || !this.videoStage.isAfarActive()) return;
            if (metrics.decodeFps > 0 && !this.stageVideoLive) this.stageVideoLive = true;
            this.patchStageUi((u) => { u.metricsSummary = `${metrics.decodeFps} fps · ${metrics.rttMs} ms · ${metrics.packetLossPct}%`; });
            this.runPrimaryJs(`window.__bfHostRemoteDeskMetrics && window.__bfHostRemoteDeskMetrics(${JSON.stringify(metrics)});`);
          },
          (fatalErr: OhosRemoteDeskFatal) => {
            if (myOpenGen !== this.afarOpenGen) return;
            void this.closeRemoteDeskSession('fatal_error');
            this.runPrimaryJs(`window.__bfHostRemoteDeskFatal && window.__bfHostRemoteDeskFatal(${JSON.stringify(fatalErr)});`);
          },
        );
        if (myOpenGen !== this.afarOpenGen) { await this.closeRemoteDeskSession('open_canceled'); this.resolveRemoteDeskOk(reqId, false, 'OPEN_CANCELED'); return; }
        if (!res?.ok) { await this.closeRemoteDeskSession('open_failed'); this.resolveRemoteDeskOk(reqId, false, res?.error); return; }
        const b = this.remoteDeskBridge;
        if (b !== null) {
          this.patchStageUi((u) => {
            u.useChineseUI = zh; u.isMacHost = b.getIsMacHost(); u.touchMode = b.getTouchMode();
            u.audioDown = b.getAudioDown(); u.audioUp = b.getAudioUp(); u.audioUpAvailable = b.getAudioUpAvailable();
            u.displays = b.getDisplays(); u.activeDisplayId = b.getActiveDisplayId(); u.activeFps = b.getActiveFps();
            u.cursorVisible = u.touchMode === 'trackpad';
          });
          b.setGestureViewport(this.stageUi.viewportW, this.stageUi.viewportH);
          if (b.isHandshakeCompleted()) this.stageVideoLive = true;
        }
        if (this.stageVideoLive) {
          this.streamingPushedToWeb = true;
          const openLivePayload: OhosRemoteOpenPayload = { ok: true, state: 'streaming' };
          this.resolveJs(reqId, true, openLivePayload, null);
          this.runPrimaryJs("window.__bfHostRemoteDeskState && window.__bfHostRemoteDeskState({state:'streaming'});");
        } else {
          this.resolveRemoteDeskOk(reqId, true);
          this.runPrimaryJs("window.__bfHostRemoteDeskReady && window.__bfHostRemoteDeskReady({state:'wait_handshake'});");
        }
        return;
      }
      case 'remote_desk.update_bounds': {
        const r = this.parseRectParam(params);
        if (this.remoteDeskBridge?.getPresentationMode() !== 'fullscreen' && r.width > 1 && r.height > 1) {
          this.videoStage.setMiniRect(r); this.stageMiniBoundsReady = true;
        }
        if (this.stageVideoLive && !this.streamingPushedToWeb) {
          this.streamingPushedToWeb = true;
          this.runPrimaryJs("window.__bfHostRemoteDeskState && window.__bfHostRemoteDeskState({state:'streaming'});");
        }
        this.resolveJs(reqId, true, okPayload(true), null); return;
      }
      case 'remote_desk.set_presentation_mode': {
        const mode = String(params['mode'] ?? '').trim();
        const res = this.remoteDeskBridge?.setPresentationMode(mode);
        const ok = Boolean(res?.ok);
        const pres = this.remoteDeskBridge?.getPresentationMode() ?? mode;
        const payload: OhosPresentationPayload = res?.error !== undefined ? { ok: ok, presentation: pres, error: res.error } : { ok: ok, presentation: pres };
        this.resolveJs(reqId, ok, payload, res?.error ?? null); return;
      }
      case 'remote_desk.set_clipboard_sync': { const res = this.remoteDeskBridge?.setClipboardPolicy(Boolean(params['clipboardSync']), Boolean(params['skipClipboardSync'])); this.resolveRemoteDeskOk(reqId, Boolean(res?.ok), res?.error); return; }
      case 'remote_desk.set_input_mode': { const res = await this.remoteDeskBridge?.setInputMode(String(params['mode'] ?? '')); this.resolveRemoteDeskOk(reqId, Boolean(res?.ok), res?.error); return; }
      case 'remote_desk.set_audio': {
        const down = params['audioDown'] !== false; const up = Boolean(params['audioUp']);
        const res = await this.remoteDeskBridge?.setAudio(down, up);
        if (res?.ok) this.patchStageUi((u) => { u.audioDown = down; u.audioUp = up; });
        this.resolveRemoteDeskOk(reqId, Boolean(res?.ok), res?.error); return;
      }
      case 'remote_desk.set_touch_mode': {
        const res = this.remoteDeskBridge?.setTouchMode(String(params['mode'] ?? 'direct_mouse').trim());
        if (res?.ok) { const tm = this.remoteDeskBridge?.getTouchMode() ?? 'direct_mouse'; this.patchStageUi((u) => { u.touchMode = tm; u.cursorVisible = tm === 'trackpad'; }); }
        this.resolveRemoteDeskOk(reqId, Boolean(res?.ok), res?.error); return;
      }
      case 'remote_desk.set_orientation_mode': {
        const m = String(params['mode'] ?? 'auto').trim();
        const norm: OhosOrientationMode = m === 'landscape' || m === 'portrait' ? m : 'auto';
        this.patchStageUi((u) => { u.orientationMode = norm; });
        await this.videoStage.applyOrientationMode(OhosShellRuntimeHub.instance.mainWindow, norm);
        this.resolveRemoteDeskOk(reqId, true); return;
      }
      case 'remote_desk.set_soft_keyboard': {
        const vis = Boolean(params['visible']);
        this.patchStageUi((u) => { u.imeVisible = vis; if (!vis) u.kbShifted = false; });
        if (!vis) this.videoStage.setKeyboardShiftVp(0);
        this.resolveRemoteDeskOk(reqId, true); return;
      }
      case 'remote_desk.release_all': { const res = await this.remoteDeskBridge?.sendReleaseAll(); this.resolveRemoteDeskOk(reqId, Boolean(res?.ok), res?.error); return; }
      case 'remote_desk.toggle_ime': {
        const nextIme = !this.stageUi.imeVisible;
        this.patchStageUi((u) => { u.imeVisible = nextIme; if (!nextIme) u.kbShifted = false; });
        if (!nextIme) this.videoStage.setKeyboardShiftVp(0);
        this.resolveRemoteDeskOk(reqId, true); return;
      }
      case 'remote_desk.reset_zoom': { this.videoStage.resetZoomPan(); this.resolveRemoteDeskOk(reqId, true); return; }
      case 'remote_desk.close': { await this.closeRemoteDeskSession(String(params['reason'] ?? 'user_close')); this.resolveJs(reqId, true, okPayload(true), null); return; }
      case 'host.set_window_theme': { this.themePref = normalizeOhosThemePref(String(params['theme'] ?? 'system')); await this.applyThemeState((getContext(this) as common.UIAbilityContext).config?.colorMode); this.resolveJs(reqId, true, okPayload(true), null); return; }
      case 'host.clipboard_write': { const ok = Boolean(await this.sysBridge?.writeClipboard(String(params['text'] ?? ''))); this.resolveJs(reqId, ok, okPayload(ok), ok ? null : 'Clipboard write failed'); return; }
      case 'host.open_external': { const err = await this.sysBridge?.openExternal(String(params['target'] ?? '')); const ok = err === null || err === undefined; this.resolveJs(reqId, ok, okPayload(ok), err ?? null); return; }
      case 'host.download_file': { const res = await this.sysBridge?.downloadAndShareFile(params); this.resolveJs(reqId, Boolean(res?.ok), (res as Object) ?? okPayload(false), res?.error ?? null); return; }
      case 'host.haptic':
      case 'host.haptic_impact': { const ok = Boolean(this.sysBridge?.triggerHaptic(String(params['style'] ?? 'medium'))); this.resolveJs(reqId, true, okPayload(ok, ok ? undefined : 'unsupported_on_host'), null); return; }
      case 'qr.scan': { this.resolveJs(reqId, true, (await this.qrBridge?.scanQrDetailed(params) as Object) ?? okPayload(false, 'unsupported_on_host'), null); return; }
      case 'media.pickAndUpload': { this.resolveJs(reqId, true, (await this.sysBridge?.pickAndUploadMedia(params) as Object) ?? okPayload(false, 'unsupported_on_host'), null); return; }
      case 'system.share': { this.resolveJs(reqId, true, (await this.sysBridge?.systemShare(params) as Object) ?? okPayload(false, 'unsupported_on_host'), null); return; }
      case 'notif.local': { this.resolveJs(reqId, true, (await this.sysBridge?.postLocalNotification(params) as Object) ?? okPayload(false, 'unsupported_on_host'), null); return; }
      case 'system.networkType':
      case 'host.network_type': { const res: OhosNetworkTypePayload = { ok: true, networkType: await this.netTypeBridge.detectNetworkType() }; this.resolveJs(reqId, true, res, null); return; }
      case 'lifecycle.state': { const res: OhosLifecycleStatePayload = { ok: true, state: this.currentLifecycleState }; this.resolveJs(reqId, true, res, null); return; }
      case 'preview.open': {
        const url = String(params['url'] ?? '').trim();
        if (!(this.netBridge?.isSafeHttpUrl(url) ?? false)) {
          const scheme = this.netBridge?.extractUrlScheme(url) ?? 'invalid';
          this.lastRejectedScheme = scheme;
          const blockedRes: PreviewOpenResult = { ok: false, error: 'PREVIEW_SCHEME_DENIED', isolation: { ok: false, bfHostUndefined: true, nonPersistentStore: true, bridgeAbsent: true, rejectedScheme: scheme } };
          this.resolveJs(reqId, true, blockedRes, null); return;
        }
        this.closePreviewInternal(); this.lastRejectedScheme = '';
        this.previewController = new webview.WebviewController();
        this.previewUrl = url; this.previewTitle = String(params['title'] ?? url);
        this.previewPresentation = normalizePresentation(String(params['presentation'] ?? 'sheet'));
        this.previewOpen = true;
        if (!(await this.previewMountGate.waitForMount(() => this.previewMounted, 1500))) {
          this.closePreviewInternal();
          const timeoutRes: PreviewOpenResult = { ok: false, error: 'PREVIEW_MOUNT_TIMEOUT', isolation: { ok: false, bfHostUndefined: false, nonPersistentStore: false, bridgeAbsent: false } };
          this.resolveJs(reqId, true, timeoutRes, 'PREVIEW_MOUNT_TIMEOUT'); return;
        }
        const okRes: PreviewOpenResult = { ok: true, presentation: this.previewPresentation, isolation: { ok: true, bfHostUndefined: true, nonPersistentStore: true, bridgeAbsent: true } };
        this.resolveJs(reqId, true, okRes, null); return;
      }
      case 'preview.close': { this.closePreviewInternal(); this.resolveJs(reqId, true, okPayload(true), null); return; }
      case 'preview.verify_isolation': { this.resolveJs(reqId, true, await this.verifyPreviewIsolation(), null); return; }
      default: {
        const inputHandled = this.remoteDeskBridge?.handleInputMethod(method, params) ?? null;
        if (inputHandled !== null) { this.resolveRemoteDeskOk(reqId, inputHandled); return; }
        this.resolveJs(reqId, false, null, `Unknown native bridge method: ${method}`);
      }
    }
  }

  private serveBundledAsset(url: string): WebResourceResponse | null {
    const rel = resolveOhosDesktopUiRelPath(url);
    if (rel === null) return null;
    try {
      const bytes = (getContext(this) as common.UIAbilityContext).resourceManager.getRawFileContentSync(`desktop_ui/${rel}`);
      const resp = new WebResourceResponse();
      const headers: Array<Header> = [{ headerKey: 'Cache-Control', headerValue: 'no-store' }];
      if (rel.toLowerCase().endsWith('.html')) {
        const allowInline = rel.toLowerCase() === 'poc_step0.html';
        const rewritten = rewriteOhosHtmlForMobileCsp(util.TextDecoder.create('utf-8').decodeToString(bytes), allowInline);
        const encoded = new util.TextEncoder().encodeInto(rewritten);
        resp.setResponseData(encoded.buffer.slice(encoded.byteOffset, encoded.byteOffset + encoded.byteLength));
        headers.push({ headerKey: 'Content-Security-Policy', headerValue: buildOhosMobileCsp(allowInline) });
      } else {
        resp.setResponseData(bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + bytes.byteLength));
      }
      resp.setResponseHeader(headers); resp.setResponseEncoding('utf-8');
      resp.setResponseMimeType(guessOhosMimeType(rel)); resp.setResponseCode(200); resp.setReasonMessage('OK');
      return resp;
    } catch (_err) { return null; }
  }

  @Builder
  private buildPreviewWebContent() {
    Column() {
      Row() {
        Text(this.previewTitle).fontSize(15).fontColor('#FFFFFF').maxLines(1).layoutWeight(1)
        Button('Close').onClick(() => { this.closePreviewInternal(); })
      }.width('100%').padding({ left: 16, right: 12, top: 14, bottom: 10 }).backgroundColor('#1C1C20')
      Web({ src: this.previewUrl, controller: this.previewController, incognitoMode: true })
        .width('100%').layoutWeight(1)
        .javaScriptAccess(true).domStorageAccess(false).databaseAccess(false).fileAccess(false).mediaPlayGestureAccess(false)
        .onControllerAttached(() => { this.previewMounted = true; this.previewMountGate.flush(true); })
        .onDisAppear(() => { this.previewMounted = false; this.previewMountGate.flush(false); })
        .onLoadIntercept((event) => {
          const reqUrl = event?.data?.getRequestUrl() ?? '';
          if (!(this.netBridge?.isSafeHttpUrl(reqUrl) ?? false)) {
            this.lastRejectedScheme = this.netBridge?.extractUrlScheme(reqUrl) ?? 'invalid';
            return true;
          }
          return false;
        })
    }.width('100%').height('100%').backgroundColor('#141416')
  }

  build() {
    Stack() {
      if (this.bootHydrated) {
        Column() {
          OhosPrimaryWebHost({
            srcUrl: `${APP_PREFIX}index.html`, appOrigin: APP_ORIGIN, controller: this.primaryController,
            arkProxy: this.arkProxy, shimScript: this.shimScript, webDarkMode: this.webDarkMode,
            onAttached: () => { this.refreshCachedViewportMetrics(); this.pushViewportMetrics(); },
            onFcp: () => { this.dismissNativeSplash(); },
            onPageEndCb: () => {
              this.dismissNativeSplash(); this.refreshCachedViewportMetrics(); this.pushViewportMetrics();
              const pendingTap = OhosShellRuntimeHub.instance.consumePendingNotificationTap();
              if (pendingTap !== null) this.runPrimaryJs(`window.__bfHostNotificationTap && window.__bfHostNotificationTap(${JSON.stringify(pendingTap)});`);
            },
            onRenderExitedCb: (reason: number) => { this.handleWebRenderExited(reason); },
            onInterceptReq: (url: string) => this.serveBundledAsset(url),
          })
        }.width('100%').height('100%').zIndex(1).visibility(this.stageFullscreen ? Visibility.Hidden : Visibility.Visible)
      }

      if (this.stageVisible) {
        if (this.stageFullscreen) {
          Column().width('100%').height('100%').backgroundColor('#000000').zIndex(2).hitTestBehavior(HitTestMode.None)
        }
        XComponent({ id: 'bf_unified_video_surface', type: XComponentType.SURFACE, controller: this.unifiedXController })
          .width(this.isStageVideoShown() ? this.stageW : 1).height(this.isStageVideoShown() ? this.stageH : 1)
          .position({ x: this.isStageVideoShown() ? this.stageX : 0, y: this.isStageVideoShown() ? this.stageY : 0 })
          .opacity(this.isStageVideoShown() ? 1 : 0).zIndex(3).hitTestBehavior(HitTestMode.None)
          .onLoad(() => { this.videoStage.bindSurfaceId(this.unifiedXController.getXComponentSurfaceId()); })
          .onDestroy(() => { this.videoStage.unbindSurfaceId(); })
      }

      if (this.stageFullscreen) {
        Column() {
          OhosAfarFullscreenStage({ ui: this.stageUi, callbacks: this.stageCallbacks })
        }.width('100%').height('100%').zIndex(6)
      }

      if (this.splashVisible) {
        Column().width('100%').height('100%').backgroundColor(this.rootBgColor).opacity(this.splashOpacity).zIndex(7).hitTestBehavior(HitTestMode.None)
      }

      if (this.previewOpen && this.previewPresentation === 'sheet') {
        Stack({ alignContent: Alignment.Bottom }) {
          Column().width('100%').height('100%').backgroundColor('#99000000').onClick(() => { this.closePreviewInternal(); })
          Column() { this.buildPreviewWebContent() }.width('100%').height('88%').borderRadius({ topLeft: 16, topRight: 16 }).clip(true)
        }.width('100%').height('100%').zIndex(4)
      } else if (this.previewOpen && this.previewPresentation === 'split') {
        Row() { Blank().layoutWeight(1); Column() { this.buildPreviewWebContent() }.width('48%').height('100%') }.width('100%').height('100%').zIndex(4)
      } else if (this.previewOpen && this.previewPresentation === 'modal') {
        Stack({ alignContent: Alignment.Center }) { Column() { this.buildPreviewWebContent() }.width('90%').height('84%') }.width('100%').height('100%').backgroundColor('#99000000').zIndex(4)
      }
    }
    .width('100%').height('100%').backgroundColor(this.rootBgColor)
  }
}

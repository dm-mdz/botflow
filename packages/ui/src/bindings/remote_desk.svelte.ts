import { BF_AFAR_VIEWER_UNAVAILABLE, BROWSER_TAKEOVER_RPC_IDS, extractRemoteDeskCapabilities, openIsolatedPreviewUrl, RemoteDeskBridge, resolveDefaultRemoteOpenParams, resolveRemotePermBanner, type AfarPresentationMode, type BoundsRect, type CuaBorderStatePush, type CuaBorderStateValue, type DevRemoteDisplaySetReq, type DevRemoteSessionOpenReq, type NativePreviewWebViewRequest, type NativeRemoteDeskMetrics, type RemoteDeskHostCapsState, type RemoteDeskPermRequestKind, type RemoteDeskStatePush, type RemoteDisplayInfo, type RemoteInputMode, type RemoteViewProfile, type RemoteViewerFormFactor, type SwitchPresentationModeResult } from '@botflow/core/transport';
import { buildAtomicHandBackReq, buildMobileCdpScreenshotReq, canDispatchCdpFrame, createIdleMobileTakeoverState, createRemoteMediaLifecycleController, isTakeoverTodoKind, MOBILE_CDP_MIN_FRAME_INTERVAL_MS, reduceMobileTakeoverState, type EmergencyKillReceipt, type MobileAppLifecycleState, type MobileTakeoverSessionState } from '@botflow/core/state/remote';
import { isEn } from '../lib/i18n/index.svelte';
import { hostBridge, isControlOnlyHost } from '../rpc/host_bridge';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { convertHostTimestampToLocalMs, getHostClockOffsetMs } from '../lib/server_clock';
import { subscribeNativeLifecycle } from './actions/mobile_bridge_actions';
import { workspaceStore } from './workspace.svelte';
import { applyActiveDisplayProfileOp, applyDeviceDisplaySetOp, applyDeviceInputPolicyOp, closeDeviceRemoteSessionOp, disconnectAllRemoteControlOp, getRemoteControlPolicyOp, grantVaultLease30mOp, inspectDeviceRemoteDeskOp, invokeRemoteDeskRpc, refreshHostCapabilityOp, refreshMobileVaultGrantsOp, revokeMobileVaultGrantOp, setRemoteControlPolicyOp, type RemoteDeskPopoverStoreAdapter } from './remote_desk_popover_ops';
import type { GrantVaultLease30mInput, GrantVaultLease30mResult, MobileVaultGrantRecord, RemoteControlPolicyResult, RemoteDevicePopoverSnapshot } from './remote_desk_types';
import { buildClipboardGuardedInputPolicy, resolveEffectiveClipboardSync } from './remote_desk_vault_ops';

export { BF_AFAR_VIEWER_UNAVAILABLE, resolveRemotePermBanner };
export type { AfarPresentationMode, BoundsRect, NativeRemoteDeskMetrics, RemoteDisplayInfo, RemoteInputMode, RemoteViewProfile, RemoteViewerFormFactor, SwitchPresentationModeResult };
export type { GrantVaultLease30mInput, GrantVaultLease30mResult, MobileVaultGrantRecord, RemoteControlPolicyResult, RemoteDeviceActiveSession, RemoteDevicePopoverSnapshot } from './remote_desk_types';

export interface OpenAfarRemoteDeskInput {
  readonly targetDeviceId: string; readonly hostDeviceName: string;
  readonly viewerDeviceId: string; readonly viewerName: string;
  readonly viewerFormFactor?: RemoteViewerFormFactor; readonly presentation?: AfarPresentationMode;
  readonly clipboardSync?: boolean; readonly skipClipboardSync?: boolean; readonly rect?: BoundsRect;
}

const DEFAULT_MINI_RECT: BoundsRect = { x: 0, y: 56, width: 1280, height: 720 };

class RemoteDeskStore {
  state = $state<MobileTakeoverSessionState>(createIdleMobileTakeoverState());
  allowDesktopTakeover = $state(false);
  displays = $state<readonly RemoteDisplayInfo[]>([]);
  mobileGrants = $state<readonly MobileVaultGrantRecord[]>([]);
  grantsLoading = $state(false);
  activeDisplayId = $state(0);
  activeMaxWidth = $state(0);
  activeMaxHeight = $state(0);
  activeFps = $state(30);
  audioDown = $state(true);
  audioUp = $state(false);
  viewerDeviceId = $state('');
  viewerName = $state('');
  viewerFormFactor = $state<RemoteViewerFormFactor>('desktop');
  vaultClipboardGuarded = $state(false);
  hostCaps = $state<RemoteDeskHostCapsState | null>(null);
  private unsubToolState: (() => void) | null = null;
  private unsubTodo: (() => void) | null = null;
  private unsubLifecycle: (() => void) | null = null;
  private nativeUnsubs: Array<() => void> = [];
  private sessionEpoch = 0;
  private earlyNativeStreaming = false;
  private earlyNativeMetrics: NativeRemoteDeskMetrics | null = null;
  private cdpPumpInFlight = false;
  private cdpPumpTimer: ReturnType<typeof setTimeout> | null = null;
  private cdpPumpActive = false;
  private readonly mediaLifecycle = createRemoteMediaLifecycleController({
    sendAbortPacket: () => { void hostBridge.nativeRemoteDesk?.sendReleaseAll().catch(() => undefined); },
    detachSurface: () => { void hostBridge.nativeRemoteDesk?.closeSession('emergency_kill').catch(() => undefined); },
  });
  private readonly bridge = new RemoteDeskBridge({
    invokeRpc: (desc) => invokeRemoteDeskRpc(desc), isControlOnly: () => isControlOnlyHost(), getNativeHandle: () => hostBridge.nativeRemoteDesk,
    convertHostTsToLocalMs: convertHostTimestampToLocalMs, getHostClockOffsetMs,
  });

  init(): void {
    if (!this.unsubToolState) this.unsubToolState = pushRouter.onTopic(TOPICS.TOPIC_TOOL_STATE, (p) => this.ingestToolStatePush(p));
    if (!this.unsubTodo) this.unsubTodo = pushRouter.onTopic(TOPICS.TOPIC_TODO, (p) => this.ingestTodoPush(p));
    if (!this.unsubLifecycle) { const sub = subscribeNativeLifecycle((n) => { this.handleHostLifecycleTransition(n); }); this.unsubLifecycle = sub.ok ? sub.unsubscribe : null; }
  }

  private emitNativePushState(rawState: string, reason?: string): void {
    const norm = rawState.trim().toLowerCase();
    const mapped = (norm === 'connected' || norm === 'active' || norm === 'ready' ? 'streaming' : norm) as RemoteDeskStatePush['state'];
    if (!this.state.afarSessionId) {
      if (mapped === 'streaming' && this.state.transport === 'escalating_afar') this.earlyNativeStreaming = true;
      return;
    }
    const valid = mapped === 'starting' || mapped === 'wait_handshake' || mapped === 'streaming' || mapped === 'closed' || mapped === 'crashed' || mapped === 'disconnected_by_policy';
    if (!valid || this.state.afarState === mapped || (this.state.afarState === 'streaming' && (mapped === 'starting' || mapped === 'wait_handshake'))) return;
    this.state = reduceMobileTakeoverState(this.state, {
      type: 'remote_desk_push',
      push: { kind: 'remote_desk_state', host_device_id: this.state.targetDeviceId, session_id: this.state.afarSessionId, state: mapped, viewer_device_id: this.viewerDeviceId, viewer_name: this.viewerName, ...(reason ? { reason } : {}), ts_ms: Date.now() },
    });
  }

  private attachNativeListeners(boundEpoch: number): void {
    this.detachNativeListeners();
    const h = hostBridge.nativeRemoteDesk;
    if (!h) return;
    const stale = () => boundEpoch !== this.sessionEpoch;
    const track = (u?: () => void) => { if (typeof u === 'function') this.nativeUnsubs.push(u); };
    if (typeof h.onMetrics === 'function') {
      track(h.onMetrics((metrics) => {
        if (stale()) return;
        const live = metrics.decodeFps > 0 || Boolean(metrics.connectedAddr);
        if (!this.state.afarSessionId) {
          this.earlyNativeMetrics = metrics;
          if (live && this.state.transport === 'escalating_afar') this.earlyNativeStreaming = true;
          return;
        }
        this.state = reduceMobileTakeoverState(this.state, { type: 'afar_metrics', metrics });
        if (this.state.transport === 'afar_hevc' && (this.state.afarState === 'wait_handshake' || this.state.afarState === 'starting') && live) this.emitNativePushState('streaming');
      }));
    }
    if (typeof h.onFatalError === 'function') {
      track(h.onFatalError((err) => {
        if (stale()) return;
        const unavailable = err.code === BF_AFAR_VIEWER_UNAVAILABLE;
        const [activeSid, targetId, closeReason] = [this.state.afarSessionId, this.state.targetDeviceId, unavailable ? 'viewer_unavailable' : (err.code || 'fatal_error')];
        this.teardownNativeSession(unavailable ? 'viewer_unavailable' : 'fatal_error');
        if (activeSid && targetId) {
          void this.bridge.closeSession({ target_device_id: targetId, session_id: activeSid, viewer_device_id: this.viewerDeviceId || 'viewer', reason: closeReason }).catch(() => undefined);
        }
        this.state = reduceMobileTakeoverState(this.state, unavailable ? { type: 'viewer_unavailable', reason: err.message } : { type: 'error', code: err.code || err.message || 'AFAR_FATAL' });
      }));
    }
    if (typeof h.onReady === 'function') track(h.onReady((info) => { if (!stale()) this.emitNativePushState(typeof info?.state === 'string' && info.state.trim() ? info.state : 'wait_handshake'); }));
    if (typeof h.onState === 'function') track(h.onState((p) => { if (!stale() && String(p?.state ?? p?.status ?? '')) this.emitNativePushState(String(p?.state ?? p?.status ?? ''), typeof p?.reason === 'string' ? p.reason : undefined); }));
    if (typeof h.onPresentationRequested === 'function') track(h.onPresentationRequested((ev) => { if (!stale() && (ev?.mode === 'fullscreen' || ev?.mode === 'mini_centered')) this.state = reduceMobileTakeoverState(this.state, { type: 'set_presentation', presentation: ev.mode }); }));
    if (typeof h.onDisplaySetRequested === 'function') {
      track(h.onDisplaySetRequested((req) => {
        if (stale()) return;
        const did = Number(req?.displayId ?? req?.display_id);
        if (!Number.isInteger(did) || did < 0 || !this.state.afarSessionId || !this.state.targetDeviceId) return;
        const isFull = this.state.presentation === 'fullscreen';
        const disp = this.displays.find((d) => d.display_id === did);
        void this.setDisplay({
          target_device_id: this.state.targetDeviceId, session_id: this.state.afarSessionId, display_id: did,
          max_width: Number(req.maxWidth ?? req.max_width) || disp?.width || this.activeMaxWidth || (isFull ? 2560 : 1280),
          max_height: Number(req.maxHeight ?? req.max_height) || disp?.height || this.activeMaxHeight || (isFull ? 1440 : 720),
          fps: Number(req.fps) || this.activeFps || (isFull ? 60 : 30), chroma444: Boolean(req.chroma444),
          no_cursor: Boolean(req.noCursor ?? req.no_cursor), force_idr: true, view_profile: this.state.viewProfile,
        }).catch(() => undefined);
      }));
    }
    if (typeof h.onExitRequested === 'function') track(h.onExitRequested((ev) => { if (!stale()) void this.closeStandaloneAfar(this.viewerDeviceId || 'viewer', ev?.reason || 'viewer_exit'); }));
  }

  private teardownNativeSession(reason: string): void { void hostBridge.nativeRemoteDesk?.closeSession(reason).catch(() => undefined); this.detachNativeListeners(); }
  private detachNativeListeners(): void { for (const unsub of this.nativeUnsubs.splice(0)) unsub(); }
  dispose(): void {
    this.stopCdpFramePump(); this.detachNativeListeners();
    this.unsubToolState?.(); this.unsubToolState = null; this.unsubTodo?.(); this.unsubTodo = null; this.unsubLifecycle?.(); this.unsubLifecycle = null;
  }

  reset(): void {
    this.sessionEpoch += 1; this.stopCdpFramePump(); this.detachNativeListeners(); this.mediaLifecycle.invalidateAttempt();
    this.earlyNativeStreaming = false; this.earlyNativeMetrics = null;
    this.state = createIdleMobileTakeoverState();
    this.allowDesktopTakeover = false; this.displays = []; this.activeDisplayId = 0; this.activeMaxWidth = 0; this.activeMaxHeight = 0; this.activeFps = 30;
    this.audioDown = true; this.audioUp = false; this.viewerDeviceId = ''; this.viewerName = '';
    this.viewerFormFactor = 'desktop'; this.vaultClipboardGuarded = false; this.hostCaps = null;
    this.mobileGrants = []; this.grantsLoading = false; this.cdpPumpInFlight = false;
  }

  handleHostLifecycleTransition(state: MobileAppLifecycleState): EmergencyKillReceipt | null {
    if (state === 'inactive' || state === 'resumed') return this.mediaLifecycle.onAppLifecycle(state);
    if (!this.mediaLifecycle.isActive() && this.state.afarSessionId) this.mediaLifecycle.attach(this.state.afarSessionId);
    const receipt = this.mediaLifecycle.onAppLifecycle('paused');
    if (receipt?.killed) {
      this.sessionEpoch += 1; this.stopCdpFramePump(); this.detachNativeListeners();
      this.state = reduceMobileTakeoverState(this.state, { type: 'reset' });
    }
    return receipt;
  }

  handleAppLifecycleState(state: MobileAppLifecycleState): EmergencyKillReceipt | null { return this.handleHostLifecycleTransition(state); }

  ingestToolStatePush(p: Record<string, unknown>): void {
    const kind = String(p.kind ?? '').trim().toLowerCase();
    if (kind === 'remote_desk_state') {
      const rawState = String(p.state ?? 'closed').trim().toLowerCase();
      const normState = (rawState === 'connected' || rawState === 'active' ? 'streaming' : rawState) as RemoteDeskStatePush['state'];
      const push: RemoteDeskStatePush = {
        kind: 'remote_desk_state', host_device_id: String(p.host_device_id ?? '').trim(),
        session_id: String(p.session_id ?? '').trim(), state: normState,
        viewer_device_id: String(p.viewer_device_id ?? '').trim(), viewer_name: String(p.viewer_name ?? '').trim(),
        ...(p.input_mode ? { input_mode: p.input_mode as RemoteInputMode } : {}),
        ...(typeof p.reason === 'string' ? { reason: p.reason } : {}), ts_ms: Number(p.ts_ms ?? Date.now()) || Date.now(),
      };
      if (push.state === 'disconnected_by_policy' || push.state === 'crashed') this.teardownNativeSession(push.state);
      this.state = reduceMobileTakeoverState(this.state, { type: 'remote_desk_push', push });
      return;
    }
    if (kind === 'cua_border_state') {
      const push: CuaBorderStatePush = {
        kind: 'cua_border_state', cua_border_state: String(p.cua_border_state ?? 'none') as CuaBorderStateValue,
        control_mode: String(p.control_mode ?? 'foreground') === 'background' ? 'background' : 'foreground',
        proj_id: Number(p.proj_id ?? 0) || 0, bot_id: Number(p.bot_id ?? 0) || 0,
        preempt_count: Number(p.preempt_count ?? 0) || 0, retry_base_sec: Number(p.retry_base_sec ?? 3) || 3,
        retry_delay_ms: Number(p.retry_delay_ms ?? 0) || 0, next_retry_at_ms: Number(p.next_retry_at_ms ?? 0) || 0,
        auto_exited: Boolean(p.auto_exited), reason: String(p.reason ?? ''),
      };
      this.state = reduceMobileTakeoverState(this.state, { type: 'cua_border_push', push });
    }
  }

  ingestTodoPush(payload: Record<string, unknown>): void {
    const raw = payload.todo && typeof payload.todo === 'object' ? (payload.todo as Record<string, unknown>) : payload;
    if (!isTakeoverTodoKind(raw.kind ?? payload.kind)) return;
    const status = String(raw.status ?? payload.status ?? '').trim().toLowerCase();
    const todoId = String(raw.todo_id ?? raw.id ?? payload.todo_id ?? '').trim();
    if (todoId && this.state.todoId === todoId && (status === 'answered' || status === 'resolved' || status === 'closed' || status === 'cancelled')) {
      this.state = reduceMobileTakeoverState(this.state, { type: 'reset' });
    }
  }

  openPreviewUrl(req: NativePreviewWebViewRequest) { return openIsolatedPreviewUrl(hostBridge.nativePreviewWebView, req); }
  refreshHostCapability(targetDeviceId: string): Promise<boolean> { return refreshHostCapabilityOp(this.getPopoverAdapter(), targetDeviceId); }

  private getPopoverAdapter(): RemoteDeskPopoverStoreAdapter {
    return {
      bridge: this.bridge,
      getAllowDesktopTakeover: () => this.allowDesktopTakeover,
      setAllowDesktopTakeover: (v) => { this.allowDesktopTakeover = v; },
      setDisplays: (d) => { this.displays = d; },
      setActiveDisplayMeta: (displayId, fps) => { this.activeDisplayId = displayId; this.activeFps = fps; },
      getActiveSessionTarget: () => ({ targetDeviceId: this.state.targetDeviceId, afarSessionId: this.state.afarSessionId }),
      clearActiveSessionForTarget: (targetId, sessionId) => {
        if ((sessionId && this.state.afarSessionId === sessionId) || (targetId && this.state.targetDeviceId === targetId && this.state.afarSessionId)) {
          this.detachNativeListeners(); this.state = reduceMobileTakeoverState(this.state, { type: 'reset' });
        }
      },
      updateActiveAudioUp: (sessionId, audioUp) => { if (this.state.afarSessionId === sessionId) this.audioUp = audioUp; },
      applyInputModeUpdate: (sessionId, mode) => { if (this.state.afarSessionId === sessionId) this.state = reduceMobileTakeoverState(this.state, { type: 'input_mode_updated', inputMode: mode }); },
    };
  }

  getRemoteControlPolicy(targetDeviceId?: string): Promise<RemoteControlPolicyResult> { return getRemoteControlPolicyOp(this.getPopoverAdapter(), targetDeviceId); }
  setRemoteControlPolicy(allowDesktopTakeover: boolean, targetDeviceId?: string): Promise<RemoteControlPolicyResult> { return setRemoteControlPolicyOp(this.getPopoverAdapter(), allowDesktopTakeover, targetDeviceId); }
  disconnectAllRemoteControl(targetDeviceId?: string): Promise<RemoteControlPolicyResult> { return disconnectAllRemoteControlOp(this.getPopoverAdapter(), targetDeviceId); }
  inspectDeviceRemoteDesk(targetDeviceId: string): Promise<RemoteDevicePopoverSnapshot> { return inspectDeviceRemoteDeskOp(this.getPopoverAdapter(), targetDeviceId); }
  applyDeviceDisplaySet(req: DevRemoteDisplaySetReq) { return applyDeviceDisplaySetOp(this.getPopoverAdapter(), req); }
  applyDeviceInputPolicy(req: Parameters<typeof applyDeviceInputPolicyOp>[1]) { return applyDeviceInputPolicyOp(this.getPopoverAdapter(), req); }
  closeDeviceRemoteSession(req: Parameters<typeof closeDeviceRemoteSessionOp>[1]) { return closeDeviceRemoteSessionOp(this.getPopoverAdapter(), req); }

  beginCdpTakeover(input: { projId: number; tabId: string; todoId: string; peerId: string; hostDeviceName: string; reason: string }): void {
    this.state = reduceMobileTakeoverState(this.state, { type: 'start_cdp', ...input });
  }

  startCdpFramePump(): void {
    if (this.cdpPumpActive || this.state.transport !== 'cdp_throttled') return;
    this.cdpPumpActive = true;
    const tick = (): void => {
      if (!this.cdpPumpActive || this.state.transport !== 'cdp_throttled') { this.stopCdpFramePump(); return; }
      void this.captureThrottledCdpFrame().finally(() => {
        if (this.cdpPumpActive && this.state.transport === 'cdp_throttled') this.cdpPumpTimer = setTimeout(tick, MOBILE_CDP_MIN_FRAME_INTERVAL_MS);
      });
    };
    tick();
  }

  stopCdpFramePump(): void {
    this.cdpPumpActive = false;
    if (this.cdpPumpTimer !== null) { clearTimeout(this.cdpPumpTimer); this.cdpPumpTimer = null; }
  }

  async captureThrottledCdpFrame(nowMs = Date.now()): Promise<boolean> {
    if (this.state.transport !== 'cdp_throttled' || this.cdpPumpInFlight || !canDispatchCdpFrame(this.state.lastFrameAtMs, nowMs)) return false;
    this.cdpPumpInFlight = true;
    try {
      const req = buildMobileCdpScreenshotReq(this.state.projId, this.state.peerId, this.state.tabId, this.state.cdpQuality);
      const res = await this.bridge.callGuarded<{ result?: { data?: string; frame?: string }; data?: string }>('tool.browser.cdp', BROWSER_TAKEOVER_RPC_IDS.TOOL_BROWSER_CDP, { ...req });
      const b64 = res?.result?.data ?? res?.result?.frame ?? res?.data ?? '';
      if (typeof b64 === 'string' && b64.length > 0) {
        this.state = reduceMobileTakeoverState(this.state, { type: 'cdp_frame', dataUrl: `data:image/jpeg;base64,${b64}`, atMs: nowMs });
        return true;
      }
      return false;
    } catch (err) {
      const msg = err instanceof Error ? err.message : 'CDP_FRAME_ERROR';
      if (msg.includes('DM_OVERFLOW')) this.state = reduceMobileTakeoverState(this.state, { type: 'cdp_overflow' });
      else if (!msg.includes('DM_BUSY')) this.state = reduceMobileTakeoverState(this.state, { type: 'error', code: msg });
      return false;
    } finally { this.cdpPumpInFlight = false; }
  }

  sendBrowserAct(action: string, params: Record<string, unknown>): Promise<unknown> {
    return this.bridge.callGuarded('tool.browser.act', BROWSER_TAKEOVER_RPC_IDS.TOOL_BROWSER_ACT, {
      proj_id: this.state.projId, peer_id: this.state.peerId, tab_id: this.state.tabId, action, params,
    });
  }

  async openAfarRemoteDesk(input: OpenAfarRemoteDeskInput): Promise<{ ok: boolean; sessionId?: string; error?: string }> {
    const epoch = ++this.sessionEpoch;
    const g = typeof window !== 'undefined' ? (window as unknown as { bfHost?: { remoteDeskModalPresentation?: boolean }; __BF_TABLET_BOOT__?: unknown; screen?: { width?: number; height?: number }; devicePixelRatio?: number }) : undefined;
    const isModalNativeHost = Boolean(g?.bfHost?.remoteDeskModalPresentation || g?.__BF_TABLET_BOOT__);
    const ff: RemoteViewerFormFactor = input.viewerFormFactor ?? (isControlOnlyHost() ? 'phone' : 'desktop');
    this.viewerDeviceId = input.viewerDeviceId; this.viewerName = input.viewerName; this.viewerFormFactor = ff;
    const clip = resolveEffectiveClipboardSync({ requestedClipboardSync: Boolean(input.clipboardSync), vaultSensitiveActive: this.vaultClipboardGuarded, skipClipboardSync: input.skipClipboardSync });
    if (!(await this.refreshHostCapability(input.targetDeviceId))) return { ok: false, error: 'DM_PERM' };
    if (epoch !== this.sessionEpoch) return { ok: false, error: 'SESSION_CLOSED' };
    const dpr = g?.devicePixelRatio && g.devicePixelRatio > 0 ? g.devicePixelRatio : 1;
    const open = resolveDefaultRemoteOpenParams({ presentation: input.presentation, isModalNativeHost, viewerFormFactor: ff, displays: this.displays, screenWidth: Math.round((g?.screen?.width || 0) * dpr), screenHeight: Math.round((g?.screen?.height || 0) * dpr) });
    this.state = reduceMobileTakeoverState(this.state, { type: 'start_afar_standalone', targetDeviceId: input.targetDeviceId, hostDeviceName: input.hostDeviceName, presentation: open.presentation });
    return this.escalateToAfar({
      target_device_id: input.targetDeviceId, viewer_device_id: input.viewerDeviceId, viewer_name: input.viewerName,
      viewer_form_factor: ff, display_id: open.displayId, max_width: open.maxWidth, max_height: open.maxHeight,
      fps: open.fps, chroma444: false, no_cursor: open.noCursor, audio_down: true, audio_up: false,
      input_mode: 'human_exclusive', force_takeover: false, view_profile: open.viewProfile, clipboard_sync: clip.clipboardSync,
    }, input.rect ?? DEFAULT_MINI_RECT, open.presentation, { hostName: input.hostDeviceName, skipClipboardSync: clip.skipClipboardSync, epoch });
  }

  async escalateToAfar(
    req: DevRemoteSessionOpenReq, rect: BoundsRect, presentation?: AfarPresentationMode,
    ticketOpts?: { readonly hostName?: string; readonly skipClipboardSync?: boolean; readonly epoch?: number },
  ): Promise<{ ok: boolean; sessionId?: string; error?: string }> {
    const epoch = ticketOpts?.epoch ?? ++this.sessionEpoch;
    this.stopCdpFramePump();
    const resolvedPres: AfarPresentationMode = presentation ?? (req.view_profile === 'full' ? 'fullscreen' : this.state.presentation);
    const attempt = this.mediaLifecycle.beginAttempt(req.target_device_id);
    if (!(await this.refreshHostCapability(req.target_device_id))) return { ok: false, error: 'DM_PERM' };
    if (epoch !== this.sessionEpoch || !this.mediaLifecycle.isCurrentAttempt(attempt)) return { ok: false, error: 'STALE_TARGET_GENERATION' };
    this.state = reduceMobileTakeoverState(this.state, { type: 'escalate_afar_begin', presentation: resolvedPres });
    this.earlyNativeStreaming = false; this.earlyNativeMetrics = null; this.attachNativeListeners(epoch);
    const { session, nativeResult } = await this.bridge.openSessionAndAttach(req, rect, {
      hostName: ticketOpts?.hostName || this.state.hostDeviceName, presentation: resolvedPres,
      skipClipboardSync: ticketOpts?.skipClipboardSync ?? this.vaultClipboardGuarded, locale: isEn() ? 'en' : 'zh',
    });
    if (epoch !== this.sessionEpoch || !this.mediaLifecycle.isCurrentAttempt(attempt)) {
      this.detachNativeListeners(); void hostBridge.nativeRemoteDesk?.closeSession('stale_generation_abort').catch(() => undefined);
      if (session.session_id) await this.bridge.closeSession({ target_device_id: req.target_device_id, session_id: session.session_id, viewer_device_id: req.viewer_device_id, reason: 'stale_generation_abort' }).catch(() => undefined);
      return { ok: false, error: 'STALE_TARGET_GENERATION' };
    }
    if (!nativeResult.ok && (nativeResult.errorCode === BF_AFAR_VIEWER_UNAVAILABLE || nativeResult.error === BF_AFAR_VIEWER_UNAVAILABLE)) {
      this.detachNativeListeners(); this.state = reduceMobileTakeoverState(this.state, { type: 'viewer_unavailable', reason: nativeResult.error });
      return { ok: false, error: BF_AFAR_VIEWER_UNAVAILABLE };
    }
    if (!session.ok || !nativeResult.ok) {
      this.detachNativeListeners();
      if (session.ok && !nativeResult.ok && session.session_id) void this.bridge.closeSession({ target_device_id: req.target_device_id, session_id: session.session_id, viewer_device_id: req.viewer_device_id, reason: 'native_open_failed' }).catch(() => undefined);
      this.state = reduceMobileTakeoverState(this.state, { type: 'error', code: nativeResult.error ?? 'AFAR_OPEN_FAILED' });
      return { ok: false, error: nativeResult.error ?? 'AFAR_OPEN_FAILED' };
    }
    const effectivePres: AfarPresentationMode = nativeResult.presentation === 'fullscreen' || nativeResult.presentation === 'mini_centered' ? nativeResult.presentation : resolvedPres;
    this.mediaLifecycle.attach(session.session_id, attempt);
    this.hostCaps = extractRemoteDeskCapabilities(session); this.displays = session.displays;
    this.activeDisplayId = session.display_id; this.activeFps = session.fps;
    this.audioDown = session.audio_down; this.audioUp = Boolean(req.audio_up && this.hostCaps.audioUpAvailable);
    this.state = reduceMobileTakeoverState(this.state, {
      type: 'afar_opened', sessionId: session.session_id, inputMode: session.input_mode, presentation: effectivePres,
      viewProfile: nativeResult.viewProfile ?? session.view_profile ?? (effectivePres === 'fullscreen' ? 'full' : 'mini'),
      clipboardSync: Boolean(session.clipboard_sync ?? req.clipboard_sync), transportMode: session.transport_mode, cuaBorderState: session.cua_border_state,
    });
    if (this.earlyNativeMetrics) { this.state = reduceMobileTakeoverState(this.state, { type: 'afar_metrics', metrics: this.earlyNativeMetrics }); this.earlyNativeMetrics = null; }
    const initSt = String((nativeResult as { state?: unknown }).state ?? '').trim().toLowerCase();
    if (this.earlyNativeStreaming || initSt === 'streaming' || initSt === 'connected' || initSt === 'active' || initSt === 'ready') { this.earlyNativeStreaming = false; this.emitNativePushState('streaming'); }
    return { ok: true, sessionId: session.session_id };
  }

  async switchPresentationMode(
    presentation: AfarPresentationMode, opts?: { rect?: BoundsRect; skipClipboardSync?: boolean },
  ): Promise<SwitchPresentationModeResult> {
    const sid = this.state.afarSessionId;
    const viewProfile: RemoteViewProfile = presentation === 'fullscreen' ? 'full' : 'mini';
    const isHandshakePending = this.state.transport === 'escalating_afar' || this.state.afarState === 'starting' || this.state.afarState === 'wait_handshake';
    if (!sid) return { ok: false, session_id: '', presentation, view_profile: viewProfile, error: isHandshakePending ? 'SESSION_CONNECTING' : 'NO_ACTIVE_SESSION' };
    if (!this.state.targetDeviceId) return { ok: false, session_id: sid, presentation, view_profile: viewProfile, error: 'NO_ACTIVE_SESSION' };
    const disp = this.displays.find((d) => d.display_id === this.activeDisplayId) ?? this.displays.find((d) => d.is_primary) ?? this.displays[0];
    const isFull = presentation === 'fullscreen';
    const clip = resolveEffectiveClipboardSync({ requestedClipboardSync: this.state.clipboardSync, vaultSensitiveActive: this.vaultClipboardGuarded, skipClipboardSync: opts?.skipClipboardSync });
    const res = await this.bridge.switchPresentationMode({
      target_device_id: this.state.targetDeviceId, session_id: sid, presentation, display_id: disp?.display_id ?? this.activeDisplayId,
      max_width: isFull ? (disp?.width || 2560) : 1280, max_height: isFull ? (disp?.height || 1440) : 720,
      fps: isFull ? 60 : 30, input_mode: this.state.inputMode, audio_down: this.audioDown, audio_up: this.audioUp,
      clipboard_sync: clip.clipboardSync, rect: opts?.rect,
    });
    if (!res.ok) {
      const isUnavailableErr = res.errorCode === BF_AFAR_VIEWER_UNAVAILABLE || res.error === BF_AFAR_VIEWER_UNAVAILABLE;
      if (isUnavailableErr && isHandshakePending && Boolean(hostBridge.nativeRemoteDesk)) return { ok: false, session_id: sid, presentation, view_profile: viewProfile, error: 'SESSION_CONNECTING' };
      if (isUnavailableErr) this.state = reduceMobileTakeoverState(this.state, { type: 'viewer_unavailable', reason: res.error });
      return res;
    }
    this.activeDisplayId = res.display?.display_id ?? (disp?.display_id ?? this.activeDisplayId);
    this.activeFps = res.display?.fps ?? (isFull ? 60 : 30);
    this.state = reduceMobileTakeoverState(this.state, { type: 'set_presentation', presentation });
    this.state = reduceMobileTakeoverState(this.state, { type: 'clipboard_sync_updated', clipboardSync: clip.clipboardSync });
    return res;
  }

  syncPresentationFromNative(mode: AfarPresentationMode): void {
    if (this.state.presentation === mode) return;
    this.state = { ...this.state, presentation: mode, viewProfile: mode === 'fullscreen' ? 'full' : 'mini' };
  }
  async setDisplay(req: DevRemoteDisplaySetReq): Promise<void> { await this.bridge.setDisplay(req); this.activeDisplayId = req.display_id; this.activeMaxWidth = req.max_width; this.activeMaxHeight = req.max_height; this.activeFps = req.fps; }
  async applyDisplayProfile(opts: { maxWidth: number; maxHeight: number; fps: number }): Promise<void> {
    const res = await applyActiveDisplayProfileOp(this.getPopoverAdapter(), { displayId: this.activeDisplayId, ...opts, viewProfile: this.state.viewProfile });
    if (res.ok) { this.activeMaxWidth = opts.maxWidth; this.activeMaxHeight = opts.maxHeight; }
  }

  async setInputPolicy(
    inputMode: RemoteInputMode, opts?: { audioDown?: boolean; audioUp?: boolean; releaseModifiers?: boolean; clipboardSync?: boolean },
  ): Promise<void> {
    if (!this.state.afarSessionId) return;
    const audioDown = opts?.audioDown ?? this.audioDown; const audioUp = opts?.audioUp ?? this.audioUp;
    const guarded = buildClipboardGuardedInputPolicy({
      targetDeviceId: this.state.targetDeviceId, sessionId: this.state.afarSessionId, inputMode,
      audioDown, audioUp, requestedClipboardSync: opts?.clipboardSync ?? this.state.clipboardSync,
      vaultSensitiveActive: this.vaultClipboardGuarded, releaseModifiers: opts?.releaseModifiers,
    });
    this.audioDown = audioDown; this.audioUp = audioUp;
    await this.bridge.setInputPolicy(guarded.req);
    this.state = reduceMobileTakeoverState(this.state, { type: 'input_mode_updated', inputMode });
    this.state = reduceMobileTakeoverState(this.state, { type: 'clipboard_sync_updated', clipboardSync: Boolean(guarded.req.clipboard_sync) });
  }

  async setAudioDown(audioDown: boolean): Promise<void> { this.audioDown = audioDown; if (this.state.afarSessionId) await this.setInputPolicy(this.state.inputMode, { audioDown, audioUp: this.audioUp }); }
  async setAudioUp(audioUp: boolean): Promise<void> { this.audioUp = audioUp; if (this.state.afarSessionId) await this.setInputPolicy(this.state.inputMode, { audioDown: this.audioDown, audioUp }); }
  async requestHostPermissions(permission: RemoteDeskPermRequestKind = 'accessibility'): Promise<void> {
    if (!this.state.targetDeviceId) return;
    const status = await this.bridge.getStatus({ target_device_id: this.state.targetDeviceId, include_displays: false, request_permissions: true, permission }).catch(() => null);
    if (status) this.hostCaps = extractRemoteDeskCapabilities(status);
  }
  get isDesktopHost(): boolean { return hostBridge.hostPlatform === 'desktop'; }
  get isOverlayNativeHost(): boolean { return hostBridge.hostPlatform === 'harmonyos'; }
  get hasNativeSoftKeyboard(): boolean { return typeof hostBridge.nativeRemoteDesk?.setSoftKeyboard === 'function'; }
  get hasNativePushKey(): boolean { return typeof hostBridge.nativeRemoteDesk?.pushKey === 'function'; }
  setNativeSoftKeyboard(visible: boolean): Promise<unknown> { return hostBridge.nativeRemoteDesk?.setSoftKeyboard?.(visible).catch(() => undefined) ?? Promise.resolve(); }
  pushNativeKey(keys: string): Promise<unknown> { return hostBridge.nativeRemoteDesk?.pushKey?.(keys).catch(() => undefined) ?? Promise.resolve(); }
  async setClipboardSync(enabled: boolean, opts?: { vaultSensitiveActive?: boolean }): Promise<void> {
    if (opts?.vaultSensitiveActive !== undefined) this.vaultClipboardGuarded = opts.vaultSensitiveActive;
    if (this.state.afarSessionId) await this.setInputPolicy(this.state.inputMode, { clipboardSync: enabled });
  }
  async enforceVaultClipboardGuard(vaultSensitiveActive: boolean): Promise<void> {
    this.vaultClipboardGuarded = vaultSensitiveActive;
    if (vaultSensitiveActive && this.state.afarSessionId && this.state.clipboardSync) await this.setInputPolicy(this.state.inputMode, { clipboardSync: false });
  }
  async sendReleaseAll(): Promise<void> { await hostBridge.nativeRemoteDesk?.sendReleaseAll().catch(() => undefined); }
  async updateViewportBounds(rect: BoundsRect): Promise<void> { await hostBridge.nativeRemoteDesk?.updateBounds(rect).catch(() => undefined); }
  dismissViewerUnavailable(): void {
    if (this.state.errorCode !== BF_AFAR_VIEWER_UNAVAILABLE) return;
    this.sessionEpoch += 1; this.teardownNativeSession('viewer_unavailable');
    this.state = reduceMobileTakeoverState(this.state, { type: 'reset' });
  }
  async emergencyDisconnect(viewerDeviceId?: string): Promise<void> { return this.closeStandaloneAfar(viewerDeviceId || this.viewerDeviceId || 'viewer', 'emergency_disconnect'); }

  async handBackTakeover(viewerDeviceId: string, note?: string): Promise<void> {
    this.sessionEpoch += 1; this.stopCdpFramePump(); this.detachNativeListeners(); this.mediaLifecycle.invalidateAttempt();
    const { projId, tabId, todoId, afarSessionId, targetDeviceId } = this.state;
    this.state = reduceMobileTakeoverState(this.state, { type: 'hand_back_begin' });
    try {
      if (afarSessionId) await this.bridge.closeSession({ target_device_id: targetDeviceId, session_id: afarSessionId, viewer_device_id: viewerDeviceId, reason: 'hand_back' });
      if (todoId) await this.bridge.callGuarded('tool.browser.takeover.resolve', BROWSER_TAKEOVER_RPC_IDS.TOOL_BROWSER_TAKEOVER_RESOLVE, { ...buildAtomicHandBackReq({ projId, tabId, todoId, note }) });
      await hostBridge.triggerHaptic?.('success').catch(() => undefined);
    } finally { this.state = reduceMobileTakeoverState(this.state, { type: 'reset' }); }
  }

  async closeServerSessionPreserveBanner(viewerDeviceId: string, reason: string): Promise<void> {
    this.sessionEpoch += 1; this.stopCdpFramePump(); this.detachNativeListeners(); this.mediaLifecycle.invalidateAttempt();
    const { afarSessionId, targetDeviceId } = this.state;
    if (this.state.errorCode !== BF_AFAR_VIEWER_UNAVAILABLE && this.state.afarState !== 'disconnected_by_policy') {
      this.state = { ...this.state, transport: this.state.transport === 'idle' ? 'afar_hevc' : this.state.transport, afarSessionId: null, afarState: 'crashed', metrics: null, errorCode: this.state.errorCode || reason };
    }
    if (afarSessionId && targetDeviceId) {
      await this.bridge.closeSession({ target_device_id: targetDeviceId, session_id: afarSessionId, viewer_device_id: viewerDeviceId || this.viewerDeviceId || 'viewer', reason }).catch(() => undefined);
    }
  }

  async closeStandaloneAfar(viewerDeviceId: string, reason = 'user_close'): Promise<void> {
    const { afarSessionId, targetDeviceId } = this.state;
    this.sessionEpoch += 1; this.earlyNativeStreaming = false; this.earlyNativeMetrics = null; this.stopCdpFramePump(); this.detachNativeListeners(); this.mediaLifecycle.invalidateAttempt();
    this.state = reduceMobileTakeoverState(this.state, { type: 'reset' });
    const teardown = (afarSessionId ? this.bridge.closeSession({ target_device_id: targetDeviceId, session_id: afarSessionId, viewer_device_id: viewerDeviceId, reason })
      : Promise.allSettled([this.sendReleaseAll(), hostBridge.nativeRemoteDesk?.closeSession(reason)])).catch(() => undefined);
    let timer: ReturnType<typeof setTimeout> | undefined;
    await Promise.race([teardown, new Promise<void>((r) => { timer = setTimeout(r, 2000); })]).finally(() => { if (timer !== undefined) clearTimeout(timer); });
  }

  async refreshMobileVaultGrants(): Promise<readonly MobileVaultGrantRecord[]> {
    this.grantsLoading = true;
    try { return (this.mobileGrants = await refreshMobileVaultGrantsOp((desc) => invokeRemoteDeskRpc(desc), (botId) => workspaceStore.bots.find((b) => b.id === botId)?.name?.trim() ?? '')); } finally { this.grantsLoading = false; }
  }
  async revokeMobileVaultGrant(grant: MobileVaultGrantRecord): Promise<void> {
    await revokeMobileVaultGrantOp((desc) => invokeRemoteDeskRpc(desc), grant);
    this.mobileGrants = this.mobileGrants.filter((g) => g.grant_id !== grant.grant_id);
  }
  grantVaultLease30m(input: GrantVaultLease30mInput): Promise<GrantVaultLease30mResult> { return grantVaultLease30mOp((desc) => invokeRemoteDeskRpc(desc), input); }
}
export const remoteDeskStore = new RemoteDeskStore();
export function handleHostLifecycleTransition(state: MobileAppLifecycleState): EmergencyKillReceipt | null { return remoteDeskStore.handleHostLifecycleTransition(state); }

import { pasteboard } from '@kit.BasicServicesKit';
import { OhosAfarHudOverlay } from './OhosAfarHudOverlay';
import { OhosDisplayInfo, OhosOrientationMode, OhosRemoteDeskBridge, OhosTouchMode } from './OhosRemoteDeskBridge';
import { mapOhosKeyCodeToHidUsage, mapOhosPointToNormalizedVideo, OhosStageRect } from './OhosUnifiedVideoStage';

const MAX_LOCAL_PASTE_BYTES: number = 8192;

export interface OhosAfarStageHostDelegate {
  getUi: () => OhosAfarStageUiState;
  patchUi: (mutator: (u: OhosAfarStageUiState) => void) => void;
  getBridge: () => OhosRemoteDeskBridge | null;
  setKeyboardShiftVp: (shiftVp: number) => void;
  dismissCapsule: () => void;
  triggerHaptic: (style: string) => void;
  showToast: (text: string) => void;
  onTouchModeToast: (mode: OhosTouchMode) => void;
  onOrientationApplied: (mode: OhosOrientationMode) => void;
  exitToMini: () => void;
  disconnect: () => void;
  emitDisplaySet: (displayId: number, maxW: number, maxH: number, fps: number) => void;
}

export function createOhosAfarStageCallbacks(host: OhosAfarStageHostDelegate): OhosAfarStageCallbacks {
  let lastHoldNx = 0.5;
  let lastHoldNy = 0.5;
  const pasteLocal = async (): Promise<void> => {
    const zh = host.getUi().useChineseUI;
    try {
      const data = await pasteboard.getSystemPasteboard().getData();
      const text = data.getPrimaryText() ?? '';
      if (text.length === 0) { host.showToast(zh ? '手机剪贴板为空' : 'Phone clipboard is empty'); return; }
      if (text.length > MAX_LOCAL_PASTE_BYTES) { host.showToast(zh ? '剪贴板超过 8KB，请分段粘贴' : 'Clipboard exceeds 8KB limit'); return; }
      host.getBridge()?.pushText(text);
      host.triggerHaptic('light');
      host.showToast(zh ? '已粘贴手机文本' : 'Pasted phone text');
    } catch (_err) { host.showToast(zh ? '无法读取手机剪贴板' : 'Cannot read phone clipboard'); }
  };
  return {
    onRawTouch: (cid: number, phase: number, nx: number, ny: number, px: number, py: number, _cnt: number, nowMs: number) => {
      if (host.getUi().capsuleVisible && phase === 0) host.dismissCapsule();
      if (phase === 0 || phase === 1) { lastHoldNx = nx; lastHoldNy = ny; }
      host.getBridge()?.feedGestureTouch(cid, phase, nx, ny, px, py, nowMs);
    },
    onRawKey: (hid: number, down: boolean) => { host.getBridge()?.pushKey(hid, down); },
    onToggleIme: () => {
      const next = !host.getUi().imeVisible;
      host.patchUi((u) => { u.imeVisible = next; if (!next) u.kbShifted = false; });
      if (!next) host.setKeyboardShiftVp(0);
    },
    onToggleKbPan: () => {
      const next = !host.getUi().kbShifted;
      host.patchUi((u) => { u.kbShifted = next; });
      host.setKeyboardShiftVp(next ? Math.round(host.getUi().viewportH * 0.28) : 0);
    },
    onSendShortcut: (keys: string) => { host.getBridge()?.pushShortcutChord(keys); host.triggerHaptic('light'); },
    onPasteLocalClipboard: () => { void pasteLocal(); },
    onCapsuleCopy: () => {
      host.dismissCapsule();
      host.getBridge()?.pushShortcutChord(host.getUi().isMacHost ? 'Cmd+C' : 'Ctrl+C');
      host.triggerHaptic('light');
    },
    onCapsuleRightClick: () => {
      host.dismissCapsule();
      host.getBridge()?.pushMouseBtn(1, true, lastHoldNx, lastHoldNy);
      host.getBridge()?.pushMouseBtn(1, false, lastHoldNx, lastHoldNy);
      host.triggerHaptic('light');
    },
    onDismissCapsule: () => { host.dismissCapsule(); },
    onSetAudio: (down: boolean, up: boolean) => {
      void host.getBridge()?.setAudio(down, up).then((r) => {
        if (r.ok) host.patchUi((u) => { u.audioDown = down; u.audioUp = up; });
      });
    },
    onSelectDisplay: (displayId: number, maxW: number, maxH: number, fps: number) => {
      host.patchUi((u) => { u.activeDisplayId = displayId; u.activeMaxWidth = maxW; u.activeMaxHeight = maxH; u.activeFps = fps; });
      host.emitDisplaySet(displayId, maxW, maxH, fps);
    },
    onSetTouchMode: (mode: OhosTouchMode) => {
      const res = host.getBridge()?.setTouchMode(mode);
      if (res?.ok) {
        host.patchUi((u) => { u.touchMode = mode; u.cursorVisible = mode === 'trackpad'; });
        host.onTouchModeToast(mode);
      }
    },
    onToggleOrientation: () => {
      const next: OhosOrientationMode = host.getUi().orientationMode === 'landscape' ? 'auto' : 'landscape';
      host.patchUi((u) => { u.orientationMode = next; });
      host.onOrientationApplied(next);
    },
    onExitToMini: () => { host.exitToMini(); },
    onDisconnect: () => { host.disconnect(); },
    onCommitImeText: (text: string) => { host.getBridge()?.pushText(text); },
    onSendBackspace: () => { host.getBridge()?.pushShortcutChord('Backspace'); },
    onSendReturn: () => { host.getBridge()?.pushShortcutChord('Return'); },
  };
}

export interface OhosAfarStageUiState {
  renderRect: OhosStageRect;
  viewportW: number;
  viewportH: number;
  safeTop: number;
  safeBottom: number;
  useChineseUI: boolean;
  isMacHost: boolean;
  audioDown: boolean;
  audioUp: boolean;
  audioUpAvailable: boolean;
  touchMode: OhosTouchMode;
  orientationMode: OhosOrientationMode;
  activeDisplayId: number;
  activeMaxWidth: number;
  activeMaxHeight: number;
  activeFps: number;
  displays: Array<OhosDisplayInfo>;
  metricsSummary: string;
  imeVisible: boolean;
  kbShifted: boolean;
  secInputActive: boolean;
  toastText: string;
  holdRingVisible: boolean;
  holdRingProgress: number;
  holdRingX: number;
  holdRingY: number;
  capsuleVisible: boolean;
  capsuleX: number;
  capsuleY: number;
  cursorVisible: boolean;
  cursorNx: number;
  cursorNy: number;
}

export interface OhosAfarStageCallbacks {
  onRawTouch: (contactId: number, phase: number, nx: number, ny: number, px: number, py: number, activeCount: number, nowMs: number) => void;
  onRawKey: (hidUsage: number, down: boolean) => void;
  onToggleIme: () => void;
  onToggleKbPan: () => void;
  onSendShortcut: (keys: string) => void;
  onPasteLocalClipboard: () => void;
  onCapsuleCopy: () => void;
  onCapsuleRightClick: () => void;
  onDismissCapsule: () => void;
  onSetAudio: (down: boolean, up: boolean) => void;
  onSelectDisplay: (displayId: number, maxW: number, maxH: number, fps: number) => void;
  onSetTouchMode: (mode: OhosTouchMode) => void;
  onToggleOrientation: () => void;
  onExitToMini: () => void;
  onDisconnect: () => void;
  onCommitImeText: (text: string) => void;
  onSendBackspace: () => void;
  onSendReturn: () => void;
}

export function createDefaultOhosAfarStageUiState(): OhosAfarStageUiState {
  return {
    renderRect: { x: 0, y: 0, width: 388, height: 218 },
    viewportW: 388, viewportH: 844, safeTop: 0, safeBottom: 0,
    useChineseUI: true, isMacHost: true, audioDown: true, audioUp: false, audioUpAvailable: false,
    touchMode: 'direct_mouse', orientationMode: 'auto',
    activeDisplayId: 0, activeMaxWidth: 0, activeMaxHeight: 0, activeFps: 60,
    displays: [], metricsSummary: '', imeVisible: false, kbShifted: false,
    secInputActive: false, toastText: '',
    holdRingVisible: false, holdRingProgress: 0, holdRingX: 0, holdRingY: 0,
    capsuleVisible: false, capsuleX: 0, capsuleY: 0,
    cursorVisible: false, cursorNx: 0.5, cursorNy: 0.5,
  };
}

export function cloneOhosAfarStageUiState(cur: OhosAfarStageUiState): OhosAfarStageUiState {
  return {
    renderRect: cur.renderRect, viewportW: cur.viewportW, viewportH: cur.viewportH,
    safeTop: cur.safeTop, safeBottom: cur.safeBottom,
    useChineseUI: cur.useChineseUI, isMacHost: cur.isMacHost,
    audioDown: cur.audioDown, audioUp: cur.audioUp, audioUpAvailable: cur.audioUpAvailable,
    touchMode: cur.touchMode, orientationMode: cur.orientationMode,
    activeDisplayId: cur.activeDisplayId, activeMaxWidth: cur.activeMaxWidth,
    activeMaxHeight: cur.activeMaxHeight, activeFps: cur.activeFps,
    displays: cur.displays, metricsSummary: cur.metricsSummary,
    imeVisible: cur.imeVisible, kbShifted: cur.kbShifted,
    secInputActive: cur.secInputActive, toastText: cur.toastText,
    holdRingVisible: cur.holdRingVisible, holdRingProgress: cur.holdRingProgress,
    holdRingX: cur.holdRingX, holdRingY: cur.holdRingY,
    capsuleVisible: cur.capsuleVisible, capsuleX: cur.capsuleX, capsuleY: cur.capsuleY,
    cursorVisible: cur.cursorVisible, cursorNx: cur.cursorNx, cursorNy: cur.cursorNy,
  };
}

/**
 * Native ArkUI Stage-2 Fullscreen Stage (`zIndex(6)` above the unified `XComponent` & `Web`).
 * - Single-entrypoint raw `onTouch` -> `af_mob_gesture` (0 hardcoded `y<=safeTop+56` macOS menu
 *   occlusion, 0 popover click-through, 0 ArkWeb touch stealing, 0 pinch/pan wheel collision!).
 * - Renders native 0.30s..0.90s liquid hold-ring, `[ 复制 | 右键 ]` selection capsule, virtual
 *   trackpad cursor indicator, secure-input yellow glass banner, and `OhosAfarHudOverlay`.
 */
@Component
export struct OhosAfarFullscreenStage {
  @Prop ui: OhosAfarStageUiState = createDefaultOhosAfarStageUiState();
  callbacks: OhosAfarStageCallbacks | null = null;

  private dispatchRawTouch(ev: TouchEvent): void {
    const cb = this.callbacks;
    if (cb === null) return;
    const phase = ev.type === TouchType.Down ? 0 : ev.type === TouchType.Move ? 1 : ev.type === TouchType.Up ? 2 : 3;
    const nowMs = Date.now();
    const activeCount = ev.touches.length;
    for (let i = 0; i < ev.changedTouches.length; i += 1) {
      const t = ev.changedTouches[i];
      const cid = Math.abs(Math.floor(t.id)) % 10;
      const mapped = mapOhosPointToNormalizedVideo(t.x, t.y, this.ui.renderRect);
      if (mapped === null && phase !== 2 && phase !== 3) {
        if (this.ui.touchMode === 'trackpad') {
          const nx = Math.max(0, Math.min(1, t.x / Math.max(1, this.ui.viewportW)));
          const ny = Math.max(0, Math.min(1, t.y / Math.max(1, this.ui.viewportH)));
          cb.onRawTouch(cid, phase, nx, ny, t.x, t.y, activeCount, nowMs);
        }
        continue;
      }
      cb.onRawTouch(cid, phase, mapped !== null ? mapped.nx : 0, mapped !== null ? mapped.ny : 0, t.x, t.y, activeCount, nowMs);
    }
  }

  private dispatchRawKey(ev: KeyEvent): void {
    if (this.callbacks === null || ev.keyCode === 2) return;
    const hid = mapOhosKeyCodeToHidUsage(ev.keyCode);
    if (hid > 0) this.callbacks.onRawKey(hid, ev.type === KeyType.Down);
  }

  build() {
    Stack({ alignContent: Alignment.Top }) {
      Column()
        .width('100%')
        .height('100%')
        .backgroundColor(Color.Transparent)
        .onTouch((ev: TouchEvent) => { this.dispatchRawTouch(ev); })
        .onKeyEvent((ev: KeyEvent) => { this.dispatchRawKey(ev); })

      if (this.ui.cursorVisible && this.ui.touchMode === 'trackpad') {
        Column()
          .width(12).height(12).borderRadius(6)
          .backgroundColor('#E6FFFFFF')
          .border({ width: 1.5, color: '#AA000000' })
          .position({
            x: this.ui.renderRect.x + this.ui.cursorNx * this.ui.renderRect.width - 6,
            y: this.ui.renderRect.y + this.ui.cursorNy * this.ui.renderRect.height - 6,
          })
          .hitTestBehavior(HitTestMode.None)
      }

      if (this.ui.holdRingVisible) {
        Progress({ value: Math.max(0, Math.min(100, Math.round(this.ui.holdRingProgress * 100))), total: 100, type: ProgressType.Ring })
          .width(52).height(52)
          .color(this.ui.holdRingProgress >= 0.99 ? '#FFE45C' : '#F0FFFFFF')
          .backgroundColor('#3DFFFFFF')
          .style({ strokeWidth: 3 })
          .position({ x: this.ui.holdRingX - 26, y: this.ui.holdRingY - 26 })
          .hitTestBehavior(HitTestMode.None)
      }

      if (this.ui.capsuleVisible) {
        Row({ space: 6 }) {
          Button(this.ui.useChineseUI ? '复制' : 'Copy')
            .height(30).fontSize(12).fontColor('#F5FFFFFF').backgroundColor('#1AFFFFFF').borderRadius(15)
            .onClick(() => { this.callbacks?.onCapsuleCopy(); })
          Button(this.ui.useChineseUI ? '右键' : 'Right-Click')
            .height(30).fontSize(12).fontColor('#FFE45C').backgroundColor('#26FFE45C').borderRadius(15)
            .onClick(() => { this.callbacks?.onCapsuleRightClick(); })
        }
        .padding({ left: 8, right: 8, top: 5, bottom: 5 })
        .borderRadius(18)
        .backgroundColor('#C0161820')
        .backdropBlur(20)
        .border({ width: 1, color: '#38FFFFFF' })
        .position({
          x: Math.max(12, Math.min(Math.max(12, this.ui.viewportW - 156), this.ui.capsuleX - 72)),
          y: Math.max(this.ui.safeTop + 56, this.ui.capsuleY - 58),
        })
      }

      if (this.ui.secInputActive) {
        Text(
          this.ui.useChineseUI
            ? (this.ui.isMacHost ? 'Mac 处于安全输入状态（本地输入零记录）' : '电脑处于安全输入状态（本地输入零记录）')
            : (this.ui.isMacHost ? 'Mac Secure Input active (zero keystroke logging)' : 'Host Secure Input active (zero keystroke logging)'),
        )
          .fontSize(12).fontColor('#FFE45C')
          .padding({ left: 14, right: 14, top: 7, bottom: 7 })
          .borderRadius(16).backgroundColor('#CC262210').backdropBlur(18)
          .border({ width: 1, color: '#66FFE45C' })
          .margin({ top: this.ui.safeTop + 12 })
          .hitTestBehavior(HitTestMode.None)
      } else if (this.ui.toastText.length > 0) {
        Text(this.ui.toastText)
          .fontSize(12).fontColor('#F5FFFFFF')
          .padding({ left: 14, right: 14, top: 7, bottom: 7 })
          .borderRadius(16).backgroundColor('#B8161820').backdropBlur(18)
          .border({ width: 1, color: '#33FFFFFF' })
          .margin({ top: this.ui.safeTop + 12 })
          .hitTestBehavior(HitTestMode.None)
      }

      OhosAfarHudOverlay({
        useChineseUI: this.ui.useChineseUI,
        isMacHost: this.ui.isMacHost,
        audioDown: this.ui.audioDown,
        audioUp: this.ui.audioUp,
        audioUpAvailable: this.ui.audioUpAvailable,
        touchMode: this.ui.touchMode,
        orientationMode: this.ui.orientationMode,
        activeDisplayId: this.ui.activeDisplayId,
        activeMaxWidth: this.ui.activeMaxWidth,
        activeMaxHeight: this.ui.activeMaxHeight,
        activeFps: this.ui.activeFps,
        displays: this.ui.displays,
        metricsSummary: this.ui.metricsSummary,
        imeVisible: this.ui.imeVisible,
        kbShifted: this.ui.kbShifted,
        viewportW: this.ui.viewportW,
        viewportH: this.ui.viewportH,
        safeTop: this.ui.safeTop,
        safeBottom: this.ui.safeBottom,
        onToggleIme: () => { this.callbacks?.onToggleIme(); },
        onToggleKbPan: () => { this.callbacks?.onToggleKbPan(); },
        onSendShortcut: (k: string) => { this.callbacks?.onSendShortcut(k); },
        onPasteLocalClipboard: () => { this.callbacks?.onPasteLocalClipboard(); },
        onSetAudio: (d: boolean, u: boolean) => { this.callbacks?.onSetAudio(d, u); },
        onSelectDisplay: (id: number, w: number, h: number, fps: number) => { this.callbacks?.onSelectDisplay(id, w, h, fps); },
        onSetTouchMode: (m: OhosTouchMode) => { this.callbacks?.onSetTouchMode(m); },
        onToggleOrientation: () => { this.callbacks?.onToggleOrientation(); },
        onExitToMini: () => { this.callbacks?.onExitToMini(); },
        onDisconnect: () => { this.callbacks?.onDisconnect(); },
        onCommitImeText: (t: string) => { this.callbacks?.onCommitImeText(t); },
        onSendBackspace: () => { this.callbacks?.onSendBackspace(); },
        onSendReturn: () => { this.callbacks?.onSendReturn(); },
      })
    }
    .width('100%')
    .height('100%')
  }
}

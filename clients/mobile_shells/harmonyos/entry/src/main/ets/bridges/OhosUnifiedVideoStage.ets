import { window } from '@kit.ArkUI';

export type OhosVideoStageKind = 'none' | 'h264' | 'afar';
export type OhosPresentationMode = 'mini_centered' | 'fullscreen';

export interface OhosStageRect {
  x: number;
  y: number;
  width: number;
  height: number;
}

export interface OhosNormPoint {
  nx: number;
  ny: number;
}

export interface OhosVideoStageSnapshot {
  visible: boolean;
  kind: OhosVideoStageKind;
  presentationMode: OhosPresentationMode;
  renderRect: OhosStageRect;
  videoWidth: number;
  videoHeight: number;
  zoom: number;
  panX: number;
  panY: number;
  keyboardShiftVp: number;
}

export const OHOS_STAGE_MIN_ZOOM: number = 1.0;
export const OHOS_STAGE_MAX_ZOOM: number = 4.0;

/**
 * Pure aspect-fit + pinch-zoom/pan layout calculator (shared by Stage-1 mini & Stage-2 fullscreen).
 * Guarantees a 16:9 desktop stream NEVER stretches vertically to portrait 1260x2844 (BF-1071).
 */
export function computeOhosAspectFitRect(
  container: OhosStageRect,
  videoW: number,
  videoH: number,
  zoom: number,
  panX: number,
  panY: number,
): OhosStageRect {
  const cw = container.width > 1 ? container.width : 388;
  const ch = container.height > 1 ? container.height : 844;
  const vw = videoW > 1 ? videoW : 1920;
  const vh = videoH > 1 ? videoH : 1080;

  const scale = Math.min(cw / vw, ch / vh);
  const baseW = vw * scale;
  const baseH = vh * scale;
  const clampedZoom = Math.max(OHOS_STAGE_MIN_ZOOM, Math.min(OHOS_STAGE_MAX_ZOOM, Number.isFinite(zoom) ? zoom : 1.0));
  const drawW = baseW * clampedZoom;
  const drawH = baseH * clampedZoom;

  const maxPanX = Math.max(0, (drawW - cw) / 2);
  const maxPanY = Math.max(0, (drawH - ch) / 2);
  const clampedPanX = Math.max(-maxPanX, Math.min(maxPanX, Number.isFinite(panX) ? panX : 0));
  const clampedPanY = Math.max(-maxPanY, Math.min(maxPanY, Number.isFinite(panY) ? panY : 0));

  return {
    x: Math.round((container.x + (cw - drawW) / 2 + clampedPanX) * 100) / 100,
    y: Math.round((container.y + (ch - drawH) / 2 + clampedPanY) * 100) / 100,
    width: Math.round(drawW * 100) / 100,
    height: Math.round(drawH * 100) / 100,
  };
}

/**
 * Maps a touch/pointer coordinate (vp) onto normalized [0, 1] remote desktop coordinates
 * relative to the exact rendered aspect-fit + zoomed video rect. Returns null in letterbox bars.
 */
export function mapOhosPointToNormalizedVideo(
  px: number,
  py: number,
  videoRect: OhosStageRect,
): OhosNormPoint | null {
  if (videoRect.width <= 1 || videoRect.height <= 1) return null;
  if (px < videoRect.x || px > videoRect.x + videoRect.width) return null;
  if (py < videoRect.y || py > videoRect.y + videoRect.height) return null;
  const nx = Math.max(0, Math.min(1, (px - videoRect.x) / videoRect.width));
  const ny = Math.max(0, Math.min(1, (py - videoRect.y) / videoRect.height));
  return { nx: nx, ny: ny };
}

/**
 * Legacy helper retained for unit-test compatibility; native ArkUI Stage-2 (`OhosAfarFullscreenStage`)
 * relies on real ArkUI sibling hit-testing with zero hardcoded top-strip occlusion.
 */
export function isPointInOhosHudGuardZone(
  px: number,
  py: number,
  viewportW: number,
  safeTopVp: number,
  presentationMode: string,
): boolean {
  if (presentationMode !== 'fullscreen') return false;
  const topGuard = Math.max(64, safeTopVp + 56);
  return py <= topGuard && px >= 0 && px <= Math.max(320, viewportW);
}

/**
 * Maps HarmonyOS KeyEvent keyCode (ohos.multimodalInput.keyCode) to standard USB HID usage ID.
 */
export function mapOhosKeyCodeToHidUsage(keyCode: number): number {
  if (keyCode >= 2017 && keyCode <= 2042) return 0x04 + (keyCode - 2017); // A..Z
  if (keyCode === 2000) return 0x27; // 0
  if (keyCode >= 2001 && keyCode <= 2009) return 0x1e + (keyCode - 2001); // 1..9
  if (keyCode === 2054) return 0x28; // Enter
  if (keyCode === 2070) return 0x29; // Escape
  if (keyCode === 2055) return 0x2a; // Backspace
  if (keyCode === 2049) return 0x2b; // Tab
  if (keyCode === 2050) return 0x2c; // Space
  if (keyCode === 2012) return 0x52; // Up
  if (keyCode === 2013) return 0x51; // Down
  if (keyCode === 2014) return 0x50; // Left
  if (keyCode === 2015) return 0x4f; // Right
  if (keyCode === 2071) return 0x4c; // Forward Delete
  if (keyCode === 2047) return 0xe1; // Left Shift
  if (keyCode === 2048) return 0xe5; // Right Shift
  if (keyCode === 2072) return 0xe0; // Left Ctrl
  if (keyCode === 2073) return 0xe4; // Right Ctrl
  if (keyCode === 2045) return 0xe2; // Left Alt
  if (keyCode === 2046) return 0xe6; // Right Alt
  if (keyCode === 2076) return 0xe3; // Left Meta
  if (keyCode === 2077) return 0xe7; // Right Meta
  return 0;
}

/**
 * BF-1077 + BF-1121: Single unified HarmonyOS native video stage state machine.
 * Shares ONE `XComponent` across Stage-1 mini & Stage-2 fullscreen (0ms flicker),
 * supports aspect-fit + keyboard avoidance shift + preferred orientation switching.
 */
export class OhosUnifiedVideoStage {
  private surfaceId: string = '';
  private activeKind: OhosVideoStageKind = 'none';
  private presentationMode: OhosPresentationMode = 'mini_centered';
  private viewportW: number = 388;
  private viewportH: number = 844;
  private videoW: number = 1920;
  private videoH: number = 1080;
  private miniRect: OhosStageRect | null = null;
  private zoom: number = 1.0;
  private panX: number = 0;
  private panY: number = 0;
  private keyboardShiftVp: number = 0;
  private immersiveActive: boolean = false;
  private orientationMode: string = 'auto';

  private onEvictH264: (() => void) | null = null;
  private onEvictAfar: (() => void) | null = null;
  private onSurfaceBound: ((kind: OhosVideoStageKind, surfaceId: string) => void) | null = null;
  private onSurfaceUnbound: ((kind: OhosVideoStageKind) => void) | null = null;
  private onChange: ((snap: OhosVideoStageSnapshot) => void) | null = null;

  setHooks(
    onEvictH264: () => void,
    onEvictAfar: () => void,
    onSurfaceBound: (kind: OhosVideoStageKind, surfaceId: string) => void,
    onSurfaceUnbound: (kind: OhosVideoStageKind) => void,
    onChange: (snap: OhosVideoStageSnapshot) => void,
  ): void {
    this.onEvictH264 = onEvictH264;
    this.onEvictAfar = onEvictAfar;
    this.onSurfaceBound = onSurfaceBound;
    this.onSurfaceUnbound = onSurfaceUnbound;
    this.onChange = onChange;
  }

  getSurfaceId(): string { return this.surfaceId; }
  getActiveKind(): OhosVideoStageKind { return this.activeKind; }
  getPresentationMode(): OhosPresentationMode { return this.presentationMode; }
  isVisible(): boolean { return this.activeKind !== 'none'; }
  isAfarActive(): boolean { return this.activeKind === 'afar'; }
  isAfarFullscreen(): boolean { return this.activeKind === 'afar' && this.presentationMode === 'fullscreen'; }

  bindSurfaceId(surfaceId: string): void {
    this.surfaceId = surfaceId;
    if (this.activeKind !== 'none' && surfaceId.length > 0 && this.onSurfaceBound !== null) {
      this.onSurfaceBound(this.activeKind, surfaceId);
    }
  }

  unbindSurfaceId(): void {
    const prevKind = this.activeKind;
    this.surfaceId = '';
    if (prevKind !== 'none' && this.onSurfaceUnbound !== null) {
      this.onSurfaceUnbound(prevKind);
    }
  }

  activate(kind: 'h264' | 'afar', mode?: OhosPresentationMode): void {
    if (this.activeKind === 'h264' && kind !== 'h264' && this.onEvictH264 !== null) {
      this.onEvictH264();
    } else if (this.activeKind === 'afar' && kind !== 'afar' && this.onEvictAfar !== null) {
      this.onEvictAfar();
    }
    this.activeKind = kind;
    if (mode !== undefined) {
      this.presentationMode = mode;
    }
    if (this.surfaceId.length > 0 && this.onSurfaceBound !== null) {
      this.onSurfaceBound(kind, this.surfaceId);
    }
    this.emitChange();
  }

  deactivate(kind: 'h264' | 'afar' | 'all'): void {
    if (kind !== 'all' && this.activeKind !== kind) return;
    const prev = this.activeKind;
    this.activeKind = 'none';
    this.presentationMode = 'mini_centered';
    this.miniRect = null;
    this.zoom = 1.0;
    this.panX = 0;
    this.panY = 0;
    this.keyboardShiftVp = 0;
    if (prev !== 'none' && this.onSurfaceUnbound !== null) {
      this.onSurfaceUnbound(prev);
    }
    this.emitChange();
  }

  setViewportSize(width: number, height: number): void {
    const w = width > 1 ? width : this.viewportW;
    const h = height > 1 ? height : this.viewportH;
    if (Math.abs(w - this.viewportW) < 0.5 && Math.abs(h - this.viewportH) < 0.5) return;
    this.viewportW = w;
    this.viewportH = h;
    this.emitChange();
  }

  setVideoSize(width: number, height: number): void {
    if (width <= 1 || height <= 1) return;
    if (this.videoW === width && this.videoH === height) return;
    this.videoW = width;
    this.videoH = height;
    this.emitChange();
  }

  setMiniRect(rect: OhosStageRect): void {
    const x = Math.max(0, Math.min(this.viewportW, Math.round(rect.x)));
    const y = Math.max(0, Math.min(this.viewportH, Math.round(rect.y)));
    const rw = Math.max(0, Math.min(Math.round(this.viewportW - x), Math.round(rect.width)));
    const rh = Math.max(0, Math.min(Math.round(this.viewportH - y), Math.round(rect.height)));
    if (rw > 1 && rh > 1) {
      this.miniRect = { x: x, y: y, width: rw, height: rh };
      this.emitChange();
    }
  }

  setPresentationMode(mode: OhosPresentationMode): void {
    this.presentationMode = mode;
    if (mode === 'mini_centered') {
      this.zoom = 1.0;
      this.panX = 0;
      this.panY = 0;
      this.keyboardShiftVp = 0;
    }
    this.emitChange();
  }

  setZoomPan(zoom: number, panX: number, panY: number): void {
    const nextZoom = Math.max(OHOS_STAGE_MIN_ZOOM, Math.min(OHOS_STAGE_MAX_ZOOM, zoom));
    this.zoom = nextZoom;
    this.panX = nextZoom <= 1.001 ? 0 : panX;
    this.panY = nextZoom <= 1.001 ? 0 : panY;
    this.emitChange();
  }

  setKeyboardShiftVp(shiftVp: number): void {
    const next = Math.max(0, Math.min(Math.round(this.viewportH * 0.45), Math.round(shiftVp)));
    if (next === this.keyboardShiftVp) return;
    this.keyboardShiftVp = next;
    this.emitChange();
  }

  resetZoomPan(): void {
    this.zoom = 1.0;
    this.panX = 0;
    this.panY = 0;
    this.keyboardShiftVp = 0;
    this.emitChange();
  }

  getSnapshot(): OhosVideoStageSnapshot {
    const isFull = this.presentationMode === 'fullscreen' || this.activeKind === 'h264';
    const container: OhosStageRect = (!isFull && this.miniRect !== null)
      ? this.miniRect
      : { x: 0, y: 0, width: this.viewportW, height: this.viewportH };
    const effectiveZoom = isFull ? this.zoom : 1.0;
    const effectivePanX = isFull ? this.panX : 0;
    const effectivePanY = isFull ? this.panY : 0;
    const rect = computeOhosAspectFitRect(
      container, this.videoW, this.videoH, effectiveZoom, effectivePanX, effectivePanY,
    );
    const shift = isFull ? this.keyboardShiftVp : 0;
    return {
      visible: this.activeKind !== 'none',
      kind: this.activeKind,
      presentationMode: this.presentationMode,
      renderRect: shift > 0 ? { x: rect.x, y: rect.y - shift, width: rect.width, height: rect.height } : rect,
      videoWidth: this.videoW,
      videoHeight: this.videoH,
      zoom: effectiveZoom,
      panX: effectivePanX,
      panY: effectivePanY,
      keyboardShiftVp: shift,
    };
  }

  async applyImmersiveWindowState(win: window.Window | null, fullscreen: boolean): Promise<void> {
    if (win === null) return;
    if (fullscreen === this.immersiveActive) return;
    this.immersiveActive = fullscreen;
    try {
      if (fullscreen) {
        await win.setWindowSystemBarEnable([]);
        await win.setWindowKeepScreenOn(true);
      } else {
        await win.setWindowSystemBarEnable(['status', 'navigation']);
        await win.setWindowKeepScreenOn(false);
        if (this.orientationMode !== 'auto') {
          this.orientationMode = 'auto';
          await win.setPreferredOrientation(window.Orientation.AUTO_ROTATION_RESTRICTED);
        }
      }
    } catch (_err) {
      // Best-effort on previewer / unsupported window states.
    }
  }

  async applyOrientationMode(win: window.Window | null, mode: string): Promise<void> {
    const norm = mode === 'landscape' || mode === 'portrait' ? mode : 'auto';
    this.orientationMode = norm;
    if (win === null) return;
    try {
      if (norm === 'landscape') {
        await win.setPreferredOrientation(window.Orientation.AUTO_ROTATION_LANDSCAPE_RESTRICTED);
      } else if (norm === 'portrait') {
        await win.setPreferredOrientation(window.Orientation.AUTO_ROTATION_PORTRAIT_RESTRICTED);
      } else {
        await win.setPreferredOrientation(window.Orientation.AUTO_ROTATION_RESTRICTED);
      }
    } catch (_err) {}
  }

  private emitChange(): void {
    if (this.onChange !== null) {
      this.onChange(this.getSnapshot());
    }
  }
}

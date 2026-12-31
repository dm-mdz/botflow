import h264Napi from 'libh264_ohos_napi.so';
import { OhosUnifiedVideoStage } from './OhosUnifiedVideoStage';

/**
 * BF-1077: Thin H.264 facade over `OhosUnifiedVideoStage` + `libh264_ohos_napi.so`.
 * Shares the single unified `XComponent` surface and cutout state machine with `OhosRemoteDeskBridge`.
 */
export class OhosH264SurfaceBridge {
  private stage: OhosUnifiedVideoStage | null = null;
  private surfaceId: string = '';
  private initialized: boolean = false;
  private activeDeviceId: string = '';

  constructor(stage?: OhosUnifiedVideoStage) {
    this.stage = stage ?? null;
  }

  bindSurfaceId(surfaceId: string): void {
    this.surfaceId = surfaceId;
  }

  unbindSurfaceId(): void {
    this.surfaceId = '';
    if (this.initialized) {
      try {
        h264Napi.flush();
        h264Napi.release();
      } catch (_err) {}
      this.initialized = false;
    }
  }

  attach(targetDeviceId: string, width: number, height: number): boolean {
    const trimmed = targetDeviceId.trim();
    const sid = this.surfaceId.length > 0 ? this.surfaceId : (this.stage?.getSurfaceId() ?? '');
    if (trimmed.length === 0) {
      return false;
    }
    this.detach();
    const w = width >= 640 ? width : 1280;
    const h = height >= 360 ? height : 720;
    this.stage?.setVideoSize(w, h);
    this.stage?.activate('h264', 'fullscreen');
    if (sid.length === 0) {
      this.activeDeviceId = trimmed;
      return true;
    }
    const ok: boolean = Boolean(h264Napi.init(sid, w, h, new Uint8Array(0), new Uint8Array(0)));
    if (ok) {
      this.initialized = true;
      this.activeDeviceId = trimmed;
    } else {
      this.stage?.deactivate('h264');
    }
    return ok;
  }

  decodeFrame(nalu: Uint8Array, ptsUs: number, seq: number): boolean {
    if (!this.initialized) {
      return false;
    }
    return Boolean(h264Napi.decodeFrame(nalu, ptsUs, seq));
  }

  detach(): void {
    if (this.initialized) {
      try {
        h264Napi.flush();
        h264Napi.release();
      } catch (_err) {}
    }
    this.initialized = false;
    this.activeDeviceId = '';
    this.stage?.deactivate('h264');
  }

  getActiveDeviceId(): string {
    return this.activeDeviceId;
  }
}

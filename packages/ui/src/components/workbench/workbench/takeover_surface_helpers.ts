import { formatRpcError } from '../../../bindings/actions/rpc_error_helper';
import type { BoundsRect, NativeH264SurfaceHandle } from '../../../app/host_platform_adapter';
import {
  computeNorm01Point, encodeKeyModifiers, sendRemoteClick,
  sendRemoteDrag, sendRemoteKey, sendRemoteWheel, type Norm01Point,
} from './takeover_input';

export type RemotePhase = 'idle' | 'connecting' | 'streaming' | 'disconnected' | 'stopping' | 'error';
export type TakeoverZoomMode = 'fit' | 'scale';
export const TAKEOVER_ZOOM_MIN = 50;
export const TAKEOVER_ZOOM_MAX = 250;
export const TAKEOVER_ZOOM_STEP = 25;
export const REMOTE_CONTROL_ENABLE_CMD = 'botflow-cli cluster remote-control set --allow true';
export interface TakeoverTargetNodeLike { name?: string; isLocal?: boolean }

export function clampTakeoverZoom(pct: number): number {
  const safe = Number.isFinite(pct) ? Math.round(pct) : 100;
  return Math.max(TAKEOVER_ZOOM_MIN, Math.min(TAKEOVER_ZOOM_MAX, safe));
}
export function stepTakeoverZoom(curPct: number, delta: -1 | 1): number {
  return clampTakeoverZoom(curPct + delta * TAKEOVER_ZOOM_STEP);
}
export function isLocalOrEmptyRemoteTarget(
  normalizedTargetId: string, localDeviceId: string | undefined, targetNode: TakeoverTargetNodeLike | undefined, controlOnly = false,
): boolean {
  if (!normalizedTargetId) return true;
  if (controlOnly) return false;
  if (normalizedTargetId === 'dev_local') return true;
  return Boolean(localDeviceId && normalizedTargetId === localDeviceId) || targetNode?.isLocal === true;
}
export function resolveRemoteTargetDisplayName(
  normalizedTargetId: string, targetNode: TakeoverTargetNodeLike | undefined, isLocalOrEmpty: boolean, tr: (zh: string) => string, controlOnly = false,
): string {
  if (!normalizedTargetId) return tr('未选择远端设备');
  if (targetNode?.name && targetNode.name !== 'dev_local') return targetNode.name;
  if (controlOnly && (targetNode?.isLocal || normalizedTargetId === 'dev_local')) return tr('当前连接电脑');
  return targetNode?.isLocal || isLocalOrEmpty ? tr('本机电脑') : tr('远端电脑');
}
const PHASE_LABELS: Record<RemotePhase, string> = {
  idle: '未连接', connecting: '连接中', streaming: '桌面直播中',
  disconnected: '已断开', stopping: '正在结束', error: '连接异常',
};
export function formatRemotePhaseLabel(phase: RemotePhase): string { return PHASE_LABELS[phase]; }
export function formatPolicyDisabledMessage(en: boolean): string {
  return en
    ? 'Desktop remote control is disabled by default. Run the CLI command below to enable it, then reconnect.'
    : '桌面远控策略未开启，请在终端运行以下命令启用后重新连接';
}
export function readElementBoundsRect(el: HTMLElement | undefined): BoundsRect {
  const r = el?.getBoundingClientRect();
  return r
    ? { x: Math.round(r.left), y: Math.round(r.top), width: Math.max(0, Math.round(r.width)), height: Math.max(0, Math.round(r.height)) }
    : { x: 0, y: 0, width: 0, height: 0 };
}
export function mapCanvasClientPoint(
  canvas: HTMLCanvasElement | undefined, clientX: number, clientY: number, frameWidth: number, frameHeight: number,
): Norm01Point | null {
  if (!canvas) return null;
  const rect = canvas.getBoundingClientRect();
  return computeNorm01Point(
    clientX, clientY, rect,
    frameWidth > 0 ? frameWidth : Math.max(1, Math.round(rect.width || 1280)),
    frameHeight > 0 ? frameHeight : Math.max(1, Math.round(rect.height || 720)),
  );
}
export function resolvePointerButton(button: number): 'left' | 'right' | 'middle' {
  return button === 2 ? 'right' : button === 1 ? 'middle' : 'left';
}
interface CanvasPainterSlot {
  inFlight: boolean;
  pending: { dataUrl: string; fallbackW: number; fallbackH: number } | null;
}
const canvasPainterSlots = new WeakMap<HTMLCanvasElement, CanvasPainterSlot>();

function paintNextFrame(getCanvas: () => HTMLCanvasElement | undefined, canvas: HTMLCanvasElement, slot: CanvasPainterSlot): void {
  const next = slot.pending;
  if (!next || slot.inFlight || typeof Image === 'undefined') return;
  slot.pending = null;
  slot.inFlight = true;
  const img = new Image();
  const advance = (): void => {
    slot.inFlight = false;
    const cur = getCanvas();
    if (cur && cur === canvas && slot.pending) paintNextFrame(getCanvas, cur, slot);
  };
  img.onload = () => {
    const cur = getCanvas();
    if (cur) {
      const w = img.naturalWidth || next.fallbackW || 1280;
      const h = img.naturalHeight || next.fallbackH || 720;
      if (cur.width !== w) cur.width = w;
      if (cur.height !== h) cur.height = h;
      try { cur.getContext?.('2d')?.drawImage(img, 0, 0, w, h); } catch (err) { void err; }
    }
    advance();
  };
  img.onerror = advance;
  img.src = next.dataUrl;
}
export function drawDataUrlToCanvas(getCanvas: () => HTMLCanvasElement | undefined, dataUrl: string, fallbackW: number, fallbackH: number): void {
  const canvas = getCanvas();
  if (!canvas || !dataUrl || typeof Image === 'undefined') return;
  let slot = canvasPainterSlots.get(canvas);
  if (!slot) {
    slot = { inFlight: false, pending: null };
    canvasPainterSlots.set(canvas, slot);
  }
  slot.pending = { dataUrl, fallbackW, fallbackH };
  if (!slot.inFlight) paintNextFrame(getCanvas, canvas, slot);
}
export function attachFullscreenBodyPortal(el: HTMLElement): () => void {
  if (typeof document === 'undefined' || !document.body) return () => {};
  const parent = el.parentNode;
  if (!parent || parent === document.body) return () => {};
  const anchor = document.createComment('bf-tk-fullscreen-anchor');
  parent.insertBefore(anchor, el);
  document.body.appendChild(el);
  return () => {
    if (el.isConnected && anchor.parentNode && anchor.isConnected) {
      anchor.parentNode.insertBefore(el, anchor);
    } else if (el.parentNode === document.body) {
      document.body.removeChild(el);
    }
    if (anchor.parentNode) anchor.parentNode.removeChild(anchor);
  };
}

export type TakeoverToolStateUpdate =
  | { kind: 'ignore' }
  | { kind: 'permission_denied'; error: string }
  | { kind: 'stopped' }
  | { kind: 'frame'; width: number; height: number; frameSeq: number; latencyMs?: number; lockedScreen: boolean; dataUrl: string };

function extractTakeoverFrameDataUrl(payload: Record<string, unknown>): string {
  const direct = payload.frame_data_url ?? payload.data_url;
  if (typeof direct === 'string' && direct.trim()) return direct.trim();
  const rawB64 = payload.frame_b64 ?? payload.jpeg_b64 ?? payload.image_b64;
  if (typeof rawB64 === 'string' && rawB64.trim()) {
    const s = rawB64.trim();
    return s.startsWith('data:') ? s : `data:image/jpeg;base64,${s}`;
  }
  return '';
}
export function parseTakeoverToolStateEvent(
  payload: Record<string, unknown>, targetDeviceId: string, curWidth: number, curHeight: number, curSeq: number,
  opts?: { isPrimaryTarget?: boolean },
): TakeoverToolStateUpdate {
  const payloadDev = String(payload.target_device_id ?? payload.device_id ?? '').trim();
  const targetClean = targetDeviceId.trim();
  if (payloadDev && targetClean && payloadDev !== targetClean && !(opts?.isPrimaryTarget && payloadDev === 'dev_local')) {
    return { kind: 'ignore' };
  }
  if (payload.status === 'permission_denied' || payload.permission_denied === true) {
    return {
      kind: 'permission_denied',
      error: formatRpcError(payload.error ?? payload.message, '系统屏幕录制或辅助功能权限被拒绝，请在系统设置授权后重试'),
    };
  }
  if (payload.status === 'stopped' || payload.status === 'stream_stopped' || payload.status === 'disconnected') return { kind: 'stopped' };
  const dataUrl = extractTakeoverFrameDataUrl(payload);
  if (!dataUrl) return { kind: 'ignore' };
  return {
    kind: 'frame',
    width: Number(payload.width ?? (curWidth || 1280)),
    height: Number(payload.height ?? (curHeight || 720)),
    frameSeq: Number(payload.frame_seq ?? curSeq + 1),
    ...(typeof payload.latency_ms === 'number' ? { latencyMs: payload.latency_ms } : {}),
    lockedScreen: Boolean(payload.locked_screen),
    dataUrl,
  };
}

export function attachNativeH264Lifecycle(opts: {
  h264: NativeH264SurfaceHandle; el: HTMLElement; deviceId: string;
  isAttached: () => boolean; onAttachResult: (attached: boolean) => void; detach: () => void;
}): () => void {
  const { h264, el, deviceId, isAttached, onAttachResult, detach } = opts;
  let disposed = false;
  let attachInFlight = false;
  const syncRect = (): void => {
    if (!disposed && isAttached()) void h264.updateBounds(readElementBoundsRect(el)).catch(() => undefined);
  };
  const attachLayer = (): void => {
    if (disposed || attachInFlight || isAttached()) return;
    if (typeof document !== 'undefined' && document.hidden) return;
    attachInFlight = true;
    void h264.attach(deviceId, readElementBoundsRect(el)).then((res) => {
      attachInFlight = false;
      if (disposed) {
        if (res?.ok) void h264.detach().catch(() => undefined);
        return;
      }
      onAttachResult(Boolean(res?.ok));
    }).catch(() => {
      attachInFlight = false;
      onAttachResult(false);
    });
  };
  attachLayer();
  const ro = typeof ResizeObserver !== 'undefined' ? new ResizeObserver(syncRect) : null;
  ro?.observe(el);
  const onVisChange = (): void => {
    if (typeof document === 'undefined' || disposed) return;
    if (document.hidden) detach();
    else attachLayer();
  };
  if (typeof window !== 'undefined') window.addEventListener('resize', syncRect);
  if (typeof document !== 'undefined') document.addEventListener('visibilitychange', onVisChange);
  return () => {
    disposed = true;
    ro?.disconnect();
    if (typeof window !== 'undefined') window.removeEventListener('resize', syncRect);
    if (typeof document !== 'undefined') document.removeEventListener('visibilitychange', onVisChange);
    detach();
  };
}

interface DragStartState { point: Norm01Point; clientX: number; clientY: number; frameSeq: number }

export interface TakeoverInputController {
  resetDrag(): void;
  onPointerDown(ev: PointerEvent): void;
  onPointerUp(ev: PointerEvent): Promise<void>;
  onDblClick(ev: MouseEvent): Promise<void>;
  onWheel(ev: WheelEvent): Promise<void>;
  onKeyDown(ev: KeyboardEvent): Promise<void>;
}

export function createTakeoverInputController(opts: {
  getCanvas: () => HTMLCanvasElement | undefined;
  canSendInput: () => boolean;
  getFrameMeta: () => { width: number; height: number; frameSeq: number };
  getTarget: () => { projId: number | null; targetDeviceId: string };
  onInputError: (msg: string | null) => void;
}): TakeoverInputController {
  let dragStart: DragStartState | null = null;
  const mapPoint = (cx: number, cy: number): Norm01Point | null => {
    const { width, height } = opts.getFrameMeta();
    return mapCanvasClientPoint(opts.getCanvas(), cx, cy, width, height);
  };
  async function runInput(fn: () => Promise<void>, fallback: string, clearPrev = false): Promise<void> {
    if (clearPrev) opts.onInputError(null);
    try { await fn(); } catch (err) { opts.onInputError(formatRpcError(err, fallback)); }
  }
  return {
    resetDrag: () => { dragStart = null; },
    onPointerDown(ev) {
      if (!opts.canSendInput()) return;
      const pt = mapPoint(ev.clientX, ev.clientY);
      if (!pt) return;
      dragStart = { point: pt, clientX: ev.clientX, clientY: ev.clientY, frameSeq: opts.getFrameMeta().frameSeq };
    },
    async onPointerUp(ev) {
      const start = dragStart;
      dragStart = null;
      const { frameSeq } = opts.getFrameMeta();
      if (!start || !opts.canSendInput() || frameSeq <= 0) return;
      const endPt = mapPoint(ev.clientX, ev.clientY);
      if (!endPt) return;
      const dist = Math.hypot(ev.clientX - start.clientX, ev.clientY - start.clientY);
      const { projId, targetDeviceId } = opts.getTarget();
      await runInput(
        () => dist > 4
          ? sendRemoteDrag({ projId, targetDeviceId, from: start.point, to: endPt, frameSeq })
          : sendRemoteClick({ projId, targetDeviceId, point: endPt, button: resolvePointerButton(ev.button), frameSeq }),
        '远端键鼠发送失败',
        true,
      );
    },
    async onDblClick(ev) {
      const { frameSeq } = opts.getFrameMeta();
      if (!opts.canSendInput() || frameSeq <= 0) return;
      const pt = mapPoint(ev.clientX, ev.clientY);
      if (!pt) return;
      const { projId, targetDeviceId } = opts.getTarget();
      await runInput(
        () => sendRemoteClick({ projId, targetDeviceId, point: pt, button: 'left', clickType: 'dblclick', frameSeq }),
        '远端双击事件发送失败',
        true,
      );
    },
    async onWheel(ev) {
      const { frameSeq } = opts.getFrameMeta();
      if (!opts.canSendInput() || frameSeq <= 0) return;
      const pt = mapPoint(ev.clientX, ev.clientY);
      if (!pt) return;
      ev.preventDefault();
      const { projId, targetDeviceId } = opts.getTarget();
      await runInput(
        () => sendRemoteWheel({ projId, targetDeviceId, point: pt, deltaX: Math.round(ev.deltaX), deltaY: Math.round(ev.deltaY), frameSeq }),
        '滚轮事件发送失败',
      );
    },
    async onKeyDown(ev) {
      const { frameSeq } = opts.getFrameMeta();
      if (!opts.canSendInput() || frameSeq <= 0) return;
      ev.preventDefault();
      const { projId, targetDeviceId } = opts.getTarget();
      await runInput(
        () => sendRemoteKey({ projId, targetDeviceId, key: ev.key, modifiers: encodeKeyModifiers(ev), frameSeq }),
        '按键事件发送失败',
      );
    },
  };
}

import { formatRpcError } from '../../rpc/error-format';
import type { BoundsRect, NativeH264SurfaceHandle } from '../../rpc/host_bridge';
import {
  computeNorm01Point,
  encodeKeyModifiers,
  sendRemoteClick,
  sendRemoteDrag,
  sendRemoteKey,
  sendRemoteWheel,
  type Norm01Point,
} from './takeover-input';

export type RemotePhase =
  | 'idle'
  | 'connecting'
  | 'streaming'
  | 'disconnected'
  | 'stopping'
  | 'error';

export const REMOTE_CONTROL_ENABLE_CMD = 'botflow-cli cluster remote-control set --allow true';

export interface TakeoverTargetNodeLike {
  name?: string;
  isLocal?: boolean;
}

export function isLocalOrEmptyRemoteTarget(
  normalizedTargetId: string,
  localDeviceId: string | undefined,
  targetNode: TakeoverTargetNodeLike | undefined,
  controlOnly = false,
): boolean {
  if (!normalizedTargetId) return true;
  if (controlOnly) return false;
  if (normalizedTargetId === 'dev_local') return true;
  if (localDeviceId && normalizedTargetId === localDeviceId) return true;
  return targetNode?.isLocal === true;
}

export function resolveRemoteTargetDisplayName(
  normalizedTargetId: string,
  targetNode: TakeoverTargetNodeLike | undefined,
  isLocalOrEmpty: boolean,
  tr: (zh: string) => string,
  controlOnly = false,
): string {
  if (!normalizedTargetId) return tr('未选择远端设备');
  if (targetNode?.name && targetNode.name !== 'dev_local') return targetNode.name;
  if (controlOnly && (targetNode?.isLocal || normalizedTargetId === 'dev_local')) {
    return tr('当前连接电脑');
  }
  return targetNode?.isLocal || isLocalOrEmpty ? tr('本机电脑') : tr('远端电脑');
}

export function formatRemotePhaseLabel(phase: RemotePhase): string {
  if (phase === 'connecting') return '连接中';
  if (phase === 'streaming') return '桌面直播中';
  if (phase === 'disconnected') return '已断开';
  if (phase === 'stopping') return '正在结束';
  if (phase === 'error') return '连接异常';
  return '未连接';
}

export function formatPolicyDisabledMessage(en: boolean): string {
  return en
    ? 'Desktop remote control is disabled by default. Run the CLI command below to enable it, then reconnect.'
    : '桌面远控策略未开启，请在终端运行以下命令启用后重新连接';
}

export function readElementBoundsRect(el: HTMLElement | undefined): BoundsRect {
  const r = el?.getBoundingClientRect();
  if (!r) return { x: 0, y: 0, width: 0, height: 0 };
  return {
    x: Math.round(r.left),
    y: Math.round(r.top),
    width: Math.max(0, Math.round(r.width)),
    height: Math.max(0, Math.round(r.height)),
  };
}

export function mapCanvasClientPoint(
  canvas: HTMLCanvasElement | undefined,
  clientX: number,
  clientY: number,
  frameWidth: number,
  frameHeight: number,
): Norm01Point | null {
  if (!canvas) return null;
  const rect = canvas.getBoundingClientRect();
  const effectiveW = frameWidth > 0 ? frameWidth : Math.max(1, Math.round(rect.width || 1280));
  const effectiveH = frameHeight > 0 ? frameHeight : Math.max(1, Math.round(rect.height || 720));
  return computeNorm01Point(clientX, clientY, rect, effectiveW, effectiveH);
}

export function resolvePointerButton(button: number): 'left' | 'right' | 'middle' {
  return button === 2 ? 'right' : button === 1 ? 'middle' : 'left';
}

export function drawDataUrlToCanvas(
  getCanvas: () => HTMLCanvasElement | undefined,
  dataUrl: string,
  fallbackW: number,
  fallbackH: number,
): void {
  const canvas = getCanvas();
  if (!canvas || typeof Image === 'undefined') return;
  const img = new Image();
  img.onload = () => {
    const cur = getCanvas();
    if (!cur) return;
    const w = img.naturalWidth || fallbackW || 1280;
    const h = img.naturalHeight || fallbackH || 720;
    if (cur.width !== w) cur.width = w;
    if (cur.height !== h) cur.height = h;
    try {
      const ctx = cur.getContext?.('2d');
      ctx?.drawImage(img, 0, 0, w, h);
    } catch {
      // Ignore headless canvas context unavailability
    }
  };
  img.src = dataUrl;
}

export type TakeoverToolStateUpdate =
  | { kind: 'ignore' }
  | { kind: 'permission_denied'; error: string }
  | { kind: 'stopped' }
  | {
      kind: 'frame';
      width: number;
      height: number;
      frameSeq: number;
      latencyMs?: number;
      lockedScreen: boolean;
      dataUrl: string;
    };

export function parseTakeoverToolStateEvent(
  payload: Record<string, unknown>,
  targetDeviceId: string,
  curWidth: number,
  curHeight: number,
  curSeq: number,
): TakeoverToolStateUpdate {
  const payloadDev = String(payload.target_device_id ?? payload.device_id ?? '').trim();
  if (payloadDev && targetDeviceId && payloadDev !== targetDeviceId) {
    return { kind: 'ignore' };
  }
  if (payload.status === 'permission_denied' || payload.permission_denied === true) {
    return {
      kind: 'permission_denied',
      error: formatRpcError(
        payload.error ?? payload.message,
        '系统屏幕录制或辅助功能权限被拒绝，请在系统设置授权后重试',
      ),
    };
  }
  if (
    payload.status === 'stopped' ||
    payload.status === 'stream_stopped' ||
    payload.status === 'disconnected'
  ) {
    return { kind: 'stopped' };
  }
  if (typeof payload.frame_data_url === 'string' && payload.frame_data_url) {
    return {
      kind: 'frame',
      width: Number(payload.width ?? (curWidth || 1280)),
      height: Number(payload.height ?? (curHeight || 720)),
      frameSeq: Number(payload.frame_seq ?? curSeq + 1),
      ...(typeof payload.latency_ms === 'number' ? { latencyMs: payload.latency_ms } : {}),
      lockedScreen: Boolean(payload.locked_screen),
      dataUrl: payload.frame_data_url,
    };
  }
  return { kind: 'ignore' };
}

export function attachNativeH264Lifecycle(opts: {
  h264: NativeH264SurfaceHandle;
  el: HTMLElement;
  deviceId: string;
  isAttached: () => boolean;
  onAttachResult: (attached: boolean) => void;
  detach: () => void;
}): () => void {
  const { h264, el, deviceId, isAttached, onAttachResult, detach } = opts;
  let disposed = false;
  let attachInFlight = false;
  const syncRect = (): void => {
    if (!disposed && isAttached()) {
      void h264.updateBounds(readElementBoundsRect(el)).catch(() => undefined);
    }
  };
  const attachLayer = (): void => {
    if (disposed || attachInFlight || isAttached()) return;
    if (typeof document !== 'undefined' && document.hidden) return;
    attachInFlight = true;
    void h264
      .attach(deviceId, readElementBoundsRect(el))
      .then((res) => {
        attachInFlight = false;
        if (disposed) {
          if (res?.ok) void h264.detach().catch(() => undefined);
          return;
        }
        onAttachResult(Boolean(res?.ok));
      })
      .catch(() => {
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

interface DragStartState {
  point: Norm01Point;
  clientX: number;
  clientY: number;
  frameSeq: number;
}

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

  function mapPoint(clientX: number, clientY: number): Norm01Point | null {
    const { width, height } = opts.getFrameMeta();
    return mapCanvasClientPoint(opts.getCanvas(), clientX, clientY, width, height);
  }

  return {
    resetDrag(): void {
      dragStart = null;
    },

    onPointerDown(ev: PointerEvent): void {
      if (!opts.canSendInput()) return;
      const pt = mapPoint(ev.clientX, ev.clientY);
      if (!pt) return;
      dragStart = {
        point: pt,
        clientX: ev.clientX,
        clientY: ev.clientY,
        frameSeq: opts.getFrameMeta().frameSeq,
      };
    },

    async onPointerUp(ev: PointerEvent): Promise<void> {
      const start = dragStart;
      dragStart = null;
      const { frameSeq } = opts.getFrameMeta();
      if (!start || !opts.canSendInput() || frameSeq <= 0) return;
      const endPt = mapPoint(ev.clientX, ev.clientY);
      if (!endPt) return;
      const dist = Math.hypot(ev.clientX - start.clientX, ev.clientY - start.clientY);
      const { projId, targetDeviceId } = opts.getTarget();
      opts.onInputError(null);
      try {
        if (dist > 4) {
          await sendRemoteDrag({ projId, targetDeviceId, from: start.point, to: endPt, frameSeq });
        } else {
          await sendRemoteClick({
            projId,
            targetDeviceId,
            point: endPt,
            button: resolvePointerButton(ev.button),
            frameSeq,
          });
        }
      } catch (err) {
        opts.onInputError(formatRpcError(err, '远端键鼠发送失败'));
      }
    },

    async onDblClick(ev: MouseEvent): Promise<void> {
      const { frameSeq } = opts.getFrameMeta();
      if (!opts.canSendInput() || frameSeq <= 0) return;
      const pt = mapPoint(ev.clientX, ev.clientY);
      if (!pt) return;
      const { projId, targetDeviceId } = opts.getTarget();
      opts.onInputError(null);
      try {
        await sendRemoteClick({
          projId,
          targetDeviceId,
          point: pt,
          button: 'left',
          clickType: 'dblclick',
          frameSeq,
        });
      } catch (err) {
        opts.onInputError(formatRpcError(err, '远端双击事件发送失败'));
      }
    },

    async onWheel(ev: WheelEvent): Promise<void> {
      const { frameSeq } = opts.getFrameMeta();
      if (!opts.canSendInput() || frameSeq <= 0) return;
      const pt = mapPoint(ev.clientX, ev.clientY);
      if (!pt) return;
      ev.preventDefault();
      const { projId, targetDeviceId } = opts.getTarget();
      try {
        await sendRemoteWheel({
          projId,
          targetDeviceId,
          point: pt,
          deltaX: Math.round(ev.deltaX),
          deltaY: Math.round(ev.deltaY),
          frameSeq,
        });
      } catch (err) {
        opts.onInputError(formatRpcError(err, '滚轮事件发送失败'));
      }
    },

    async onKeyDown(ev: KeyboardEvent): Promise<void> {
      const { frameSeq } = opts.getFrameMeta();
      if (!opts.canSendInput() || frameSeq <= 0) return;
      ev.preventDefault();
      const { projId, targetDeviceId } = opts.getTarget();
      try {
        await sendRemoteKey({
          projId,
          targetDeviceId,
          key: ev.key,
          modifiers: encodeKeyModifiers(ev),
          frameSeq,
        });
      } catch (err) {
        opts.onInputError(formatRpcError(err, '按键事件发送失败'));
      }
    },
  };
}

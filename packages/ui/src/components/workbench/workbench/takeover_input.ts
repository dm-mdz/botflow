import { callRemoteRpc } from '../../../bindings/actions/remote_rpc_actions';

export interface Norm01Point {
  x: number;
  y: number;
}

export interface CanvasRectLike {
  left: number;
  top: number;
  width: number;
  height: number;
}

export const MOD_SHIFT = 0x01;
export const MOD_CTRL = 0x02;
export const MOD_ALT = 0x04;
export const MOD_META = 0x08;

function clamp01(v: number): number {
  if (!Number.isFinite(v)) return 0;
  return Math.max(0, Math.min(1, v));
}

export function encodeKeyModifiers(ev?: {
  shiftKey?: boolean;
  ctrlKey?: boolean;
  altKey?: boolean;
  metaKey?: boolean;
}): number {
  if (!ev) return 0;
  return (
    (ev.shiftKey ? MOD_SHIFT : 0) |
    (ev.ctrlKey ? MOD_CTRL : 0) |
    (ev.altKey ? MOD_ALT : 0) |
    (ev.metaKey ? MOD_META : 0)
  );
}

/**
 * Computes normalized [0, 1] coordinates inside the fitted remote desktop content rect.
 * Returns null if the pointer lands on letterbox/pillarbox black bars.
 */
export function computeNorm01Point(
  clientX: number,
  clientY: number,
  rect: CanvasRectLike,
  frameWidth: number,
  frameHeight: number,
): Norm01Point | null {
  if (rect.width <= 0 || rect.height <= 0 || frameWidth <= 0 || frameHeight <= 0) {
    return null;
  }
  const scale = Math.min(rect.width / frameWidth, rect.height / frameHeight);
  const contentW = frameWidth * scale;
  const contentH = frameHeight * scale;
  const offsetX = (rect.width - contentW) / 2;
  const offsetY = (rect.height - contentH) / 2;

  const relX = clientX - rect.left - offsetX;
  const relY = clientY - rect.top - offsetY;
  if (relX < 0 || relX > contentW || relY < 0 || relY > contentH) {
    return null;
  }
  return {
    x: clamp01(relX / contentW),
    y: clamp01(relY / contentH),
  };
}

export async function sendRemoteClick(opts: {
  projId: number | null;
  targetDeviceId: string;
  point: Norm01Point;
  button?: 'left' | 'right' | 'middle';
  clickType?: 'click' | 'dblclick';
  frameSeq: number;
}): Promise<void> {
  const action =
    opts.button === 'right' ? 'rclick' : opts.clickType === 'dblclick' ? 'dblclick' : 'click';
  await callRemoteRpc('tool.cu.action', {
    ...(opts.projId && opts.projId > 0 ? { proj_id: opts.projId } : {}),
    channel_kind: 'human_takeover',
    target_device_id: opts.targetDeviceId,
    remote_device_id: opts.targetDeviceId,
    action,
    coord_space: 'norm01',
    norm_x: opts.point.x,
    norm_y: opts.point.y,
    x: opts.point.x,
    y: opts.point.y,
    params: {
      coord_space: 'norm01',
      norm_x: opts.point.x,
      norm_y: opts.point.y,
      button: opts.button ?? 'left',
      device_id: opts.targetDeviceId,
      frame_seq: opts.frameSeq,
    },
  });
}

export async function sendRemoteDrag(opts: {
  projId: number | null;
  targetDeviceId: string;
  from: Norm01Point;
  to: Norm01Point;
  frameSeq: number;
}): Promise<void> {
  await callRemoteRpc('tool.cu.action', {
    ...(opts.projId && opts.projId > 0 ? { proj_id: opts.projId } : {}),
    channel_kind: 'human_takeover',
    target_device_id: opts.targetDeviceId,
    remote_device_id: opts.targetDeviceId,
    action: 'drag',
    coord_space: 'norm01',
    norm_x: opts.from.x,
    norm_y: opts.from.y,
    norm_to_x: opts.to.x,
    norm_to_y: opts.to.y,
    params: {
      coord_space: 'norm01',
      from: opts.from,
      to: opts.to,
      norm_x: opts.from.x,
      norm_y: opts.from.y,
      norm_to_x: opts.to.x,
      norm_to_y: opts.to.y,
      device_id: opts.targetDeviceId,
      frame_seq: opts.frameSeq,
    },
  });
}

export async function sendRemoteWheel(opts: {
  projId: number | null;
  targetDeviceId: string;
  point: Norm01Point;
  deltaX: number;
  deltaY: number;
  frameSeq: number;
}): Promise<void> {
  await callRemoteRpc('tool.cu.action', {
    ...(opts.projId && opts.projId > 0 ? { proj_id: opts.projId } : {}),
    channel_kind: 'human_takeover',
    target_device_id: opts.targetDeviceId,
    remote_device_id: opts.targetDeviceId,
    action: 'scroll',
    coord_space: 'norm01',
    norm_x: opts.point.x,
    norm_y: opts.point.y,
    delta_x: opts.deltaX,
    delta_y: opts.deltaY,
    params: {
      coord_space: 'norm01',
      norm_x: opts.point.x,
      norm_y: opts.point.y,
      delta_x: opts.deltaX,
      delta_y: opts.deltaY,
      device_id: opts.targetDeviceId,
      frame_seq: opts.frameSeq,
    },
  });
}

export async function sendRemoteKey(opts: {
  projId: number | null;
  targetDeviceId: string;
  key: string;
  modifiers?: number;
  frameSeq: number;
}): Promise<void> {
  const modifiers = opts.modifiers ?? 0;
  await callRemoteRpc('tool.cu.action', {
    ...(opts.projId && opts.projId > 0 ? { proj_id: opts.projId } : {}),
    channel_kind: 'human_takeover',
    target_device_id: opts.targetDeviceId,
    remote_device_id: opts.targetDeviceId,
    action: 'key',
    key: opts.key,
    modifiers,
    params: {
      key: opts.key,
      modifiers,
      device_id: opts.targetDeviceId,
      frame_seq: opts.frameSeq,
    },
  });
}

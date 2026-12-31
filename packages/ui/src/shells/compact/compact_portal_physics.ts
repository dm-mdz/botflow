export const PORTAL_DURATION_MS = 420;
export const TAP_BOUNCE_DURATION_MS = 380;
export const DRAG_SNAP_DURATION_MS = 190;
export const PRESS_SQUASH_DURATION_MS = 110;
export const PORTAL_LONG_PRESS_MS = 320;
export const PORTAL_SWIPE_DISTANCE_PX = 24;
export const PORTAL_SWIPE_VELOCITY_PX_S = 260;
export const PORTAL_DRAG_DAMP_MULTI = 42;
export const PORTAL_DRAG_DAMP_SINGLE = 72;
export const PORTAL_DRAG_ACTIVE_EPSILON = 0.005;
export const PORTAL_BOX_SIZE_REGULAR = 64;

export interface PortalLayerTransform {
  readonly visible: boolean; readonly tx: number; readonly ty: number;
  readonly sx: number; readonly sy: number; readonly rotRad: number; readonly opacity: number;
}
export interface PortalSlitGeometry {
  readonly visible: boolean; readonly cx: number; readonly cy: number;
  readonly rx: number; readonly ry: number; readonly haloRx: number; readonly haloRy: number; readonly haloOpacity: number;
}
export interface PortalRingPulse {
  readonly visible: boolean; readonly radius: number; readonly strokeWidth: number;
  readonly opacityDark: number; readonly opacityLight: number;
}
export interface PortalFrameInput {
  readonly portalT: number | null; readonly portalDir: -1 | 1; readonly dragProgress: number;
  readonly tapT: number | null; readonly pressT: number; readonly boxSize: number;
}
export interface PortalVisualFrame {
  readonly pressSx: number; readonly pressSy: number; readonly pressDy: number;
  readonly leftSlitOpen: number; readonly rightSlitOpen: number;
  readonly leftSlit: PortalSlitGeometry; readonly rightSlit: PortalSlitGeometry;
  readonly ring: PortalRingPulse; readonly outgoing: PortalLayerTransform;
  readonly incoming: PortalLayerTransform; readonly clipHorizontal: boolean;
}
export interface PortalTimelineState {
  pressT: number; pressFrom: number; pressTo: number; pressStartMs: number | null;
  dragProgress: number; snapStartVal: number; snapStartMs: number | null;
  portalT: number | null; portalStartMs: number | null;
  tapT: number | null; tapStartMs: number | null;
}

export const clamp01 = (v: number): number => Math.max(0, Math.min(1, v));
export const clamp = (v: number, min: number, max: number): number => Math.max(min, Math.min(max, v));
export const easeOutCubic = (t: number): number => 1 - (1 - clamp01(t)) ** 3;
export const easeInCubic = (t: number): number => clamp01(t) ** 3;
export function easeOutBack(t: number): number {
  const c1 = 1.70158;
  const x = clamp01(t) - 1;
  return 1 + (c1 + 1) * x * x * x + c1 * x * x;
}
export function slitOpenEnvelope(t: number, openEnd: number, closeStart: number): number {
  if (t <= 0 || t >= 1) return 0;
  if (t < openEnd) return easeOutBack(clamp01(t / openEnd));
  if (t <= closeStart) return 1;
  return clamp01(1 - easeInCubic(clamp01((t - closeStart) / (1 - closeStart))));
}
export function computeDragProgress(dx: number, projectCount: number): number {
  return clamp(dx / (projectCount > 1 ? PORTAL_DRAG_DAMP_MULTI : PORTAL_DRAG_DAMP_SINGLE), -1, 1);
}
export function shouldCommitPortalSwipe(dx: number, vxPxPerSec: number, projectCount: number): boolean {
  return projectCount > 1 && (Math.abs(dx) >= PORTAL_SWIPE_DISTANCE_PX || Math.abs(vxPxPerSec) >= PORTAL_SWIPE_VELOCITY_PX_S);
}
export function computeSlitGeometry(open: number, side: 'left' | 'right', boxSize: number): PortalSlitGeometry {
  const cx = side === 'left' ? 1 : boxSize - 1;
  const cy = boxSize * 0.5;
  if (open <= 0.005) return { visible: false, cx, cy, rx: 0, ry: 0, haloRx: 0, haloRy: 0, haloOpacity: 0 };
  const p = clamp(open, 0, 1.3);
  const rx = boxSize * 0.13 * p;
  const ry = boxSize * 0.44 * p;
  return { visible: true, cx, cy, rx, ry, haloRx: rx + 2.2, haloRy: ry + 2.2, haloOpacity: Math.min(0.35, 0.28 * p) };
}

export function stepPortalTimelines(tl: PortalTimelineState, now: number): { active: boolean; portalDone: boolean } {
  let active = false;
  let portalDone = false;
  if (tl.pressStartMs !== null) {
    const p = clamp01((now - tl.pressStartMs) / PRESS_SQUASH_DURATION_MS);
    tl.pressT = tl.pressFrom + (tl.pressTo - tl.pressFrom) * easeOutCubic(p);
    if (p < 1) active = true;
    else tl.pressStartMs = null;
  }
  if (tl.snapStartMs !== null) {
    const p = clamp01((now - tl.snapStartMs) / DRAG_SNAP_DURATION_MS);
    tl.dragProgress = p < 1 ? tl.snapStartVal * (1 - easeOutBack(p)) : 0;
    if (p < 1) active = true;
    else tl.snapStartMs = null;
  }
  if (tl.portalStartMs !== null) {
    const p = clamp01((now - tl.portalStartMs) / PORTAL_DURATION_MS);
    active = active || p < 1;
    portalDone = p >= 1;
    tl.portalT = p < 1 ? p : null;
    if (p >= 1) tl.portalStartMs = null;
  }
  if (tl.tapStartMs !== null) {
    const p = clamp01((now - tl.tapStartMs) / TAP_BOUNCE_DURATION_MS);
    active = active || p < 1;
    tl.tapT = p < 1 ? p : null;
    if (p >= 1) tl.tapStartMs = null;
  }
  return { active, portalDone };
}

export function computePortalVisualFrame(input: PortalFrameInput): PortalVisualFrame {
  const { portalT, portalDir, dragProgress, tapT, boxSize } = input;
  const pt = clamp01(input.pressT);
  let leftSlitOpen = 0;
  let rightSlitOpen = 0;
  if (portalT !== null) {
    const exitOpen = slitOpenEnvelope(clamp01(portalT / 0.62), 0.30, 0.72);
    const enterOpen = slitOpenEnvelope(clamp01((portalT - 0.16) / 0.78), 0.28, 0.72);
    leftSlitOpen = portalDir < 0 ? exitOpen : enterOpen;
    rightSlitOpen = portalDir < 0 ? enterOpen : exitOpen;
  } else if (Math.abs(dragProgress) > 0.01) {
    leftSlitOpen = dragProgress < 0 ? clamp01(-dragProgress) : 0;
    rightSlitOpen = dragProgress > 0 ? clamp01(dragProgress) : 0;
  }
  let tapSx = 1;
  let tapSy = 1;
  let tapDy = 0;
  let ring: PortalRingPulse = { visible: false, radius: 0, strokeWidth: 0, opacityDark: 0, opacityLight: 0 };
  if (tapT !== null) {
    const tt = clamp01(tapT);
    const damp = (1 - tt) * Math.sin(tt * Math.PI * 2.5);
    tapSx = 1 + 0.18 * damp;
    tapSy = 1 - 0.16 * damp;
    tapDy = -4.2 * (1 - tt) * Math.abs(Math.sin(tt * Math.PI));
    if (tt > 0.005 && tt < 0.995) {
      const e = easeOutCubic(tt);
      ring = { visible: true, radius: boxSize * 0.40 * (0.86 + 0.46 * e), strokeWidth: 2.0 * (1 - e * 0.5), opacityDark: (1 - e) * 0.46, opacityLight: (1 - e) * 0.34 };
    }
  }
  let outgoing: PortalLayerTransform = { visible: false, tx: 0, ty: 0, sx: 1, sy: 1, rotRad: 0, opacity: 0 };
  if (portalT !== null && portalT < 0.52) {
    const u = clamp01(portalT / 0.52);
    const exitSign = portalDir < 0 ? -1 : 1;
    const pinch = Math.sin(Math.PI * Math.min(1, u * 1.15));
    outgoing = { visible: true, tx: exitSign * boxSize * 0.86 * (u * u * 0.55 + u * 0.45), ty: 0, sx: clamp(1 - 0.38 * pinch, 0.42, 1.2), sy: 1 + 0.22 * pinch, rotRad: exitSign * 0.14 * pinch, opacity: clamp01(1 - clamp01((u - 0.62) / 0.38)) };
  }
  let incoming: PortalLayerTransform = { visible: true, tx: 0, ty: tapDy, sx: tapSx, sy: tapSy, rotRad: 0, opacity: 1 };
  if (portalT !== null) {
    const u = clamp01((portalT - 0.24) / 0.76);
    const enterSign = portalDir < 0 ? 1 : -1;
    if (u <= 0) {
      incoming = { visible: false, tx: enterSign * boxSize * 0.86, ty: 0, sx: 1, sy: 1, rotRad: 0, opacity: 0 };
    } else if (u < 0.56) {
      const em = u / 0.56;
      const sq = Math.sin(Math.PI * em);
      incoming = { visible: true, tx: enterSign * boxSize * 0.86 * (1 - easeOutCubic(em)), ty: tapDy, sx: tapSx * (1 - 0.34 * sq), sy: tapSy * (1 + 0.20 * sq), rotRad: -enterSign * 0.11 * sq, opacity: clamp01(em / 0.22) };
    } else {
      const st = (u - 0.56) / 0.44;
      const reb = Math.sin(Math.PI * st) * (1 - st * 0.35);
      incoming = { visible: true, tx: 0, ty: tapDy - 3.2 * Math.sin(Math.PI * st), sx: tapSx * (1 + 0.20 * reb), sy: tapSy * (1 - 0.16 * reb), rotRad: 0, opacity: 1 };
    }
  } else if (Math.abs(dragProgress) > PORTAL_DRAG_ACTIVE_EPSILON) {
    incoming = { visible: true, tx: dragProgress * 12, ty: tapDy, sx: tapSx * (1 - Math.abs(dragProgress) * 0.18), sy: tapSy * (1 + Math.abs(dragProgress) * 0.12), rotRad: dragProgress * 0.14, opacity: 1 };
  }
  return {
    pressSx: 1 + 0.09 * pt, pressSy: 1 - 0.13 * pt, pressDy: 2.4 * pt,
    leftSlitOpen, rightSlitOpen,
    leftSlit: computeSlitGeometry(leftSlitOpen, 'left', boxSize),
    rightSlit: computeSlitGeometry(rightSlitOpen, 'right', boxSize),
    ring, outgoing, incoming,
    clipHorizontal: portalT !== null || Math.abs(dragProgress) > PORTAL_DRAG_ACTIVE_EPSILON,
  };
}

export function formatLayerTransform(t: Pick<PortalLayerTransform, 'tx' | 'ty' | 'sx' | 'sy' | 'rotRad'>): string {
  if (Math.abs(t.tx) < 0.01 && Math.abs(t.ty) < 0.01 && Math.abs(t.rotRad) < 0.0005 && Math.abs(t.sx - 1) < 0.0005 && Math.abs(t.sy - 1) < 0.0005) return '';
  return `translate3d(${t.tx.toFixed(2)}px, ${t.ty.toFixed(2)}px, 0) rotate(${t.rotRad.toFixed(4)}rad) scale(${t.sx.toFixed(4)}, ${t.sy.toFixed(4)})`;
}

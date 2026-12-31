export interface AfarMobTicketInput {
  sessionId: string;
  masterKey: Uint8Array;
  hostAddrs: Array<string>;
  videoPort: number;
  inputPort: number;
  audioPort?: number;
  initWidth?: number;
  initHeight?: number;
  initFps?: number;
  chroma444?: boolean;
  audioDown?: boolean;
  audioUp?: boolean;
  hybridRelay?: boolean;
  inputMode?: number;
  isMacHost?: boolean;
  touchMode?: number;
}

export interface AfarMobMetricsSnapshot {
  fps: number;
  rttMs: number;
  lossPermille: number;
  vidRxPkts: number;
  vidFecRecovered: number;
  vidFramesOk: number;
  vidFramesLost: number;
  aeadErrors: number;
  inTxPkts: number;
  audioDownActive?: boolean;
  audioUpActive?: boolean;
}

export interface AfarMobCallbacks {
  onState?: (state: number, errCode: number, reason: string) => void;
  onMetrics?: (metrics: AfarMobMetricsSnapshot) => void;
  onVideoSizeChanged?: (width: number, height: number) => void;
  onSecInput?: (active: boolean) => void;
  onRelayTx?: (ch: number, flags: number, datagram: Uint8Array) => void;
  onHoldRing?: (phase: number, xPt: number, yPt: number, progress: number) => void;
  onHaptic?: (style: number) => void;
  onCursorMoved?: (nx: number, ny: number) => void;
}

export interface AfarMobOpResult {
  ok: boolean;
  code: number;
  error?: string;
}

export const init: (
  surfaceId: string,
  width: number,
  height: number,
  sps: Uint8Array,
  pps: Uint8Array
) => boolean;

export const decodeFrame: (
  nalu: Uint8Array,
  ptsUs: number,
  seq: number
) => boolean;

export const flush: () => void;

export const release: () => void;

export const afarBindSurface: (surfaceId: string) => boolean;

export const afarUnbindSurface: () => void;

export const afarOpen: (
  ticket: AfarMobTicketInput,
  callbacks?: AfarMobCallbacks
) => AfarMobOpResult;

export const afarClose: (reason?: string) => void;

export const afarSuspend: () => boolean;

export const afarResume: () => boolean;

export const afarSetInputMode: (mode: number) => boolean;

export const afarSetAudio: (down: boolean, up: boolean) => boolean;

export const afarPushMouseAbs: (nx: number, ny: number) => boolean;

export const afarPushMouseBtn: (
  btn: number,
  down: boolean,
  nx: number,
  ny: number
) => boolean;

export const afarPushMouseRelWheel: (
  dx: number,
  dy: number,
  wx: number,
  wy: number
) => boolean;

export const afarPushKey: (hidUsage: number, down: boolean) => boolean;

export const afarPushTouch: (
  contactId: number,
  phase: number,
  nx: number,
  ny: number
) => boolean;

export const afarPushText: (text: string) => boolean;

export const afarPushClipboard: (text: string) => boolean;

export const afarPushMicOpus: (opus: Uint8Array, samples: number) => boolean;

export const afarReqIdr: () => boolean;

export const afarReleaseAll: () => boolean;

export const afarFeedRelay: (ch: number, datagram: Uint8Array) => boolean;

export const afarGetMetrics: () => AfarMobMetricsSnapshot | null;

export const afarGestureSetMode: (mode: number, nowMs: number) => boolean;

export const afarGestureSetHostOs: (isMacHost: boolean) => boolean;

export const afarGestureSetViewport: (widthPt: number, heightPt: number) => boolean;

export const afarGesturePointerDown: (
  pointerId: number,
  xPt: number,
  yPt: number,
  nx: number,
  ny: number,
  nowMs: number
) => boolean;

export const afarGesturePointerMove: (
  pointerId: number,
  xPt: number,
  yPt: number,
  nx: number,
  ny: number,
  nowMs: number
) => boolean;

export const afarGesturePointerUp: (
  pointerId: number,
  xPt: number,
  yPt: number,
  nx: number,
  ny: number,
  nowMs: number
) => boolean;

export const afarGesturePointerCancel: (pointerId: number, nowMs: number) => boolean;

export const afarGestureCancelAll: (nowMs: number) => boolean;

export const afarGestureTick: (nowMs: number) => boolean;

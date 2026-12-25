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

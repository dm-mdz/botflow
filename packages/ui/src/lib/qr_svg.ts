/**
 * Pure TypeScript ISO/IEC 18004 QR Code encoder (Byte mode, Versions 1..20, ECC M / L).
 * Zero third-party dependencies, zero external network requests, strict CSP safe.
 */

export type QrEcLevel = 'M' | 'L';

export interface QrMatrix {
  readonly version: number;
  readonly size: number;
  readonly ecLevel: QrEcLevel;
  readonly mask: number;
  readonly modules: ReadonlyArray<readonly boolean[]>;
}

export interface QrSvgData {
  readonly version: number;
  readonly size: number;
  readonly quietZone: number;
  readonly viewBoxSize: number;
  readonly pathData: string;
}

// ISO/IEC 18004 Table 9: flat pairs [ecCodewordsPerBlock, numBlocks] for versions 0..20.
const EC_M_EC = new Uint8Array([
  0, 10, 16, 26, 18, 24, 16, 18, 22, 22, 26, 30, 22, 22, 24, 24, 28, 28, 26, 26, 26,
]);
const EC_M_BLK = new Uint8Array([
  0, 1, 1, 1, 2, 2, 4, 4, 4, 5, 5, 5, 8, 9, 9, 10, 10, 11, 13, 14, 16,
]);
const EC_L_EC = new Uint8Array([
  0, 7, 10, 15, 20, 26, 18, 20, 24, 30, 18, 20, 24, 26, 30, 22, 24, 28, 30, 28, 28,
]);
const EC_L_BLK = new Uint8Array([0, 1, 1, 1, 1, 1, 2, 2, 2, 2, 4, 4, 4, 4, 4, 6, 6, 6, 6, 7, 8]);
const MAX_VERSION = 20;

function ecParams(version: number, ecLevel: QrEcLevel): [number, number] {
  return ecLevel === 'M'
    ? [EC_M_EC[version]!, EC_M_BLK[version]!]
    : [EC_L_EC[version]!, EC_L_BLK[version]!];
}

function gfMul(x: number, y: number): number {
  let z = 0;
  for (let i = 7; i >= 0; i -= 1) {
    z = (z << 1) ^ ((z >>> 7) * 0x11d);
    z ^= ((y >>> i) & 1) * x;
  }
  return z;
}

function rsGeneratorPoly(degree: number): Uint8Array {
  const result = new Uint8Array(degree);
  result[degree - 1] = 1;
  let root = 1;
  for (let i = 0; i < degree; i += 1) {
    for (let j = 0; j < degree; j += 1) {
      result[j] = gfMul(result[j]!, root);
      if (j + 1 < degree) result[j] = result[j]! ^ result[j + 1]!;
    }
    root = gfMul(root, 0x02);
  }
  return result;
}

function rsRemainder(data: Uint8Array, divisor: Uint8Array): Uint8Array {
  const result = new Uint8Array(divisor.length);
  for (const b of data) {
    const factor = b ^ result[0]!;
    result.copyWithin(0, 1);
    result[result.length - 1] = 0;
    for (let i = 0; i < divisor.length; i += 1) result[i] = result[i]! ^ gfMul(divisor[i]!, factor);
  }
  return result;
}

export function getAlignmentPatternPositions(version: number): number[] {
  if (version <= 1) return [];
  const numAlign = Math.floor(version / 7) + 2;
  const step = Math.ceil((version * 4 + 4) / (numAlign * 2 - 2)) * 2;
  const result: number[] = [6];
  for (let pos = version * 4 + 10; result.length < numAlign; pos -= step) result.splice(1, 0, pos);
  return result;
}

function getNumRawDataModules(version: number): number {
  let result = (16 * version + 128) * version + 64;
  if (version >= 2) {
    const numAlign = Math.floor(version / 7) + 2;
    result -= (25 * numAlign - 10) * numAlign - 55;
    if (version >= 7) result -= 36;
  }
  return result;
}

function getDataCapacityBytes(version: number, ecLevel: QrEcLevel): number {
  const totalCw = getNumRawDataModules(version) >> 3;
  const [ecPerBlock, numBlocks] = ecParams(version, ecLevel);
  return totalCw - ecPerBlock * numBlocks;
}

function chooseVersionAndEc(
  byteLen: number,
  preferredEc: QrEcLevel,
): { version: number; ecLevel: QrEcLevel } {
  const levels: QrEcLevel[] = preferredEc === 'M' ? ['M', 'L'] : ['L'];
  for (const ecLevel of levels) {
    for (let v = 1; v <= MAX_VERSION; v += 1) {
      if (4 + (v <= 9 ? 8 : 16) + byteLen * 8 <= getDataCapacityBytes(v, ecLevel) * 8) {
        return { version: v, ecLevel };
      }
    }
  }
  throw new RangeError(`QR payload too long (${byteLen} bytes, max supported is Version 20-L)`);
}

function buildDataCodewords(payload: Uint8Array, version: number, ecLevel: QrEcLevel): Uint8Array {
  const capBytes = getDataCapacityBytes(version, ecLevel);
  const bits: number[] = [];
  const pushBits = (val: number, len: number): void => {
    for (let i = len - 1; i >= 0; i -= 1) bits.push((val >>> i) & 1);
  };
  pushBits(0b0100, 4);
  pushBits(payload.length, version <= 9 ? 8 : 16);
  for (const b of payload) pushBits(b, 8);
  pushBits(0, Math.min(4, capBytes * 8 - bits.length));
  while (bits.length % 8 !== 0) bits.push(0);

  const out = new Uint8Array(capBytes);
  for (let i = 0; i < bits.length; i += 8) {
    let byte = 0;
    for (let b = 0; b < 8; b += 1) byte = (byte << 1) | bits[i + b]!;
    out[i >> 3] = byte;
  }
  for (let i = bits.length >> 3, toggle = 0; i < capBytes; i += 1, toggle ^= 1) {
    out[i] = toggle === 0 ? 0xec : 0x11;
  }
  return out;
}

function interleaveWithEcc(dataCw: Uint8Array, version: number, ecLevel: QrEcLevel): Uint8Array {
  const totalCw = getNumRawDataModules(version) >> 3;
  const [ecPerBlock, numBlocks] = ecParams(version, ecLevel);
  const numShort = numBlocks - (totalCw % numBlocks);
  const shortDataLen = Math.floor(totalCw / numBlocks) - ecPerBlock;
  const divisor = rsGeneratorPoly(ecPerBlock);
  const dataBlocks: Uint8Array[] = [];
  const eccBlocks: Uint8Array[] = [];
  for (let i = 0, offset = 0; i < numBlocks; i += 1) {
    const len = shortDataLen + (i < numShort ? 0 : 1);
    const block = dataCw.subarray(offset, offset + len);
    offset += len;
    dataBlocks.push(block);
    eccBlocks.push(rsRemainder(block, divisor));
  }
  const out = new Uint8Array(totalCw);
  let k = 0;
  const maxDataLen = shortDataLen + (numShort < numBlocks ? 1 : 0);
  for (let i = 0; i < maxDataLen; i += 1) {
    for (const blk of dataBlocks) if (i < blk.length) out[k++] = blk[i]!;
  }
  for (let i = 0; i < ecPerBlock; i += 1) {
    for (const ecc of eccBlocks) out[k++] = ecc[i]!;
  }
  return out;
}

function drawFunctionPatterns(version: number, modules: boolean[][], isFunc: boolean[][]): void {
  const size = version * 4 + 17;
  const setFunc = (x: number, y: number, dark: boolean): void => {
    modules[y]![x] = dark;
    isFunc[y]![x] = true;
  };
  for (let i = 0; i < size; i += 1) {
    setFunc(6, i, i % 2 === 0);
    setFunc(i, 6, i % 2 === 0);
  }
  const drawFinder = (cx: number, cy: number): void => {
    for (let dy = -4; dy <= 4; dy += 1) {
      for (let dx = -4; dx <= 4; dx += 1) {
        const x = cx + dx;
        const y = cy + dy;
        if (x >= 0 && x < size && y >= 0 && y < size) {
          const dist = Math.max(Math.abs(dx), Math.abs(dy));
          setFunc(x, y, dist !== 2 && dist !== 4);
        }
      }
    }
  };
  drawFinder(3, 3);
  drawFinder(size - 4, 3);
  drawFinder(3, size - 4);

  const align = getAlignmentPatternPositions(version);
  for (let i = 0; i < align.length; i += 1) {
    for (let j = 0; j < align.length; j += 1) {
      if ((i === 0 && (j === 0 || j === align.length - 1)) || (i === align.length - 1 && j === 0)) {
        continue;
      }
      for (let dy = -2; dy <= 2; dy += 1) {
        for (let dx = -2; dx <= 2; dx += 1) {
          setFunc(align[i]! + dx, align[j]! + dy, Math.max(Math.abs(dx), Math.abs(dy)) !== 1);
        }
      }
    }
  }
  for (let i = 0; i <= 8; i += 1) {
    if (i !== 6) {
      setFunc(8, i, false);
      setFunc(i, 8, false);
    }
  }
  for (let i = 0; i < 8; i += 1) setFunc(size - 1 - i, 8, false);
  for (let i = 0; i < 7; i += 1) setFunc(8, size - 1 - i, false);
  setFunc(8, size - 8, true);

  if (version >= 7) {
    let rem = version;
    for (let i = 0; i < 12; i += 1) rem = (rem << 1) ^ ((rem >>> 11) * 0x1f25);
    const bits = (version << 12) | rem;
    for (let i = 0; i < 18; i += 1) {
      const dark = ((bits >>> i) & 1) !== 0;
      const a = size - 11 + (i % 3);
      const b = Math.floor(i / 3);
      setFunc(a, b, dark);
      setFunc(b, a, dark);
    }
  }
}

function drawFormatBits(ecLevel: QrEcLevel, mask: number, modules: boolean[][]): void {
  const size = modules.length;
  const data = ((ecLevel === 'L' ? 1 : 0) << 3) | mask;
  let rem = data;
  for (let i = 0; i < 10; i += 1) rem = (rem << 1) ^ ((rem >>> 9) * 0x537);
  const bits = ((data << 10) | rem) ^ 0x5412;

  for (let i = 0; i <= 5; i += 1) modules[i]![8] = ((bits >>> i) & 1) !== 0;
  modules[7]![8] = ((bits >>> 6) & 1) !== 0;
  modules[8]![8] = ((bits >>> 7) & 1) !== 0;
  modules[8]![7] = ((bits >>> 8) & 1) !== 0;
  for (let i = 9; i < 15; i += 1) modules[8]![14 - i] = ((bits >>> i) & 1) !== 0;
  for (let i = 0; i < 8; i += 1) modules[8]![size - 1 - i] = ((bits >>> i) & 1) !== 0;
  for (let i = 8; i < 15; i += 1) modules[size - 15 + i]![8] = ((bits >>> i) & 1) !== 0;
  modules[size - 8]![8] = true;
}

function placeCodewords(allCw: Uint8Array, modules: boolean[][], isFunc: boolean[][]): void {
  const size = modules.length;
  for (let right = size - 1, bitIdx = 0; right >= 1; right -= 2) {
    if (right === 6) right = 5;
    for (let vert = 0; vert < size; vert += 1) {
      const y = ((right + 1) & 2) === 0 ? size - 1 - vert : vert;
      for (let j = 0; j < 2; j += 1) {
        const x = right - j;
        if (isFunc[y]![x]) continue;
        modules[y]![x] =
          bitIdx < allCw.length * 8 && ((allCw[bitIdx >>> 3]! >>> (7 - (bitIdx & 7))) & 1) !== 0;
        bitIdx += 1;
      }
    }
  }
}

export function shouldInvertMask(mask: number, x: number, y: number): boolean {
  if (mask === 0) return (x + y) % 2 === 0;
  if (mask === 1) return y % 2 === 0;
  if (mask === 2) return x % 3 === 0;
  if (mask === 3) return (x + y) % 3 === 0;
  if (mask === 4) return (Math.floor(y / 2) + Math.floor(x / 3)) % 2 === 0;
  if (mask === 5) return ((x * y) % 2) + ((x * y) % 3) === 0;
  if (mask === 6) return (((x * y) % 2) + ((x * y) % 3)) % 2 === 0;
  return (((x + y) % 2) + ((x * y) % 3)) % 2 === 0;
}

function applyMask(mask: number, modules: boolean[][], isFunc: boolean[][]): void {
  for (let y = 0; y < modules.length; y += 1) {
    for (let x = 0; x < modules.length; x += 1) {
      if (!isFunc[y]![x] && shouldInvertMask(mask, x, y)) modules[y]![x] = !modules[y]![x];
    }
  }
}

function computePenalty(modules: boolean[][]): number {
  const size = modules.length;
  let penalty = 0;
  let darkCount = 0;
  for (let y = 0; y < size; y += 1) {
    let runColor = false;
    let runLen = 0;
    for (let x = 0; x < size; x += 1) {
      const c = modules[y]![x]!;
      if (c) darkCount += 1;
      if (c === runColor) {
        runLen += 1;
        if (runLen === 5) penalty += 3;
        else if (runLen > 5) penalty += 1;
      } else {
        runColor = c;
        runLen = 1;
      }
      if (
        x + 1 < size &&
        y + 1 < size &&
        c === modules[y]![x + 1] &&
        c === modules[y + 1]![x] &&
        c === modules[y + 1]![x + 1]
      ) {
        penalty += 3;
      }
    }
  }
  for (let x = 0; x < size; x += 1) {
    let runColor = false;
    let runLen = 0;
    for (let y = 0; y < size; y += 1) {
      const c = modules[y]![x]!;
      if (c === runColor) {
        runLen += 1;
        if (runLen === 5) penalty += 3;
        else if (runLen > 5) penalty += 1;
      } else {
        runColor = c;
        runLen = 1;
      }
    }
  }
  const k = Math.max(0, Math.ceil(Math.abs(darkCount * 20 - size * size * 10) / (size * size)) - 1);
  return penalty + k * 10;
}

export function encodeQrMatrix(text: string, preferredEc: QrEcLevel = 'M'): QrMatrix {
  const bytes = new TextEncoder().encode(text);
  const { version, ecLevel } = chooseVersionAndEc(bytes.length, preferredEc);
  const size = version * 4 + 17;
  const allCw = interleaveWithEcc(buildDataCodewords(bytes, version, ecLevel), version, ecLevel);
  const modules = Array.from({ length: size }, () => Array<boolean>(size).fill(false));
  const isFunc = Array.from({ length: size }, () => Array<boolean>(size).fill(false));
  drawFunctionPatterns(version, modules, isFunc);
  placeCodewords(allCw, modules, isFunc);

  let bestMask = 0;
  let minPenalty = Number.POSITIVE_INFINITY;
  for (let mask = 0; mask < 8; mask += 1) {
    applyMask(mask, modules, isFunc);
    drawFormatBits(ecLevel, mask, modules);
    const p = computePenalty(modules);
    if (p < minPenalty) {
      minPenalty = p;
      bestMask = mask;
    }
    applyMask(mask, modules, isFunc);
  }
  applyMask(bestMask, modules, isFunc);
  drawFormatBits(ecLevel, bestMask, modules);
  return { version, size, ecLevel, mask: bestMask, modules };
}

export function buildQrSvgData(
  text: string,
  opts?: { ecLevel?: QrEcLevel; quietZone?: number },
): QrSvgData {
  const quietZone = Math.max(4, opts?.quietZone ?? 4);
  const matrix = encodeQrMatrix(text, opts?.ecLevel ?? 'M');
  const segments: string[] = [];
  for (let y = 0; y < matrix.size; y += 1) {
    const row = matrix.modules[y]!;
    for (let x = 0; x < matrix.size;) {
      if (!row[x]) {
        x += 1;
        continue;
      }
      const start = x;
      while (x < matrix.size && row[x]) x += 1;
      const run = x - start;
      segments.push(`M${start + quietZone} ${y + quietZone}h${run}v1h-${run}z`);
    }
  }
  return {
    version: matrix.version,
    size: matrix.size,
    quietZone,
    viewBoxSize: matrix.size + quietZone * 2,
    pathData: segments.join(''),
  };
}

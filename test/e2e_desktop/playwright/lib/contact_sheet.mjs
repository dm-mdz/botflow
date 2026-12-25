import fs from 'node:fs';
import path from 'node:path';
import zlib from 'node:zlib';

const PNG_SIG = Buffer.from([137, 80, 78, 71, 13, 10, 26, 10]);
const CRC_TABLE = (() => {
  const t = new Uint32Array(256);
  for (let n = 0; n < 256; n += 1) {
    let c = n;
    for (let k = 0; k < 8; k += 1) c = (c & 1) ? (0xedb88320 ^ (c >>> 1)) : (c >>> 1);
    t[n] = c >>> 0;
  }
  return t;
})();

function crc32(buf) {
  let c = 0xffffffff;
  for (let i = 0; i < buf.length; i += 1) c = CRC_TABLE[(c ^ buf[i]) & 0xff] ^ (c >>> 8);
  return (c ^ 0xffffffff) >>> 0;
}

function makeChunk(type, data) {
  const len = Buffer.alloc(4), typeBuf = Buffer.from(type, 'ascii'), crcBuf = Buffer.alloc(4);
  len.writeUInt32BE(data.length, 0);
  crcBuf.writeUInt32BE(crc32(Buffer.concat([typeBuf, data])), 0);
  return Buffer.concat([len, typeBuf, data, crcBuf]);
}

function paeth(a, b, c) {
  const p = a + b - c, pa = Math.abs(p - a), pb = Math.abs(p - b), pc = Math.abs(p - c);
  return pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
}

export function decodePng(buf) {
  if (buf.length < 24 || !buf.subarray(0, 8).equals(PNG_SIG)) throw new Error('Invalid PNG signature');
  let width = 0, height = 0, bitDepth = 0, colorType = 0;
  const idats = [];
  for (let off = 8; off + 12 <= buf.length;) {
    const len = buf.readUInt32BE(off), type = buf.toString('ascii', off + 4, off + 8);
    const data = buf.subarray(off + 8, off + 8 + len);
    off += 12 + len;
    if (type === 'IHDR') { width = data.readUInt32BE(0); height = data.readUInt32BE(4); bitDepth = data[8]; colorType = data[9]; }
    else if (type === 'IDAT') idats.push(data);
    else if (type === 'IEND') break;
  }
  if (bitDepth !== 8 || (colorType !== 6 && colorType !== 2)) throw new Error(`Unsupported PNG bitDepth=${bitDepth} colorType=${colorType}`);
  const bpp = colorType === 6 ? 4 : 3, stride = width * bpp, raw = zlib.inflateSync(Buffer.concat(idats));
  const rgba = new Uint8Array(width * height * 4), prev = new Uint8Array(stride), curr = new Uint8Array(stride);
  for (let y = 0; y < height; y += 1) {
    const rowStart = y * (stride + 1), filter = raw[rowStart];
    for (let x = 0; x < stride; x += 1) {
      const v = raw[rowStart + 1 + x], a = x >= bpp ? curr[x - bpp] : 0, b = prev[x], c = x >= bpp ? prev[x - bpp] : 0;
      curr[x] = filter === 1 ? (v + a) & 0xff : filter === 2 ? (v + b) & 0xff : filter === 3 ? (v + ((a + b) >> 1)) & 0xff : filter === 4 ? (v + paeth(a, b, c)) & 0xff : v;
    }
    for (let px = 0; px < width; px += 1) {
      const si = px * bpp, di = (y * width + px) * 4;
      rgba[di] = curr[si]; rgba[di + 1] = curr[si + 1]; rgba[di + 2] = curr[si + 2]; rgba[di + 3] = bpp === 4 ? curr[si + 3] : 255;
    }
    prev.set(curr);
  }
  return { width, height, rgba };
}

export function encodePng(width, height, rgba) {
  const ihdr = Buffer.alloc(13);
  ihdr.writeUInt32BE(width, 0); ihdr.writeUInt32BE(height, 4);
  ihdr[8] = 8; ihdr[9] = 6;
  const raw = Buffer.alloc(height * (width * 4 + 1));
  for (let y = 0; y < height; y += 1) {
    const dst = y * (width * 4 + 1);
    raw[dst] = 0;
    raw.set(rgba.subarray(y * width * 4, (y + 1) * width * 4), dst + 1);
  }
  return Buffer.concat([PNG_SIG, makeChunk('IHDR', ihdr), makeChunk('IDAT', zlib.deflateSync(raw, { level: 6 })), makeChunk('IEND', Buffer.alloc(0))]);
}

export function inspectTileNonBlank(img) {
  let sumLuma = 0, minLuma = 255, maxLuma = 0, count = 0;
  const step = Math.max(1, Math.floor((img.width * img.height) / 4000));
  for (let i = 0; i < img.width * img.height; i += step) {
    const o = i * 4, luma = 0.299 * img.rgba[o] + 0.587 * img.rgba[o + 1] + 0.114 * img.rgba[o + 2];
    sumLuma += luma; if (luma < minLuma) minLuma = luma; if (luma > maxLuma) maxLuma = luma; count += 1;
  }
  const meanLuma = count > 0 ? sumLuma / count : 0;
  return { nonBlack: meanLuma > 4, nonFlat: (maxLuma - minLuma) > 8, meanLuma: Number(meanLuma.toFixed(1)), contrast: Number((maxLuma - minLuma).toFixed(1)) };
}

export function buildContactSheet(shotPaths, outPath, opts = {}) {
  const cols = opts.cols ?? 3, tileW = opts.tileW ?? 480, tileH = opts.tileH ?? 300, pad = opts.pad ?? 12;
  const decoded = shotPaths.map((p) => { const img = decodePng(fs.readFileSync(p)); return { path: p, img, stats: inspectTileNonBlank(img) }; });
  if (decoded.length === 0) throw new Error('buildContactSheet requires at least 1 PNG screenshot');
  const rows = Math.ceil(decoded.length / cols), canvasW = cols * tileW + (cols + 1) * pad, canvasH = rows * tileH + (rows + 1) * pad;
  const rgba = new Uint8Array(canvasW * canvasH * 4);
  for (let i = 0; i < canvasW * canvasH; i += 1) { rgba[i * 4] = 240; rgba[i * 4 + 1] = 242; rgba[i * 4 + 2] = 245; rgba[i * 4 + 3] = 255; }
  decoded.forEach(({ img }, idx) => {
    const ox = pad + (idx % cols) * (tileW + pad), oy = pad + Math.floor(idx / cols) * (tileH + pad);
    for (let y = 0; y < tileH; y += 1) {
      const sy = Math.min(img.height - 1, Math.floor((y / tileH) * img.height));
      for (let x = 0; x < tileW; x += 1) {
        const sx = Math.min(img.width - 1, Math.floor((x / tileW) * img.width));
        const si = (sy * img.width + sx) * 4, di = ((oy + y) * canvasW + (ox + x)) * 4;
        rgba[di] = img.rgba[si]; rgba[di + 1] = img.rgba[si + 1]; rgba[di + 2] = img.rgba[si + 2]; rgba[di + 3] = 255;
      }
    }
  });
  fs.mkdirSync(path.dirname(outPath), { recursive: true });
  fs.writeFileSync(outPath, encodePng(canvasW, canvasH, rgba));
  return { outPath, width: canvasW, height: canvasH, tiles: decoded.map((d) => ({ file: path.basename(d.path), ...d.stats })) };
}

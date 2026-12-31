import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import zlib from 'node:zlib';
import { fileURLToPath } from 'node:url';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const entryRoot = path.resolve(__dirname, '../..');

function verifyTransparent1x1Png(filePath) {
  const buf = fs.readFileSync(filePath);
  assert.ok(buf.length >= 60 && buf.length <= 256, `startIcon.png must be compact 1x1 transparent PNG, got ${buf.length}B`);
  assert.deepEqual([...buf.subarray(0, 8)], [0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a], 'invalid PNG signature');
  const ihdrLen = buf.readUInt32BE(8);
  assert.equal(ihdrLen, 13, 'IHDR length must be 13');
  assert.equal(buf.subarray(12, 16).toString('ascii'), 'IHDR');
  const width = buf.readUInt32BE(16);
  const height = buf.readUInt32BE(20);
  const bitDepth = buf[24];
  const colorType = buf[25];
  assert.equal(width, 1, 'startIcon.png width must be 1');
  assert.equal(height, 1, 'startIcon.png height must be 1');
  assert.equal(bitDepth, 8, 'startIcon.png bitDepth must be 8');
  assert.equal(colorType, 6, 'startIcon.png colorType must be RGBA (6)');

  // Locate IDAT chunk and verify the single pixel has alpha == 0
  let offset = 8;
  let idat = null;
  while (offset + 12 <= buf.length) {
    const len = buf.readUInt32BE(offset);
    const tag = buf.subarray(offset + 4, offset + 8).toString('ascii');
    if (tag === 'IDAT') {
      idat = buf.subarray(offset + 8, offset + 8 + len);
      break;
    }
    offset += 12 + len;
  }
  assert.ok(idat, 'IDAT chunk missing in startIcon.png');
  const raw = zlib.inflateSync(idat);
  assert.equal(raw.length, 5, '1x1 RGBA scanline must be 5 bytes (filter + RGBA)');
  assert.equal(raw[4], 0, 'startIcon.png pixel alpha must be 0 (fully transparent)');
}

// 1. startIcon.png is valid 1x1 transparent PNG; icon.png remains untouched app icon
const startIconPath = path.join(entryRoot, 'src/main/resources/base/media/startIcon.png');
const appIconPath = path.join(entryRoot, 'src/main/resources/base/media/icon.png');
verifyTransparent1x1Png(startIconPath);
assert.ok(fs.statSync(appIconPath).size > 1024, 'icon.png launcher icon must remain intact');

// 2. Light & dark start_window_background colors stay aligned with #F8F9FA / #0D0D0D
const lightColorJson = JSON.parse(fs.readFileSync(path.join(entryRoot, 'src/main/resources/base/element/color.json'), 'utf8'));
const darkColorJson = JSON.parse(fs.readFileSync(path.join(entryRoot, 'src/main/resources/dark/element/color.json'), 'utf8'));
const lightBg = lightColorJson.color.find((c) => c.name === 'start_window_background')?.value;
const darkBg = darkColorJson.color.find((c) => c.name === 'start_window_background')?.value;
assert.equal(String(lightBg).toUpperCase(), '#F8F9FA', 'base start_window_background must be #F8F9FA');
assert.equal(String(darkBg).toUpperCase(), '#0D0D0D', 'dark start_window_background must be #0D0D0D');

// 3. Index.ets + OhosPrimaryWebHost.ets mount frame-0 theme-matched splash cover dismissing on FCP + onPageEnd + 1200ms failsafe + cleanup
const indexSrc = fs.readFileSync(path.join(entryRoot, 'src/main/ets/pages/Index.ets'), 'utf8');
const webHostSrc = fs.readFileSync(path.join(entryRoot, 'src/main/ets/bridges/OhosPrimaryWebHost.ets'), 'utf8');
assert.match(indexSrc, /@State\s+private\s+splashVisible:\s*boolean\s*=\s*true;/, 'splashVisible must start true');
assert.match(indexSrc, /@State\s+private\s+splashOpacity:\s*number\s*=\s*1\.0;/, 'splashOpacity must start 1.0');
assert.match(webHostSrc, /\.onFirstContentfulPaint\(\(\)\s*=>\s*\{\s*this\.onFcp\(\);/s, 'OhosPrimaryWebHost must forward onFirstContentfulPaint');
assert.match(webHostSrc, /\.onPageEnd\(\(\)\s*=>\s*\{\s*this\.onPageEndCb\(\);/s, 'OhosPrimaryWebHost must forward onPageEnd');
assert.match(indexSrc, /onFcp:\s*\(\)\s*=>\s*\{\s*this\.dismissNativeSplash\(\);/s, 'Index.ets must dismiss splash on FCP');
assert.match(indexSrc, /onPageEndCb:\s*\(\)\s*=>\s*\{\s*this\.dismissNativeSplash\(\);/s, 'Index.ets must have onPageEnd fallback dismiss');
assert.match(indexSrc, /setTimeout\(\(\)\s*=>\s*\{[\s\S]*?dismissNativeSplash\(\);[\s\S]*?\},\s*1200\)/, 'must have 1200ms failsafe timer');
assert.match(indexSrc, /aboutToDisappear\(\): void \{[\s\S]*?clearTimeout\(this\.splashFailSafeTimer\)/, 'aboutToDisappear must clean up splashFailSafeTimer');
assert.match(indexSrc, /if\s*\(this\.splashVisible\)\s*\{[\s\S]*?\.backgroundColor\(this\.rootBgColor\)[\s\S]*?\.opacity\(this\.splashOpacity\)/, 'frame-0 splash overlay must bind rootBgColor and splashOpacity');

console.log('[PASS] ohos_boot_splash_test: startIcon.png 1x1 transparent RGBA + #F8F9FA/#0D0D0D + Index.ets FCP/onPageEnd/1200ms splash overlay');

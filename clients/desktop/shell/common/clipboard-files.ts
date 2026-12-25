import fs from 'node:fs';
import { fileURLToPath } from 'node:url';
import { isSafeExternalPath } from './ipc-bridge.js';

export interface ClipboardLike { read?(format?: string): string; readBuffer?(format: string): Buffer; }
const XML_ENT: Record<string, string> = { lt: '<', gt: '>', quot: '"', apos: "'", amp: '&' };
const decodeXmlEntities = (raw: string): string =>
  raw.replace(/&(lt|gt|quot|apos|amp|#x[0-9a-fA-F]+|#[0-9]+);/g, (m, k: string) =>
    k[0] === '#' ? String.fromCodePoint(parseInt(k.slice(k[1] === 'x' ? 2 : 1), k[1] === 'x' ? 16 : 10)) : (XML_ENT[k] ?? m));
const utf16End = (buf: Buffer, start: number): number => {
  let e = start;
  while (e + 1 < buf.length && buf.readUInt16LE(e) !== 0) e += 2;
  return e;
};
export function parseMacFilenamesPlist(buf: Buffer): string[] {
  if (!buf?.length) return [];
  const out: string[] = [];
  for (const m of buf.toString('utf8').matchAll(/<string>([\s\S]*?)<\/string>/g)) {
    const p = decodeXmlEntities(m[1] ?? '').trim();
    if (p) out.push(p);
  }
  return out;
}
export function parseMacFileUrl(raw: string): string | null {
  const s = (raw || '').replace(/\0+$/g, '').trim();
  if (!s.toLowerCase().startsWith('file://')) return null;
  try { return fileURLToPath(s); } catch { return null; }
}
export function parseWinDropFiles(buf: Buffer): string[] {
  if (!buf || buf.length < 20) return [];
  const pFiles = buf.readUInt32LE(0), fWide = buf.readUInt32LE(16) !== 0;
  if (pFiles < 20 || pFiles >= buf.length) return [];
  const out: string[] = [];
  for (let i = pFiles; fWide ? i + 1 < buf.length : i < buf.length; ) {
    const e = fWide ? utf16End(buf, i) : buf.indexOf(0, i);
    if (e <= i) break;
    out.push(buf.subarray(i, e).toString(fWide ? 'utf16le' : 'utf8'));
    i = e + (fWide ? 2 : 1);
  }
  return out;
}
export function parseWinFileNameW(buf: Buffer): string | null {
  return buf && buf.length >= 2 ? buf.subarray(0, utf16End(buf, 0)).toString('utf16le').trim() || null : null;
}
export function readClipboardFilePaths(clipboard?: ClipboardLike | null, opts?: { platform?: NodeJS.Platform; existsSync?: (p: string) => boolean }): string[] {
  if (!clipboard) return [];
  const plat = opts?.platform ?? process.platform, exists = opts?.existsSync ?? fs.existsSync;
  let raw: string[] = [];
  try {
    if (plat === 'darwin') {
      raw = parseMacFilenamesPlist(clipboard.readBuffer?.('NSFilenamesPboardType') ?? Buffer.alloc(0));
      if (!raw.length) { const u = parseMacFileUrl(clipboard.read?.('public.file-url') ?? ''); if (u) raw = [u]; }
    } else if (plat === 'win32') {
      raw = parseWinDropFiles(clipboard.readBuffer?.('CF_HDROP') ?? Buffer.alloc(0));
      if (!raw.length) { const s = parseWinFileNameW(clipboard.readBuffer?.('FileNameW') ?? Buffer.alloc(0)); if (s) raw = [s]; }
    } else if (plat === 'linux') {
      const txt = clipboard.readBuffer?.('text/uri-list')?.toString('utf8') || clipboard.read?.('text/uri-list') || clipboard.readBuffer?.('x-special/gnome-copied-files')?.toString('utf8') || '';
      raw = txt.split(/\r?\n/).map(parseMacFileUrl).filter((p): p is string => Boolean(p));
    }
  } catch { return []; }
  const seen = new Set<string>();
  return raw.map((x) => x.trim()).filter((p) => p && !seen.has(p) && isSafeExternalPath(p) && exists(p) && (seen.add(p), true));
}

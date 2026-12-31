/**
 * Preview token minting, HEAD preflight, text/binary fetch, pure-TS PDF/ZIP readers (BF-844/BF-932/BF-965/967/970).
 */
import type { FilePreviewKind } from '../../../lib/file_types';
import { callFilesRpc, PREVIEW_TOKEN_RPC_TIMEOUT_MS } from '../../../bindings/actions/files_rpc_actions';
import { isRpcError } from '../../../bindings/actions/rpc_error_helper';
import { getCoreEndpoints, hostBridge, isTouchTabletHost, readHostPlatformSnapshot, readWindowBfHost } from '../../../app/host_platform_adapter';
import { clusterStore } from '../../../bindings/cluster.svelte';
import { connStore } from '../../../bindings/conn.svelte';
import type { MediaPreviewTarget } from '../../../bindings/media_preview.svelte';
import { workspaceStore } from '../../../bindings/workspace.svelte';
import { isCrossDeviceOrAmbiguousOrigin, isTailscalePlainHttpUrl, PEER_UNMATCHED_MIME, resolveAttachmentLocalPath, resolveDeterministicPeerDeviceId } from '../../common';
import { resolveEffectiveMime, resolvePreviewUrl } from '../files/file_attach_helpers';

export const MAX_TEXT_PREVIEW_CHARS = 512_000;
export const mediaPreviewTextCache = new Map<string, { text: string; truncated: boolean }>();
export const MEDIA_PREVIEW_KIND_LABELS: Record<FilePreviewKind, string> = {
  image: '图片', pdf: 'PDF', video: '视频', audio: '音频', html: 'HTML', markdown: 'Markdown', code: '代码', text: '文本', external: '文件',
};

export interface PreviewSourceFetchResult { text: string; renewedUrl?: string; }
export interface PdfInlineSummary { validPdf: boolean; pageCount: number; sizeBytes: number; text: string; }
export interface ZipEntrySummary { name: string; size: number; isDir: boolean; }

const GENUINE_DENIAL_RE = /origin not allowed|BF_TOOL_E_PATH_ESCAPE|DM_PERM/i;
const TOKEN_EXHAUSTED_RE = /preview token invalid or expired/i;

export function isMobileNonPdfIframeHost(): boolean {
  const p = readHostPlatformSnapshot().platform;
  return p === 'android' || p === 'harmonyos' || String(readWindowBfHost()?.hostPlatform ?? '').toLowerCase() === 'android_tablet';
}

export function isRenewablePreviewFailure(status: number, bodyText = ''): boolean {
  return !GENUINE_DENIAL_RE.test(bodyText) && (status === 404 || status === 410 || (status === 403 && TOKEN_EXHAUSTED_RE.test(bodyText)));
}

export function ensureUtf8TextMime(mime: string): string {
  const trimmed = mime.trim();
  if (!trimmed || /;\s*charset\s*=/i.test(trimmed)) return trimmed;
  const base = trimmed.split(';', 1)[0]?.trim().toLowerCase() ?? '';
  return base.startsWith('text/') || base === 'application/json' || base === 'application/xml' ? `${trimmed}; charset=utf-8` : trimmed;
}

export async function issueMediaPreviewToken(active: MediaPreviewTarget, projId: number | null, signal?: AbortSignal): Promise<string | null> {
  if (!active.path && !active.sha256 && !active.attachId) return null;
  if (active.mimeType === PEER_UNMATCHED_MIME) throw new Error('未找到与该路径系统匹配的在线设备，无法跨机预览该文件');
  const effectiveProj = active.projId || projId || 0;
  const activeProj = effectiveProj ? (workspaceStore.getProject(effectiveProj) ?? null) : (workspaceStore.projects[0] ?? null);
  const resolvedPath = resolveAttachmentLocalPath(active.path, activeProj?.workspacePath) ?? active.path;
  const peer = resolveDeterministicPeerDeviceId({ localPath: resolvedPath || '', explicitDeviceId: active.deviceId, nodes: clusterStore.nodes, localDeviceId: clusterStore.status?.localDeviceId });
  if (peer.status === 'unmatched_os') throw new Error('未找到与该路径系统匹配的在线设备，无法跨机预览该文件');
  const reissued = await callFilesRpc<{ token?: string; url?: string }>('tool.file.preview_token', {
    mime_type: ensureUtf8TextMime(active.mimeType || resolveEffectiveMime(undefined, resolvedPath || active.name)), ttl_ms: 120000, max_uses: 6,
    ...(effectiveProj > 0 ? { proj_id: effectiveProj } : {}), ...(active.convId && active.convId > 0 ? { conv_id: active.convId } : {}), ...(active.botId && active.botId > 0 ? { bot_id: active.botId } : {}),
    ...(active.attachId && active.attachId > 0 ? { attach_id: active.attachId } : {}), ...(active.sha256 ? { sha256: active.sha256 } : {}), ...(peer.status === 'matched' ? { device_id: peer.deviceId } : active.deviceId ? { device_id: active.deviceId } : {}), ...(resolvedPath ? { file_path: resolvedPath } : {}),
  }, signal ? { signal } : undefined);
  const rel = reissued?.url || (reissued?.token ? `/file/${encodeURIComponent(reissued.token)}` : '');
  return rel ? resolvePreviewUrl(getCoreEndpoints().apiBaseUrl, rel) : null;
}

function decodeBase64Bytes(b64: string): Uint8Array | null {
  try {
    return Uint8Array.from(atob(b64.replace(/\s+/g, '')), (c) => c.charCodeAt(0));
  } catch {
    return null;
  }
}

async function probePreviewOnce(url: string, method: 'HEAD' | 'GET', signal: AbortSignal): Promise<{ ok: boolean; status: number; text: string }> {
  const utf8 = new TextDecoder('utf-8', { fatal: false });
  if (isTouchTabletHost() && typeof hostBridge.nativeHttpRequest === 'function') {
    const resp = await hostBridge.nativeHttpRequest({ url, method, timeoutMs: PREVIEW_TOKEN_RPC_TIMEOUT_MS });
    if (signal.aborted) throw Object.assign(new Error('Aborted'), { name: 'AbortError' });
    const b64 = (resp as { bodyBase64?: string }).bodyBase64;
    const bytes = b64 ? decodeBase64Bytes(b64) : null;
    const text = bytes ? utf8.decode(bytes) : (resp.bodyText ?? '');
    return { ok: resp.ok && resp.status >= 200 && resp.status < 300, status: resp.status, text };
  }
  const res = await fetch(url, { method, signal });
  if (method !== 'GET' && res.ok) return { ok: true, status: res.status, text: '' };
  const buf = typeof res.arrayBuffer === 'function' ? await res.arrayBuffer().catch(() => null) : null;
  if (buf && typeof buf === 'object' && 'byteLength' in buf) {
    const view = ArrayBuffer.isView(buf) ? new Uint8Array(buf.buffer, buf.byteOffset, buf.byteLength) : new Uint8Array(buf as ArrayBuffer);
    return { ok: res.ok, status: res.status, text: utf8.decode(view) };
  }
  return { ok: res.ok, status: res.status, text: await res.text().catch(() => '') };
}

export async function preflightPreviewUrl(opts: { active: MediaPreviewTarget; projId: number | null; initialUrl: string; signal: AbortSignal; maxRenewals?: number }): Promise<{ url: string; renewed: boolean; atsPlainHttpHint: boolean }> {
  const checkAts = (u: string): boolean => isTouchTabletHost() && isTailscalePlainHttpUrl(u);
  const first = await probePreviewOnce(opts.initialUrl, 'HEAD', opts.signal);
  if (first.ok) return { url: opts.initialUrl, renewed: false, atsPlainHttpHint: checkAts(opts.initialUrl) };
  if (Math.min(1, opts.maxRenewals ?? 1) >= 1 && (first.status === 401 || isRenewablePreviewFailure(first.status, first.text))) {
    const nextUrl = await issueMediaPreviewToken(opts.active, opts.projId, opts.signal);
    if (!nextUrl) throw new Error(`HTTP ${first.status}`);
    const second = await probePreviewOnce(nextUrl, 'HEAD', opts.signal);
    if (second.ok) return { url: nextUrl, renewed: true, atsPlainHttpHint: checkAts(nextUrl) };
    throw new Error(second.text.trim() || `HTTP ${second.status}`);
  }
  throw new Error(first.text.trim() || `HTTP ${first.status}`);
}

export async function fetchPreviewSourceWithRenewal(active: MediaPreviewTarget, projId: number | null, signal: AbortSignal, initialUrl: string, maxRenewals = 1): Promise<PreviewSourceFetchResult> {
  const allowed = Math.max(0, Math.min(1, maxRenewals));
  const fetchFresh = async (): Promise<PreviewSourceFetchResult | null> => {
    const tokenUrl = await issueMediaPreviewToken(active, projId, signal);
    if (!tokenUrl) return null;
    const resp = await probePreviewOnce(tokenUrl, 'GET', signal);
    if (resp.ok) return { text: resp.text, renewedUrl: tokenUrl };
    throw new Error(resp.text.trim() || `HTTP ${resp.status}`);
  };
  let used = 0, firstErr: unknown = null;
  if (initialUrl) {
    try {
      const first = await probePreviewOnce(initialUrl, 'GET', signal);
      if (first.ok) return { text: first.text };
      const errMsg = first.text.trim() || `HTTP ${first.status}`;
      const isTokUrl = !initialUrl.toLowerCase().startsWith('file://') && !active.url.toLowerCase().startsWith('botflow://app/__local_media') && initialUrl.includes('/file/');
      if (isTokUrl && isRenewablePreviewFailure(first.status, first.text)) {
        if (used++ < allowed) {
          const r = await fetchFresh();
          if (r) return r;
        }
        throw new Error(errMsg);
      }
      if (GENUINE_DENIAL_RE.test(first.text) || first.status === 403) throw new Error(errMsg);
      firstErr = new Error(errMsg);
    } catch (err) {
      if (signal.aborted || (err instanceof Error && GENUINE_DENIAL_RE.test(err.message))) throw err;
      firstErr = err;
    }
  }
  if (used < allowed && Boolean(active.path || active.sha256) && (isCrossDeviceOrAmbiguousOrigin(active.path, active) || connStore.status === 'connected')) {
    const fb = await fetchFresh();
    if (fb) return fb;
  }
  throw firstErr instanceof Error ? firstErr : new Error('无法读取文件内容');
}

async function fetchBinaryOnce(url: string, signal: AbortSignal): Promise<{ ok: true; status: number; bytes: Uint8Array; text: string } | { ok: false; status: number; text: string }> {
  try {
    const res = await fetch(url, { method: 'GET', signal });
    return res.ok ? { ok: true, status: res.status, bytes: new Uint8Array(await res.arrayBuffer()), text: '' } : { ok: false, status: res.status, text: await res.text().catch(() => '') };
  } catch (err) {
    if (signal.aborted || typeof hostBridge.nativeHttpRequest !== 'function') throw err;
    const resp = await hostBridge.nativeHttpRequest({ url, method: 'GET', timeoutMs: PREVIEW_TOKEN_RPC_TIMEOUT_MS });
    if (signal.aborted) throw Object.assign(new Error('Aborted'), { name: 'AbortError' });
    const b64 = (resp as { bodyBase64?: string }).bodyBase64;
    if (resp.ok && resp.status >= 200 && resp.status < 300) {
      const bytes = b64 ? decodeBase64Bytes(b64) : null;
      return { ok: true, status: resp.status, bytes: bytes ?? new TextEncoder().encode(resp.bodyText ?? ''), text: '' };
    }
    return { ok: false, status: resp.status, text: resp.bodyText ?? '' };
  }
}

export async function fetchPreviewBinaryWithRenewal(active: MediaPreviewTarget, projId: number | null, signal: AbortSignal, initialUrl: string, maxRenewals = 1): Promise<{ bytes: Uint8Array; renewedUrl?: string }> {
  const first = initialUrl ? await fetchBinaryOnce(initialUrl, signal) : { ok: false as const, status: 404, text: '' };
  if (first.ok) return { bytes: first.bytes };
  if (maxRenewals >= 1 && (first.status === 401 || isRenewablePreviewFailure(first.status, first.text))) {
    const nextUrl = await issueMediaPreviewToken(active, projId, signal);
    if (nextUrl) {
      const second = await fetchBinaryOnce(nextUrl, signal);
      if (second.ok) return { bytes: second.bytes, renewedUrl: nextUrl };
      throw new Error(second.text.trim() || `HTTP ${second.status}`);
    }
  }
  throw new Error(first.text.trim() || `HTTP ${first.status}`);
}

async function inflatePdfStream(data: Uint8Array): Promise<string> {
  if (typeof DecompressionStream === 'undefined') return '';
  const copy = data.slice();
  for (const fmt of ['deflate', 'deflate-raw'] as const) {
    let timer: ReturnType<typeof setTimeout> | null = null;
    try {
      const ds = new DecompressionStream(fmt);
      const w = ds.writable.getWriter();
      void w.write(copy).then(() => w.close()).catch(() => undefined);
      const buf = await Promise.race([new Response(ds.readable).arrayBuffer(), new Promise<never>((_, rej) => { timer = setTimeout(() => rej(new Error('inflate_timeout')), 2000); })]);
      return new TextDecoder('latin1').decode(buf);
    } catch (err) { void err; } finally { if (timer !== null) clearTimeout(timer); }
  }
  return '';
}

function decodePdfStr(raw: string, hex = false): string {
  if (!hex) return raw.replace(/\\([nrtbf()\\]|[0-7]{1,3})/g, (_, e: string) => (e === 'n' ? '\n' : e === 'r' ? '\r' : e === 't' ? '\t' : /^[0-7]+$/.test(e) ? String.fromCharCode(parseInt(e, 8)) : e));
  const clean = raw.replace(/\s+/g, '');
  const bytes = Uint8Array.from({ length: Math.floor(clean.length / 2) }, (_, i) => parseInt(clean.slice(i * 2, i * 2 + 2), 16) || 0);
  return new TextDecoder(bytes[0] === 0xfe && bytes[1] === 0xff ? 'utf-16be' : 'utf-8', { fatal: false }).decode(bytes[0] === 0xfe && bytes[1] === 0xff ? bytes.subarray(2) : bytes);
}

function extractPdfTextOps(chunk: string): string {
  const lines: string[] = [];
  const flush = (buf: string[]): void => { const ln = buf.join('').replace(/[\x00-\x08\x0b\x0c\x0e-\x1f]+/g, ' ').replace(/[ \t]+/g, ' ').trim(); if (ln) lines.push(ln); buf.length = 0; };
  const tokRe = /\(([^()\\]*(?:\\.[^()\\]*)*)\)\s*(Tj|'|"|\r?\n)|\[([\s\S]*?)\]\s*TJ|<([0-9A-Fa-f\s]{2,})>\s*(Tj|'|")|\b(T\*|Td|TD|Tm)\b/g;
  for (const blk of chunk.match(/BT[\s\S]*?ET/g) ?? (/(?:Tj|TJ)\b/.test(chunk) ? [chunk] : [])) {
    const cur: string[] = [];
    for (const m of blk.matchAll(tokRe)) {
      if (m[6]) { flush(cur); continue; }
      if (m[2] === "'" || m[2] === '"') flush(cur);
      if (m[1]) cur.push(decodePdfStr(m[1]));
      else if (m[3]) for (const s of m[3].matchAll(/\(([^()\\]*(?:\\.[^()\\]*)*)\)|<([0-9A-Fa-f\s]{2,})>/g)) cur.push(s[1] ? decodePdfStr(s[1]) : decodePdfStr(s[2] ?? '', true));
      else if (m[4]) cur.push(decodePdfStr(m[4], true));
      const ch = blk.charCodeAt((m.index ?? 0) + m[0].length);
      if (ch === 10 || ch === 13) flush(cur);
    }
    flush(cur);
  }
  return lines.join('\n');
}

export async function inspectPdfBytes(input: ArrayBuffer | Uint8Array): Promise<PdfInlineSummary> {
  const bytes = input instanceof Uint8Array ? input : new Uint8Array(input), raw = new TextDecoder('latin1').decode(bytes);
  const validPdf = raw.startsWith('%PDF-') || raw.slice(0, 1024).includes('%PDF-'), collected: string[] = [];
  const streamRe = /<<([\s\S]{0,600}?)>>\s*stream\r?\n/g;
  let streamCount = 0;
  for (let m = streamRe.exec(raw); m && streamCount < 64; m = streamRe.exec(raw)) {
    const start = streamRe.lastIndex;
    let end = raw.indexOf('endstream', start);
    if (end <= start) break;
    streamCount += 1;
    while (end > start && (bytes[end - 1] === 10 || bytes[end - 1] === 13)) end -= 1;
    const txt = /\/FlateDecode\b/.test(m[1]) ? await inflatePdfStream(bytes.subarray(start, end)) : raw.slice(start, end);
    const extracted = txt ? extractPdfTextOps(txt) : '';
    if (extracted) collected.push(extracted);
  }
  if (streamCount === 0 && extractPdfTextOps(raw)) collected.push(extractPdfTextOps(raw));
  return { validPdf, pageCount: validPdf ? Math.max(1, raw.match(/\/Type\s*\/Page(?![A-Za-z])/g)?.length ?? 0) : 0, sizeBytes: bytes.byteLength, text: collected.join('\n\n').slice(0, 24_000).trim() };
}

export function parseZipCentralDirectory(input: ArrayBuffer | Uint8Array, depth = 0): ZipEntrySummary[] {
  const bytes = input instanceof Uint8Array ? input : new Uint8Array(input);
  if (bytes.length < 22) return [];
  const dv = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  let eocd = -1;
  for (let i = bytes.length - 22, floor = Math.max(0, bytes.length - 65557); i >= floor; i -= 1) if (dv.getUint32(i, true) === 0x06054b50) { eocd = i; break; }
  if (eocd < 0) return [];
  const utf8 = new TextDecoder('utf-8', { fatal: false });
  const entries: ZipEntrySummary[] = [];
  for (let i = 0, total = Math.min(80, dv.getUint16(eocd + 10, true)), off = dv.getUint32(eocd + 16, true); i < total && off + 46 <= bytes.length && dv.getUint32(off, true) === 0x02014b50; i += 1) {
    const nLen = dv.getUint16(off + 28, true);
    if (off + 46 + nLen > bytes.length) break;
    const name = utf8.decode(bytes.subarray(off + 46, off + 46 + nLen));
    entries.push({ name, size: dv.getUint32(off + 24, true), isDir: name.endsWith('/') });
    const lOff = dv.getUint32(off + 42, true);
    if (depth === 0 && !name.endsWith('/') && dv.getUint16(off + 10, true) === 0 && /\.zip$/i.test(name) && lOff + 30 <= bytes.length && dv.getUint32(lOff, true) === 0x04034b50) {
      const ds = lOff + 30 + dv.getUint16(lOff + 26, true) + dv.getUint16(lOff + 28, true);
      const cSz = dv.getUint32(off + 20, true);
      if (ds + cSz <= bytes.length) for (const ch of parseZipCentralDirectory(bytes.subarray(ds, ds + cSz), 1)) entries.push({ name: `${name}/${ch.name}`, size: ch.size, isDir: ch.isDir });
    }
    off += 46 + nLen + dv.getUint16(off + 30, true) + dv.getUint16(off + 32, true);
  }
  return entries;
}

export function formatMediaPreviewErr(err: unknown): string {
  return (isRpcError(err) && (err.code === -1001 || err.errorName === 'RPC_TIMEOUT')) || (err instanceof Error && /timeout|超时/i.test(err.message)) ? '预览准备超时，请重试' : err instanceof Error ? err.message : '无法读取文件内容';
}

export function portalToBody(node: HTMLElement): { destroy: () => void } {
  if (typeof document !== 'undefined' && document.body && node.parentElement !== document.body) {
    document.body.appendChild(node);
  }
  return { destroy: () => node.remove() };
}

export function attachTextFullscreenDismiss(onDismiss: () => void): () => void {
  if (typeof window === 'undefined') return () => undefined;
  const handle = (ev: Event): boolean => {
    if (ev.defaultPrevented) return false;
    ev.preventDefault();
    ev.stopImmediatePropagation?.();
    const detail = (ev as CustomEvent<{ handled?: boolean; layer?: string }>).detail;
    if (detail && typeof detail === 'object') Object.assign(detail, { handled: true, layer: 'media_preview_fullscreen' });
    onDismiss();
    return true;
  };
  const win = window as unknown as Record<symbol, Set<(ev: Event) => boolean> | undefined>;
  const set = (win[Symbol.for('bf.lightbox.phoneBack')] ??= new Set());
  set.add(handle);
  const onPhoneBack = (ev: Event): void => { handle(ev); };
  const onKeyDown = (ev: KeyboardEvent): void => {
    if (ev.key !== 'Escape' || ev.isComposing) return;
    ev.preventDefault();
    ev.stopPropagation();
    onDismiss();
  };
  window.addEventListener('bf:phone-back', onPhoneBack, true);
  window.addEventListener('keydown', onKeyDown, true);
  return () => {
    set.delete(handle);
    window.removeEventListener('bf:phone-back', onPhoneBack, true);
    window.removeEventListener('keydown', onKeyDown, true);
  };
}

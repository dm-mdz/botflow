import { createHash, randomBytes } from 'node:crypto';
import net from 'node:net';
import { errMsg } from './index.js';
import type { AutofillField, BrowserViewHost } from './browser-view-host.js';
import { BROWSER_ACT_ACTIONS, executeBrowserAct, type BrowserActAction } from './browser-act-runner.js';
import { parseCuaBorderState, type CuaBorderStatePayload } from './cua-border-overlay.js';

export const TOPIC_TOOL_STATE = 11, DEFAULT_BRIDGE_REQ_TIMEOUT_MS = 15_000, MIN_BRIDGE_REQ_TIMEOUT_MS = 1_000, MAX_BRIDGE_REQ_TIMEOUT_MS = 60_000;
const LINK_ID_DM_HELLO = 1, LINK_ID_BROWSER_CDP = 5650, LINK_ID_BROWSER_AUTOFILL = 5652, LINK_ID_BROWSER_ACT = 5656, DM_FRAME_F_SENSITIVE = 4;
const BRIDGE_ERR_RULES: ReadonlyArray<readonly [RegExp, string]> = [[/acl/i, 'ACL_BLOCKED'], [/whitelist/i, 'CDP_METHOD_DENIED'], [/debugger/i, 'DEBUGGER_UNAVAILABLE'], [/origin mismatch|http\(s\) origin/i, 'AUTOFILL_ORIGIN_MISMATCH'], [/timed out/i, 'CDP_TIMEOUT']];
export type BrowserBridgeReplyMethod = 'tool.browser.cdp' | 'tool.browser.autofill' | 'tool.browser.act';
export interface BrowserCdpReqPayload { readonly kind: 'browser_cdp_req'; readonly req_id: string; readonly proj_id: number; readonly tab_id?: string; readonly peer_id?: string; readonly timeout_ms?: number; readonly method: string; readonly params?: Record<string, unknown>; readonly acl_rules?: readonly unknown[]; }
export interface BrowserAutofillReqPayload { readonly kind: 'browser_autofill_req'; readonly req_id: string; readonly proj_id: number; readonly tab_id?: string; readonly peer_id?: string; readonly timeout_ms?: number; readonly expected_origin: string; readonly fields: ReadonlyArray<{ selector: string; value?: string; value_b64?: string }>; readonly reply_method?: 'tool.browser.cdp' | 'tool.browser.autofill'; }
export interface BrowserActReqPayload { readonly kind: 'browser_act_req'; readonly req_id: string; readonly proj_id: number; readonly bot_id?: number; readonly tab_id?: string; readonly peer_id?: string; readonly timeout_ms?: number; readonly action: BrowserActAction; readonly url?: string; readonly params?: Record<string, unknown>; readonly acl_rules?: readonly unknown[]; }
export type BrowserBridgeReq = BrowserCdpReqPayload | BrowserAutofillReqPayload | BrowserActReqPayload;
export interface BrowserBridgeReply { readonly bridge_reply: true; readonly req_id: string; readonly tab_id?: string; readonly peer_id?: string; readonly ok: boolean; readonly result?: unknown; readonly error?: string; readonly code?: string; }
export interface WsLike { onopen: ((ev?: unknown) => void) | null; onmessage: ((ev: { data: unknown }) => void) | null; onclose: ((ev?: unknown) => void) | null; onerror: ((ev?: unknown) => void) | null; send(data: string): void; close(): void; }
export type FetchLike = (url: string, init: { method: string; headers: Record<string, string>; body: string }) => Promise<unknown>;
const unwrapPayload = (raw: Record<string, unknown>): Record<string, unknown> => (raw.payload && typeof raw.payload === 'object' ? raw.payload : raw) as Record<string, unknown>;
const clampReqTimeout = (raw?: number): number => (typeof raw === 'number' && Number.isFinite(raw) ? Math.min(MAX_BRIDGE_REQ_TIMEOUT_MS, Math.max(MIN_BRIDGE_REQ_TIMEOUT_MS, Math.round(raw))) : DEFAULT_BRIDGE_REQ_TIMEOUT_MS);

function encodeMaskedWsFrame(opcode: number, payload: Buffer): Buffer {
  const len = payload.length, mask = randomBytes(4), headLen = len < 126 ? 2 : len < 65536 ? 4 : 10, out = Buffer.allocUnsafe(headLen + 4 + len);
  out[0] = 0x80 | (opcode & 0x0f);
  if (len < 126) out[1] = 0x80 | len; else if (len < 65536) { out[1] = 0x80 | 126; out.writeUInt16BE(len, 2); } else { out[1] = 0x80 | 127; out.writeBigUInt64BE(BigInt(len), 2); }
  mask.copy(out, headLen); for (let i = 0; i < len; i++) out[headLen + 4 + i] = payload[i]! ^ mask[i & 3]!;
  return out;
}
export function createNodeLoopbackWebSocket(rawUrl: string): WsLike {
  const u = new URL(rawUrl), host = u.hostname || '127.0.0.1', port = Number(u.port) || (u.protocol === 'wss:' ? 443 : 80);
  const key = randomBytes(16).toString('base64'), expectedAccept = createHash('sha1').update(`${key}258EAFA5-E914-47DA-95CA-C5AB0DC85B11`).digest('base64');
  let upgraded = false, closed = false, buf = Buffer.alloc(0), fragChunks: Buffer[] = [];
  const sock = net.createConnection({ host, port });
  const ws: WsLike = {
    onopen: null, onmessage: null, onclose: null, onerror: null,
    send(data) { if (upgraded && !closed) sock.write(encodeMaskedWsFrame(0x1, Buffer.from(data, 'utf8'))); },
    close() { if (closed) return; if (upgraded) try { sock.write(encodeMaskedWsFrame(0x8, Buffer.alloc(0))); } catch { /* ignore */ } sock.destroy(); },
  };
  const emitClose = () => { if (!closed) { closed = true; ws.onclose?.(); } };
  sock.on('connect', () => sock.write(`GET ${u.pathname || '/'}${u.search} HTTP/1.1\r\nHost: ${host}:${port}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: ${key}\r\nSec-WebSocket-Version: 13\r\n\r\n`));
  sock.on('data', (chunk: Buffer) => {
    buf = Buffer.concat([buf, chunk]);
    if (!upgraded) {
      const idx = buf.indexOf('\r\n\r\n'); if (idx < 0) return;
      const hdr = buf.subarray(0, idx).toString('utf8'); buf = buf.subarray(idx + 4);
      if (!/^HTTP\/1\.1\s+101\b/i.test(hdr) || /^sec-websocket-accept:\s*(.+)$/im.exec(hdr)?.[1]?.trim() !== expectedAccept) { sock.destroy(); return; }
      upgraded = true; ws.onopen?.();
    }
    while (buf.length >= 2) {
      const fin = (buf[0]! & 0x80) !== 0, opcode = buf[0]! & 0x0f, masked = (buf[1]! & 0x80) !== 0; let len = buf[1]! & 0x7f, off = 2;
      if (len === 126) { if (buf.length < 4) return; len = buf.readUInt16BE(2); off = 4; } else if (len === 127) { if (buf.length < 10) return; len = Number(buf.readBigUInt64BE(2)); off = 10; }
      const maskOff = off; if (masked) off += 4;
      if (buf.length < off + len) return;
      const payload = Buffer.from(buf.subarray(off, off + len)); if (masked) for (let i = 0; i < len; i++) payload[i] = payload[i]! ^ buf[maskOff + (i & 3)]!;
      buf = buf.subarray(off + len);
      if (opcode === 0x8) { sock.destroy(); return; }
      if (opcode === 0x9) { if (!closed) sock.write(encodeMaskedWsFrame(0xa, payload)); continue; }
      if (opcode === 0x1 || opcode === 0x0) { fragChunks.push(payload); if (fin) { const text = Buffer.concat(fragChunks).toString('utf8'); fragChunks = []; ws.onmessage?.({ data: text }); } }
    }
  });
  sock.on('error', (err) => { ws.onerror?.(err); emitClose(); }); sock.on('close', emitClose);
  return ws;
}
export function parseBrowserBridgeRequest(raw: unknown): BrowserBridgeReq | null {
  if (!raw || typeof raw !== 'object') return null;
  const msg = raw as Record<string, unknown>; if (typeof msg.topic === 'number' && msg.topic !== TOPIC_TOOL_STATE) return null;
  const p = unwrapPayload(msg), reqId = typeof p.req_id === 'string' ? p.req_id.trim() : '', projId = Number(p.proj_id ?? 0);
  if (!reqId || !Number.isFinite(projId)) return null;
  const common = { ...(typeof p.tab_id === 'string' && p.tab_id.trim() ? { tab_id: p.tab_id.trim() } : {}), ...(typeof p.peer_id === 'string' && p.peer_id.trim() ? { peer_id: p.peer_id.trim() } : {}), ...(typeof p.timeout_ms === 'number' && Number.isFinite(p.timeout_ms) ? { timeout_ms: p.timeout_ms } : {}) };
  if (p.kind === 'browser_cdp_req' && typeof p.method === 'string' && p.method.trim()) return { kind: 'browser_cdp_req', req_id: reqId, proj_id: projId, ...common, method: p.method.trim(), params: p.params && typeof p.params === 'object' && !Array.isArray(p.params) ? (p.params as Record<string, unknown>) : {}, ...(Array.isArray(p.acl_rules) ? { acl_rules: p.acl_rules } : {}) };
  if (p.kind === 'browser_act_req' && typeof p.action === 'string' && BROWSER_ACT_ACTIONS.has(p.action.trim())) {
    const params = p.params && typeof p.params === 'object' && !Array.isArray(p.params) ? (p.params as Record<string, unknown>) : {};
    return { kind: 'browser_act_req', req_id: reqId, proj_id: projId, ...common, ...(typeof p.bot_id === 'number' && Number.isFinite(p.bot_id) ? { bot_id: p.bot_id } : {}), action: p.action.trim() as BrowserActAction, ...(typeof p.url === 'string' && p.url.trim() ? { url: p.url.trim() } : {}), params, ...(Array.isArray(p.acl_rules) ? { acl_rules: p.acl_rules } : {}) };
  }
  if (p.kind === 'browser_autofill_req' && typeof p.expected_origin === 'string' && Array.isArray(p.fields)) {
    const fields = p.fields.filter((f): f is Record<string, unknown> => Boolean(f && typeof f === 'object' && (typeof (f as Record<string, unknown>).selector === 'string' || (f as Record<string, unknown>).selector === undefined))).map((f) => ({ selector: typeof f.selector === 'string' ? f.selector : '', ...(typeof f.value === 'string' ? { value: f.value } : {}), ...(typeof f.value_b64 === 'string' ? { value_b64: f.value_b64 } : {}) }));
    return { kind: 'browser_autofill_req', req_id: reqId, proj_id: projId, ...common, expected_origin: p.expected_origin, fields, reply_method: p.reply_method === 'tool.browser.autofill' ? 'tool.browser.autofill' : 'tool.browser.cdp' };
  }
  return null;
}
const encodeFieldBytes = (f: { value?: string; value_b64?: string }): Uint8Array => { if (typeof f.value_b64 === 'string') { const b = Buffer.from(f.value_b64, 'base64'); return new Uint8Array(b.buffer, b.byteOffset, b.byteLength); } return new TextEncoder().encode(f.value ?? ''); };
const classifyBridgeErrorCode = (err: unknown, isAf: boolean): string => String((err as { code?: unknown })?.code ?? '').trim() || (BRIDGE_ERR_RULES.find(([re]) => re.test(errMsg(err)))?.[1] ?? (isAf ? 'AUTOFILL_FAILED' : 'CDP_EXEC_FAILED'));
export async function executeBrowserBridgeRequest(req: BrowserBridgeReq, browserViews: BrowserViewHost, postReply: (reply: BrowserBridgeReply, method: BrowserBridgeReplyMethod) => Promise<void>, timeoutOverrideMs?: number): Promise<BrowserBridgeReply> {
  const isAf = req.kind === 'browser_autofill_req', isAct = req.kind === 'browser_act_req', replyMethod: BrowserBridgeReplyMethod = isAct ? 'tool.browser.act' : isAf ? (req.reply_method ?? 'tool.browser.cdp') : 'tool.browser.cdp';
  const echo = { ...(req.tab_id ? { tab_id: req.tab_id } : {}), ...(req.peer_id ? { peer_id: req.peer_id } : {}) }, timeoutMs = timeoutOverrideMs ?? clampReqTimeout(req.timeout_ms);
  let timer: ReturnType<typeof setTimeout> | null = null, reply: BrowserBridgeReply;
  const runWork = async (): Promise<unknown> => {
    if (isAct) { if (req.acl_rules) browserViews.setProjectAcl(req.proj_id, req.acl_rules); return executeBrowserAct(browserViews, { proj_id: req.proj_id, ...(req.bot_id !== undefined ? { bot_id: req.bot_id } : {}), tab_id: req.tab_id, peer_id: req.peer_id, action: req.action, ...(req.url ? { url: req.url } : {}), params: req.params }); }
    if (!isAf) { if (req.acl_rules) browserViews.setProjectAcl(req.proj_id, req.acl_rules); return (await browserViews.sendCdpCommand(req.proj_id, req.method, req.params, req.tab_id)) ?? {}; }
    const fields: AutofillField[] = req.fields.map((f) => ({ selector: f.selector, valueBytes: encodeFieldBytes(f) }));
    return browserViews.autofill(req.proj_id, { expectedOrigin: req.expected_origin, fields }, req.tab_id);
  };
  try {
    const result = await Promise.race([runWork(), new Promise<never>((_r, rej) => { timer = setTimeout(() => rej(Object.assign(new Error(`Browser bridge request timed out (${timeoutMs}ms)`), { code: 'CDP_TIMEOUT' })), timeoutMs); timer.unref?.(); })]);
    reply = { bridge_reply: true, req_id: req.req_id, ...echo, ok: true, result };
  } catch (err) { reply = { bridge_reply: true, req_id: req.req_id, ...echo, ok: false, code: classifyBridgeErrorCode(err, isAf), error: errMsg(err) }; }
  finally { if (timer) clearTimeout(timer); }
  await postReply(reply, replyMethod); return reply;
}
export class CoreBrowserBridge {
  private ws: WsLike | null = null; private wsOpen = false; private timer: ReturnType<typeof setTimeout> | null = null; private stopped = false; private seq = 1; private authToken: string;
  constructor(private readonly opts: { apiBaseUrl: string; wsUrl: string; authToken: string; browserViews: BrowserViewHost; wsFactory?: (url: string) => WsLike; fetchFn?: FetchLike; reconnectDelayMs?: number; httpRetryDelayMs?: number; onCuaBorderState?: (state: CuaBorderStatePayload) => void }) { this.authToken = opts.authToken; }
  private clearTimer(): void { if (this.timer) { clearTimeout(this.timer); this.timer = null; } }
  private closeWs(detachClose: boolean): void { const prev = this.ws; this.ws = null; this.wsOpen = false; if (!prev) return; if (detachClose) prev.onclose = null; try { prev.close(); } catch { /* ignore */ } }
  start(): void { this.stopped = false; this.connect(); }
  updateAuthToken(nextToken: string): void { this.authToken = nextToken; if (this.stopped) return; this.clearTimer(); this.closeWs(true); this.connect(); }
  private connect(): void {
    if (this.stopped || this.ws) return;
    const factory = this.opts.wsFactory ?? (typeof WebSocket !== 'undefined' ? (u: string) => new WebSocket(u) as unknown as WsLike : createNodeLoopbackWebSocket);
    try {
      const ws = factory(this.opts.wsUrl.split('?')[0]); this.ws = ws; this.wsOpen = false;
      ws.onopen = () => { if (this.ws !== ws) return; this.wsOpen = true; ws.send(JSON.stringify({ id: this.seq++, linkId: LINK_ID_DM_HELLO, method: 'dm.hello', flags: DM_FRAME_F_SENSITIVE, params: { role: 'shell', device_form_factor: 'desktop', token: this.authToken } })); };
      ws.onmessage = (ev) => {
        try {
          const parsed = JSON.parse(String(ev.data)) as Record<string, unknown>, p = unwrapPayload(parsed);
          if (p.kind === 'browser_acl_sync' && Array.isArray(p.rules) && Number.isFinite(Number(p.proj_id))) { this.opts.browserViews.setProjectAcl(Number(p.proj_id), p.rules); return; }
          const cua = parseCuaBorderState(parsed); if (cua) { this.opts.onCuaBorderState?.(cua); return; }
          const req = parseBrowserBridgeRequest(parsed); if (req) void executeBrowserBridgeRequest(req, this.opts.browserViews, (r, m) => this.postReply(r, m)).catch(() => {});
        } catch { /* ignore non-JSON frames */ }
      };
      ws.onclose = () => { if (this.ws !== ws) return; this.ws = null; this.wsOpen = false; this.scheduleReconnect(); }; ws.onerror = () => {};
    } catch { this.scheduleReconnect(); }
  }
  private scheduleReconnect(): void { if (this.stopped || this.timer) return; this.timer = setTimeout(() => { this.timer = null; this.connect(); }, this.opts.reconnectDelayMs ?? 1500); this.timer.unref?.(); }
  async postReply(reply: BrowserBridgeReply, method: BrowserBridgeReplyMethod = 'tool.browser.cdp'): Promise<void> {
    const sensitive = method === 'tool.browser.autofill', linkId = sensitive ? LINK_ID_BROWSER_AUTOFILL : method === 'tool.browser.act' ? LINK_ID_BROWSER_ACT : LINK_ID_BROWSER_CDP;
    const body = JSON.stringify({ id: this.seq++, linkId, method, ...(sensitive ? { flags: DM_FRAME_F_SENSITIVE } : {}), params: reply });
    if (this.ws && this.wsOpen) { try { this.ws.send(body); return; } catch { this.wsOpen = false; } }
    const fetchImpl: FetchLike | undefined = this.opts.fetchFn ?? (typeof fetch === 'function' ? (u, i) => fetch(u, i) : undefined); if (!fetchImpl) return;
    const url = `${this.opts.apiBaseUrl.replace(/\/+$/, '')}${sensitive ? '/rpc/sensitive' : '/rpc'}`;
    const headers: Record<string, string> = { 'Content-Type': sensitive ? 'application/json; x-bf-frame-flags=sensitive' : 'application/json', ...(sensitive ? { 'X-BF-Frame-Flags': String(DM_FRAME_F_SENSITIVE) } : {}), ...(this.authToken ? { Authorization: `Bearer ${this.authToken}`, 'X-BotFlow-Token': this.authToken } : {}) };
    try { await fetchImpl(url, { method: 'POST', headers, body }); }
    catch { await new Promise<void>((r) => { const t = setTimeout(r, this.opts.httpRetryDelayMs ?? 200); t.unref?.(); }); await fetchImpl(url, { method: 'POST', headers, body }); }
  }
  stop(): void { this.stopped = true; this.clearTimer(); this.closeWs(false); }
}

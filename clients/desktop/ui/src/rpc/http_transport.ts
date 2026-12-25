import type { RpcMethodName } from '../gen/rpc.gen';
import { FRAME_FLAGS } from '../gen/wire.gen';
import { getCoreEndpoints, hostBridge } from './host_bridge';

export const DEFAULT_RPC_TIMEOUT_MS = 10_000;
export const QUOTA_RPC_TIMEOUT_MS = 28_000;
export const PREVIEW_TOKEN_RPC_TIMEOUT_MS = 25_000;

const QUOTA_METHODS: ReadonlySet<RpcMethodName> = new Set(['acct.quota.probe', 'acct.quota.get']);
const textEncoder = new TextEncoder();

export interface RpcErrorShape {
  code: number;
  name: string;
  message: string;
  missing_cwd?: string;
  proj_id?: number;
  details?: Record<string, unknown>;
  [key: string]: unknown;
}

export class RpcError extends Error {
  readonly code: number;
  readonly errorName: string;
  readonly method: string;
  readonly missing_cwd?: string;
  readonly missingCwd?: string;
  readonly authFailed?: boolean;
  readonly details?: Record<string, unknown>;

  constructor(method: string, shape: RpcErrorShape) {
    super(shape.message || shape.name || `RPC error ${shape.code}`);
    this.name = 'RpcError';
    this.method = method;
    this.code = shape.code;
    this.errorName = shape.name;
    if (shape.auth_failed === true) this.authFailed = true;
    const rawMissingCwd = typeof shape.missing_cwd === 'string' && shape.missing_cwd.trim() ? shape.missing_cwd.trim() : undefined;
    if (rawMissingCwd !== undefined) {
      this.missing_cwd = rawMissingCwd;
      this.missingCwd = rawMissingCwd;
    }
    const extraDetails: Record<string, unknown> = {};
    if (shape.details && typeof shape.details === 'object' && !Array.isArray(shape.details)) {
      Object.assign(extraDetails, shape.details);
    }
    for (const [key, value] of Object.entries(shape)) {
      if (key !== 'code' && key !== 'name' && key !== 'message' && key !== 'details') extraDetails[key] = value;
    }
    if (Object.keys(extraDetails).length > 0) this.details = extraDetails;
  }
}

export interface RpcCallOptions {
  timeoutMs?: number;
  signal?: AbortSignal;
}

export interface RpcTransportRequest {
  url: string;
  method: RpcMethodName;
  linkId: number;
  frameFlags: number;
  headers: Record<string, string>;
  bodyBytes: Uint8Array;
  bodyJson?: string;
  timeoutMs: number;
  signal?: AbortSignal;
}

export interface RpcTransportResponse {
  ok: boolean;
  result?: unknown;
  error?: RpcErrorShape;
}

export type RpcTransportFn = (req: RpcTransportRequest) => Promise<RpcTransportResponse>;

export function wipeBytes(buf: Uint8Array): void {
  buf.fill(0);
}

export function clearSensitiveObject(obj: Record<string, unknown>): void {
  for (const key of Object.keys(obj)) {
    const val = obj[key];
    if (val instanceof Uint8Array) wipeBytes(val);
    else if (val && typeof val === 'object' && !Array.isArray(val)) clearSensitiveObject(val as Record<string, unknown>);
    obj[key] = '';
    delete obj[key];
  }
}

export function resolveRpcTimeout(method: RpcMethodName, opts?: RpcCallOptions): number {
  if (opts?.timeoutMs && opts.timeoutMs > 0) return opts.timeoutMs;
  if (method === 'tool.file.preview_token') return PREVIEW_TOKEN_RPC_TIMEOUT_MS;
  return QUOTA_METHODS.has(method) ? QUOTA_RPC_TIMEOUT_MS : DEFAULT_RPC_TIMEOUT_MS;
}

export function buildRpcHttpRequest(
  id: number, method: RpcMethodName, linkId: number, params: Record<string, unknown>,
  frameFlags: number, opts: RpcCallOptions | undefined, isSensitive: boolean,
): RpcTransportRequest {
  const timeoutMs = resolveRpcTimeout(method, opts);
  const { apiBaseUrl, authToken } = getCoreEndpoints();
  const url = `${apiBaseUrl}${isSensitive ? '/rpc/sensitive' : '/rpc'}`;
  const headers: Record<string, string> = {
    'Content-Type': isSensitive ? 'application/json; x-bf-frame-flags=sensitive' : 'application/json',
  };
  if (isSensitive) headers['X-BF-Frame-Flags'] = String(FRAME_FLAGS.DM_FRAME_F_SENSITIVE);
  if (authToken) headers['Authorization'] = `Bearer ${authToken}`;
  const payloadJson = JSON.stringify({ id, linkId, method, params });
  if (isSensitive) {
    const bodyBytes = textEncoder.encode(payloadJson);
    return { url, method, linkId, frameFlags, headers, bodyBytes, timeoutMs, signal: opts?.signal };
  }
  let cachedBytes: Uint8Array | null = null;
  const req = {
    url,
    method,
    linkId,
    frameFlags,
    headers,
    bodyJson: payloadJson,
    timeoutMs,
    signal: opts?.signal,
  } as RpcTransportRequest;
  Object.defineProperty(req, 'bodyBytes', {
    enumerable: true,
    configurable: true,
    get(): Uint8Array {
      if (cachedBytes === null) cachedBytes = textEncoder.encode(payloadJson);
      return cachedBytes;
    },
  });
  return req;
}

function encodeBase64(bytes: Uint8Array): string {
  let bin = '';
  for (let i = 0; i < bytes.byteLength; i += 0x8000) {
    bin += String.fromCharCode(...bytes.subarray(i, Math.min(i + 0x8000, bytes.byteLength)));
  }
  return btoa(bin);
}

const AUTH_EXPIRED_ERR: RpcErrorShape = {
  code: -10, name: 'DM_PERM', message: '核心服务鉴权已失效，正在同步最新凭证', auth_failed: true,
};

function networkErrorResp(isTimeout: boolean, message: string): RpcTransportResponse {
  return {
    ok: false,
    error: { code: isTimeout ? -1001 : -1000, name: isTimeout ? 'RPC_TIMEOUT' : 'RPC_NETWORK_ERROR', message: message || 'Network error' },
  };
}

export async function executeHttpRpcTransport(req: RpcTransportRequest): Promise<RpcTransportResponse> {
  if (req.signal?.aborted) return networkErrorResp(true, 'Aborted');
  const isSensitive = (req.frameFlags & FRAME_FLAGS.DM_FRAME_F_SENSITIVE) !== 0;
  const nativeHttp = hostBridge.nativeHttpRequest;
  if (typeof nativeHttp === 'function') {
    const copy = new Uint8Array(req.bodyBytes.byteLength);
    copy.set(req.bodyBytes);
    let bodyBase64 = '';
    try {
      bodyBase64 = encodeBase64(copy);
      const nativePromise = nativeHttp({
        url: req.url, method: 'POST', headers: req.headers, bodyBase64, sensitive: isSensitive, timeoutMs: req.timeoutMs,
      });
      const resp = req.signal
        ? await new Promise<Awaited<typeof nativePromise>>((resolve, reject) => {
            const onAbort = () => reject(Object.assign(new Error('Aborted'), { name: 'AbortError' }));
            req.signal!.addEventListener('abort', onAbort, { once: true });
            nativePromise.then(
              (r) => {
                req.signal?.removeEventListener('abort', onAbort);
                resolve(r);
              },
              (e) => {
                req.signal?.removeEventListener('abort', onAbort);
                reject(e);
              },
            );
          })
        : await nativePromise;
      if (resp.status === 401) return { ok: false, error: AUTH_EXPIRED_ERR };
      if (resp.status === 0) return networkErrorResp(Boolean(resp.timeout), resp.error || 'Network error');
      return JSON.parse(resp.bodyText || '{}') as RpcTransportResponse;
    } catch (err) {
      const isAbort = err instanceof Error && err.name === 'AbortError';
      return networkErrorResp(isAbort, err instanceof Error ? err.message : 'Network error');
    } finally {
      bodyBase64 = '';
      if (isSensitive) wipeBytes(copy);
    }
  }

  const controller = new AbortController();
  const timer = setTimeout(() => controller.abort(), req.timeoutMs);
  const onExternalAbort = () => controller.abort();
  req.signal?.addEventListener('abort', onExternalAbort, { once: true });
  try {
    if (!isSensitive && typeof req.bodyJson === 'string') {
      const res = await fetch(req.url, {
        method: 'POST',
        headers: req.headers,
        body: req.bodyJson,
        signal: controller.signal,
      });
      if (res.status === 401) return { ok: false, error: AUTH_EXPIRED_ERR };
      return (await res.json()) as RpcTransportResponse;
    }
    const copy = new Uint8Array(req.bodyBytes.byteLength);
    copy.set(req.bodyBytes);
    try {
      const res = await fetch(req.url, { method: 'POST', headers: req.headers, body: copy, signal: controller.signal });
      if (res.status === 401) return { ok: false, error: AUTH_EXPIRED_ERR };
      return (await res.json()) as RpcTransportResponse;
    } finally {
      if (isSensitive) wipeBytes(copy);
    }
  } catch (err) {
    const isAbort = err instanceof Error && err.name === 'AbortError';
    return networkErrorResp(isAbort, err instanceof Error ? err.message : 'Network error');
  } finally {
    clearTimeout(timer);
    req.signal?.removeEventListener('abort', onExternalAbort);
  }
}

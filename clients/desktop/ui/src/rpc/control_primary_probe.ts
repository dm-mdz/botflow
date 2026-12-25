import { RPC_LINK_IDS } from '../gen/rpc.gen';
import { hostBridge } from './host_bridge';

export interface PrimaryProbeEndpoint {
  host: string;
  port: number;
  authToken: string;
  scheme?: 'http' | 'https';
  timeoutMs?: number;
}

export interface PrimaryProbeResult {
  ok: boolean;
  status: number;
  unauthorized: boolean;
  role: string;
  clusterEpoch: number;
  primaryDeviceId: string;
  localDeviceId: string;
  errorCode: number;
  errorName: string;
}

export function parseLanEndpoint(raw: string): { host: string; port: number; scheme: 'http' | 'https' } | null {
  const trimmed = raw.trim();
  if (!trimmed) return null;
  const scheme: 'http' | 'https' = /^https:\/\//i.test(trimmed) ? 'https' : 'http';
  const noScheme = trimmed.replace(/^https?:\/\//i, '').split('/')[0] ?? '';
  const idx = noScheme.lastIndexOf(':');
  const host = (idx > 0 ? noScheme.slice(0, idx) : noScheme).trim();
  if (!host || /^(?:127\.0\.0\.1|localhost|0\.0\.0\.0|::1|\[::1\])$/i.test(host)) return null;
  const port = idx > 0 ? Number(noScheme.slice(idx + 1)) : 41689;
  if (!Number.isInteger(port) || port <= 0 || port > 65535) return null;
  return { host, port, scheme };
}

function encodeBase64Utf8(text: string): string {
  const bytes = new TextEncoder().encode(text);
  let bin = '';
  for (let i = 0; i < bytes.length; i += 1) bin += String.fromCharCode(bytes[i]!);
  return btoa(bin);
}

export async function probeClusterStatusOnEndpoint(
  opts: PrimaryProbeEndpoint,
): Promise<PrimaryProbeResult> {
  const scheme = opts.scheme ?? 'http';
  const timeoutMs = opts.timeoutMs ?? 2500;
  const url = `${scheme}://${opts.host}:${opts.port}/rpc`;
  const payload = JSON.stringify({
    link_id: RPC_LINK_IDS['dev.cluster.status'],
    method: 'dev.cluster.status',
    params: {},
  });
  const headers: Record<string, string> = {
    'Content-Type': 'application/json',
    ...(opts.authToken ? { Authorization: `Bearer ${opts.authToken}` } : {}),
  };

  let status = 0;
  let bodyText = '';
  try {
    if (hostBridge.nativeHttpRequest) {
      const resp = await hostBridge.nativeHttpRequest({
        url,
        method: 'POST',
        headers,
        bodyBase64: encodeBase64Utf8(payload),
        timeoutMs,
      });
      status = Number(resp.status ?? 0);
      bodyText = resp.bodyText ?? '';
      if (!resp.ok && status === 0) {
        return {
          ok: false,
          status: 0,
          unauthorized: false,
          role: '',
          clusterEpoch: 0,
          primaryDeviceId: '',
          localDeviceId: '',
          errorCode: resp.timeout ? -1001 : -1000,
          errorName: resp.timeout ? 'PROBE_TIMEOUT' : 'PROBE_UNREACHABLE',
        };
      }
    } else {
      const ctrl = typeof AbortController !== 'undefined' ? new AbortController() : null;
      const timer = ctrl ? setTimeout(() => ctrl.abort(), timeoutMs) : null;
      try {
        const res = await fetch(url, {
          method: 'POST',
          headers,
          body: payload,
          ...(ctrl ? { signal: ctrl.signal } : {}),
        });
        status = res.status;
        bodyText = await res.text();
      } finally {
        if (timer !== null) clearTimeout(timer);
      }
    }
  } catch (err) {
    const isAbort = err instanceof Error && err.name === 'AbortError';
    return {
      ok: false,
      status: 0,
      unauthorized: false,
      role: '',
      clusterEpoch: 0,
      primaryDeviceId: '',
      localDeviceId: '',
      errorCode: isAbort ? -1001 : -1000,
      errorName: isAbort ? 'PROBE_TIMEOUT' : 'PROBE_UNREACHABLE',
    };
  }

  if (status === 401 || status === 403) {
    return {
      ok: false,
      status,
      unauthorized: true,
      role: '',
      clusterEpoch: 0,
      primaryDeviceId: '',
      localDeviceId: '',
      errorCode: status,
      errorName: 'HTTP_401',
    };
  }

  let parsed: Record<string, unknown> | null = null;
  try {
    const raw = JSON.parse(bodyText) as unknown;
    if (raw && typeof raw === 'object') parsed = raw as Record<string, unknown>;
  } catch {
    parsed = null;
  }
  const okFlag = status === 200 && parsed?.ok === true;
  const result = (parsed?.result && typeof parsed.result === 'object'
    ? parsed.result
    : parsed) as Record<string, unknown> | null;
  const errObj = (parsed?.error && typeof parsed.error === 'object'
    ? parsed.error
    : null) as Record<string, unknown> | null;
  return {
    ok: okFlag,
    status,
    unauthorized: false,
    role: String(result?.role ?? '').trim().toUpperCase(),
    clusterEpoch: Number(result?.cluster_epoch ?? result?.epoch ?? 0),
    primaryDeviceId: String(result?.primary_device_id ?? result?.primaryDeviceId ?? '').trim(),
    localDeviceId: String(result?.local_device_id ?? result?.localDeviceId ?? '').trim(),
    errorCode: okFlag ? 0 : Number(errObj?.code ?? (status || -1)),
    errorName: okFlag ? '' : String(errObj?.name ?? (status ? `HTTP_${status}` : 'PROBE_BAD_JSON')),
  };
}

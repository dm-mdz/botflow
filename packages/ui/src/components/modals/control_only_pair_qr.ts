/**
 * QR scan payload parsing & recovery message helper for ControlOnlyPairModal (T3-R2-S2 / #41788).
 */
import type { NativePairResult } from '../../app/host_platform_adapter';
import { readWindowBfHost } from '../../app/host_platform_adapter';
import { hasNativeQrBridge, scanNativeQr } from '../../bindings/actions/mobile_bridge_actions';

export function parseHostAndPort(raw: string): { host: string; port: number } {
  const trimmed = raw.trim();
  if (!trimmed) return { host: '', port: 41689 };
  const noScheme = trimmed.replace(/^https?:\/\//i, '').split('/')[0] ?? '';
  const idx = noScheme.lastIndexOf(':');
  if (idx > 0) {
    const portNum = Number(noScheme.slice(idx + 1));
    if (Number.isInteger(portNum) && portNum > 0 && portNum <= 65535) {
      return { host: noScheme.slice(0, idx).trim(), port: portNum };
    }
  }
  return { host: noScheme.trim(), port: 41689 };
}

export type QrPairOutcome =
  | {
      kind: 'paired';
      res: NativePairResult;
    }
  | {
      kind: 'prefill_host';
      host: string;
      port: number;
      notice: string;
    }
  | {
      kind: 'fallback_legacy';
    }
  | {
      kind: 'permission_denied';
      message: string;
    }
  | {
      kind: 'unsupported';
      message: string;
    }
  | {
      kind: 'error';
      message: string;
    };

function parseScannedQrText(rawText: string, nowMs = Date.now()): QrPairOutcome {
  let obj: Record<string, unknown>;
  try {
    const parsed: unknown = JSON.parse(rawText);
    if (!parsed || typeof parsed !== 'object' || Array.isArray(parsed)) {
      return { kind: 'error', message: 'Invalid QR pairing payload format' };
    }
    obj = parsed as Record<string, unknown>;
  } catch {
    return { kind: 'error', message: 'QR payload is not valid JSON' };
  }

  const expiresAt = Number(obj.expires_at_ms ?? obj.expiresAtMs ?? 0);
  if (Number.isFinite(expiresAt) && expiresAt > 0 && expiresAt <= nowMs) {
    return { kind: 'error', message: 'QR pairing code has expired (300s limit)' };
  }

  const host = String(obj.host ?? '').trim();
  const portRaw = Number(obj.port ?? 41689);
  const port = Number.isInteger(portRaw) && portRaw > 0 && portRaw <= 65535 ? portRaw : 41689;
  const authToken = String(obj.authToken ?? obj.token ?? '').trim();
  const apiBaseUrl =
    String(obj.apiBaseUrl ?? '').trim() || (host ? `http://${host}:${port}` : '');
  const wsUrl =
    String(obj.wsUrl ?? '').trim() ||
    (apiBaseUrl ? `${apiBaseUrl.replace(/^http/i, 'ws').replace(/\/+$/, '')}/ws` : '');

  if (apiBaseUrl && authToken) {
    return {
      kind: 'paired',
      res: {
        ok: true,
        apiBaseUrl,
        wsUrl,
        authToken,
        primaryDeviceId: String(obj.primaryDeviceId ?? obj.device_id ?? '').trim() || undefined,
        primaryDeviceName: String(obj.primaryDeviceName ?? obj.device_name ?? '').trim() || undefined,
        spkiFingerprint: String(obj.spkiFingerprint ?? obj.spki_fingerprint ?? '').trim() || undefined,
      },
    };
  }
  if (host) {
    return { kind: 'prefill_host', host, port, notice: `${host}:${port}` };
  }
  return { kind: 'error', message: 'QR payload missing host or pairing credentials' };
}

function parseBotflowPairUri(rawUri: string, nowMs: number): QrPairOutcome {
  let url: URL;
  try {
    url = new URL(rawUri);
  } catch {
    return { kind: 'error', message: 'Invalid manual pairing URI format' };
  }
  const params = url.searchParams;
  const expRaw = Number(params.get('expires_at_ms') ?? params.get('expiresAtMs') ?? params.get('exp') ?? 0);
  const expMs = Number.isFinite(expRaw) && expRaw > 0 ? (expRaw < 1e12 ? expRaw * 1000 : expRaw) : 0;
  if (expMs > 0 && expMs <= nowMs) {
    return { kind: 'error', message: 'Manual pairing code has expired (300s limit)' };
  }

  const host = (params.get('host') ?? '').trim();
  const portRaw = Number(params.get('port') ?? 41689);
  const port = Number.isInteger(portRaw) && portRaw > 0 && portRaw <= 65535 ? portRaw : 41689;
  const authToken = (
    params.get('authToken') ??
    params.get('token') ??
    params.get('pair_code') ??
    params.get('code') ??
    ''
  ).trim();
  const apiBaseUrl =
    (params.get('apiBaseUrl') ?? params.get('api_base_url') ?? '').trim() ||
    (host ? `http://${host}:${port}` : '');
  const wsUrl =
    (params.get('wsUrl') ?? params.get('ws_url') ?? '').trim() ||
    (apiBaseUrl ? `${apiBaseUrl.replace(/^http/i, 'ws').replace(/\/+$/, '')}/ws` : '');

  if (apiBaseUrl && authToken) {
    return {
      kind: 'paired',
      res: {
        ok: true,
        apiBaseUrl,
        wsUrl,
        authToken,
        primaryDeviceId: (params.get('primaryDeviceId') ?? params.get('device_id') ?? '').trim() || undefined,
        primaryDeviceName: (params.get('primaryDeviceName') ?? params.get('device_name') ?? '').trim() || undefined,
        spkiFingerprint: (params.get('spkiFingerprint') ?? params.get('spki_fingerprint') ?? params.get('spki') ?? '').trim() || undefined,
      },
    };
  }
  if (host) {
    return { kind: 'prefill_host', host, port, notice: `${host}:${port}` };
  }
  return { kind: 'error', message: 'Manual pairing URI missing host or credentials' };
}

export function parseManualPairCode(rawInput: string, en: boolean, nowMs = Date.now()): QrPairOutcome {
  const trimmed = rawInput.trim();
  if (!trimmed) {
    return {
      kind: 'error',
      message: en
        ? 'Enter a manual pairing code or link copied from your primary computer.'
        : '请输入从主电脑复制的配对码或配对链接。',
    };
  }
  const outcome = /^botflow:\/\//i.test(trimmed)
    ? parseBotflowPairUri(trimmed, nowMs)
    : parseScannedQrText(trimmed, nowMs);
  if (outcome.kind === 'error') {
    return {
      kind: 'error',
      message: en ? outcome.message : `手动配对码无效：${outcome.message}`,
    };
  }
  return outcome;
}

export async function runNativeQrPairScan(en: boolean): Promise<QrPairOutcome> {
  const hasExplicitQr = hasNativeQrBridge();
  const rawHost = readWindowBfHost();
  const hasLegacyNativePair = typeof rawHost?.nativePairPrimary === 'function';

  if (!hasExplicitQr && hasLegacyNativePair) {
    return { kind: 'fallback_legacy' };
  }

  const qrRes = await scanNativeQr();
  if (qrRes.ok) {
    const parsed = parseScannedQrText(qrRes.data.rawText);
    if (parsed.kind === 'error') {
      return {
        kind: 'error',
        message: en ? parsed.message : `二维码配对信息无效：${parsed.message}`,
      };
    }
    return parsed;
  }

  if (qrRes.errorCode === 'permission_denied') {
    return {
      kind: 'permission_denied',
      message: en
        ? 'Camera permission denied. Enable camera access in OS Settings, or enter your LAN address manually above.'
        : '相机权限已被拒绝，请前往系统设置开启相机权限，或在上方手动输入主电脑地址与账号登录。',
    };
  }
  if (qrRes.errorCode === 'unsupported_on_host') {
    return {
      kind: 'unsupported',
      message: en
        ? 'QR scanner is unsupported on this host — enter your primary computer address and credentials manually above.'
        : '当前设备不支持原生扫码，请在上方手动输入主电脑地址与账号完成配对。',
    };
  }
  if (qrRes.errorCode === 'expired_ticket') {
    return {
      kind: 'error',
      message: en
        ? 'Pairing QR code has expired. Refresh the QR code on your primary computer and try again.'
        : '配对二维码已过期（超过 300 秒），请在主电脑刷新二维码后重试。',
    };
  }
  return {
    kind: 'error',
    message: qrRes.message || (en ? 'QR scan failed' : '扫码失败，请重试或手动配对'),
  };
}

/**
 * L0 Transport: fail-closed QR pairing payload verification (TC-CUT-04 #1 / primary_connector parity).
 * Enforces role_tier=1, 300s expiry window, and Ed25519 signature verification via injected verifier.
 * Zero DOM/Svelte/network globals; pure deterministic TS.
 */

export const PAIR_QR_MAX_AGE_MS = 300_000;
export const PAIR_QR_REQUIRED_ROLE_TIER = 1;

export interface PairQrPayload {
  readonly version: number;
  readonly host: string;
  readonly port: number;
  readonly token: string;
  readonly deviceId: string;
  readonly roleTier: number;
  readonly issuedAtMs: number;
  readonly expiresAtMs: number;
  readonly spkiFingerprint: string;
  readonly pubkeyB64: string;
  readonly signatureB64: string;
  readonly canonicalMessage: string;
}

export type PairQrSignatureVerifier = (
  message: string,
  signatureB64: string,
  pubkeyB64: string,
) => boolean | Promise<boolean>;

export type PairQrVerifyFailureReason =
  | 'invalid_json'
  | 'missing_required_field'
  | 'invalid_role_tier'
  | 'expired'
  | 'future_timestamp'
  | 'missing_signature'
  | 'signature_invalid'
  | 'verifier_error';

export type PairQrVerifyResult =
  | { readonly ok: true; readonly payload: PairQrPayload }
  | { readonly ok: false; readonly reason: PairQrVerifyFailureReason; readonly detail?: string };

function readNonEmptyString(obj: Record<string, unknown>, key: string): string {
  const val = obj[key];
  return typeof val === 'string' ? val.trim() : '';
}

function readFiniteInt(obj: Record<string, unknown>, key: string): number | null {
  const val = Number(obj[key]);
  return Number.isFinite(val) ? Math.trunc(val) : null;
}

export function buildPairQrCanonicalMessage(fields: {
  host: string;
  port: number;
  deviceId: string;
  roleTier: number;
  issuedAtMs: number;
  expiresAtMs: number;
  spkiFingerprint: string;
}): string {
  return [
    fields.host,
    String(fields.port),
    fields.deviceId,
    String(fields.roleTier),
    String(fields.issuedAtMs),
    String(fields.expiresAtMs),
    fields.spkiFingerprint,
  ].join('|');
}

export function parsePairQrPayload(rawInput: string | Record<string, unknown>): PairQrVerifyResult {
  let obj: Record<string, unknown>;
  if (typeof rawInput === 'string') {
    try {
      const parsed: unknown = JSON.parse(rawInput);
      if (!parsed || typeof parsed !== 'object' || Array.isArray(parsed)) {
        return { ok: false, reason: 'invalid_json', detail: 'QR payload must be a JSON object' };
      }
      obj = parsed as Record<string, unknown>;
    } catch {
      return { ok: false, reason: 'invalid_json', detail: 'Malformed QR JSON' };
    }
  } else if (rawInput && typeof rawInput === 'object' && !Array.isArray(rawInput)) {
    obj = rawInput;
  } else {
    return { ok: false, reason: 'invalid_json', detail: 'Invalid QR input type' };
  }

  const host = readNonEmptyString(obj, 'host');
  const port = readFiniteInt(obj, 'port');
  const token = readNonEmptyString(obj, 'token');
  const deviceId = readNonEmptyString(obj, 'device_id');
  const roleTier = readFiniteInt(obj, 'role_tier');
  const issuedAtMs = readFiniteInt(obj, 'issued_at_ms');
  const expiresAtMsRaw = readFiniteInt(obj, 'expires_at_ms');
  const spkiFingerprint = readNonEmptyString(obj, 'spki_fingerprint');
  const pubkeyB64 = readNonEmptyString(obj, 'pubkey_b64');
  const signatureB64 = readNonEmptyString(obj, 'signature_b64');

  if (!host || port === null || port <= 0 || port > 65535 || !token || !deviceId) {
    return { ok: false, reason: 'missing_required_field', detail: 'Missing host/port/token/device_id' };
  }
  if (roleTier !== PAIR_QR_REQUIRED_ROLE_TIER) {
    return {
      ok: false,
      reason: 'invalid_role_tier',
      detail: `Expected role_tier=${PAIR_QR_REQUIRED_ROLE_TIER}, got ${String(obj.role_tier)}`,
    };
  }
  if (issuedAtMs === null || issuedAtMs <= 0) {
    return { ok: false, reason: 'missing_required_field', detail: 'Missing issued_at_ms' };
  }
  if (!pubkeyB64 || !signatureB64) {
    return { ok: false, reason: 'missing_signature', detail: 'Ed25519 pubkey_b64 and signature_b64 required' };
  }

  const expiresAtMs =
    expiresAtMsRaw !== null && expiresAtMsRaw > issuedAtMs
      ? Math.min(expiresAtMsRaw, issuedAtMs + PAIR_QR_MAX_AGE_MS)
      : issuedAtMs + PAIR_QR_MAX_AGE_MS;

  const canonicalMessage = buildPairQrCanonicalMessage({
    host,
    port,
    deviceId,
    roleTier,
    issuedAtMs,
    expiresAtMs,
    spkiFingerprint,
  });

  return {
    ok: true,
    payload: {
      version: readFiniteInt(obj, 'version') ?? 1,
      host,
      port,
      token,
      deviceId,
      roleTier,
      issuedAtMs,
      expiresAtMs,
      spkiFingerprint,
      pubkeyB64,
      signatureB64,
      canonicalMessage,
    },
  };
}

export async function verifyPairQrPayload(
  rawInput: string | Record<string, unknown>,
  nowMs: number,
  verifySignature?: PairQrSignatureVerifier,
): Promise<PairQrVerifyResult> {
  const parsed = parsePairQrPayload(rawInput);
  if (!parsed.ok) {
    return parsed;
  }
  const { payload } = parsed;
  const maxSkewMs = 30_000;
  if (payload.issuedAtMs > nowMs + maxSkewMs) {
    return { ok: false, reason: 'future_timestamp', detail: 'QR issued_at_ms exceeds clock skew bound' };
  }
  if (nowMs > payload.expiresAtMs || nowMs - payload.issuedAtMs > PAIR_QR_MAX_AGE_MS) {
    return { ok: false, reason: 'expired', detail: 'QR pairing token exceeded 300s TTL' };
  }
  if (typeof verifySignature !== 'function') {
    return { ok: false, reason: 'verifier_error', detail: 'Fail-closed: verifySignature callback required' };
  }
  try {
    const valid = await verifySignature(
      payload.canonicalMessage,
      payload.signatureB64,
      payload.pubkeyB64,
    );
    if (valid !== true) {
      return { ok: false, reason: 'signature_invalid', detail: 'Ed25519 signature verification failed' };
    }
    return { ok: true, payload };
  } catch (err) {
    return {
      ok: false,
      reason: 'verifier_error',
      detail: err instanceof Error ? err.message : String(err),
    };
  }
}

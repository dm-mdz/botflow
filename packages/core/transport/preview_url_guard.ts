import type {
  HostOpResult,
  NativePreviewWebViewHandle,
  NativePreviewWebViewRequest,
  PreviewIsolationReport,
} from './host_bridge_types';

export const PREVIEW_SCHEME_DENIED = 'PREVIEW_SCHEME_DENIED' as const;

export interface PreviewUrlValidationResult {
  readonly ok: boolean;
  readonly normalizedUrl?: string;
  readonly rejectedScheme?: string;
  readonly error?: typeof PREVIEW_SCHEME_DENIED;
}

const ALLOWED_PREVIEW_PROTOCOLS = new Set(['http:', 'https:']);
const EXPLICIT_SCHEME_RE = /^([a-zA-Z][a-zA-Z0-9+.-]*):/;

/**
 * BF-666 Z2 Track A URL guard:
 * Strictly allows http:// and https:// URLs with a non-empty host.
 * Rejects javascript:, file:, data:, blob:, content:, about:, control chars, and empty hosts.
 */
export function validatePreviewUrl(rawUrl: string): PreviewUrlValidationResult {
  const trimmed = rawUrl.trim();
  if (!trimmed || /[\0\r\n\t]/.test(trimmed)) {
    return { ok: false, error: PREVIEW_SCHEME_DENIED };
  }
  const schemeMatch = EXPLICIT_SCHEME_RE.exec(trimmed);
  const rawScheme = schemeMatch ? `${schemeMatch[1].toLowerCase()}:` : undefined;
  if (!rawScheme || !ALLOWED_PREVIEW_PROTOCOLS.has(rawScheme)) {
    return {
      ok: false,
      ...(rawScheme ? { rejectedScheme: rawScheme } : {}),
      error: PREVIEW_SCHEME_DENIED,
    };
  }
  try {
    const parsed = new URL(trimmed);
    const proto = parsed.protocol.toLowerCase();
    if (!ALLOWED_PREVIEW_PROTOCOLS.has(proto)) {
      return { ok: false, rejectedScheme: proto, error: PREVIEW_SCHEME_DENIED };
    }
    if (!parsed.hostname || parsed.hostname.trim().length === 0) {
      return { ok: false, rejectedScheme: proto, error: PREVIEW_SCHEME_DENIED };
    }
    return { ok: true, normalizedUrl: parsed.toString() };
  } catch {
    return {
      ok: false,
      ...(rawScheme ? { rejectedScheme: rawScheme } : {}),
      error: PREVIEW_SCHEME_DENIED,
    };
  }
}

export async function openIsolatedPreviewUrl(
  handle: NativePreviewWebViewHandle | undefined,
  req: NativePreviewWebViewRequest,
): Promise<HostOpResult & { isolation?: PreviewIsolationReport }> {
  const check = validatePreviewUrl(req.url);
  if (!check.ok || !check.normalizedUrl) {
    return {
      ok: false,
      error: PREVIEW_SCHEME_DENIED,
      isolation: {
        ok: false,
        bfHostUndefined: true,
        nonPersistentStore: true,
        bridgeAbsent: true,
        ...(check.rejectedScheme ? { rejectedScheme: check.rejectedScheme } : {}),
      },
    };
  }
  if (!handle) {
    return { ok: false, error: 'PREVIEW_BRIDGE_UNAVAILABLE' };
  }
  const res = await handle.open({
    ...req,
    url: check.normalizedUrl,
  });
  if (!res.ok) return res;
  if (typeof handle.verifyIsolation === 'function') {
    const isolation = await handle.verifyIsolation();
    if (!isolation.ok || !isolation.bfHostUndefined || !isolation.nonPersistentStore || !isolation.bridgeAbsent) {
      await handle.close().catch(() => undefined);
      return { ok: false, error: 'PREVIEW_ISOLATION_VIOLATION', isolation };
    }
    return { ok: true, isolation };
  }
  return res;
}

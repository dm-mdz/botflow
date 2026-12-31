/**
 * Pure L0 transport host target validation, clipboard path normalization,
 * zoom clamping, and app-update payload validation (0 DOM/window globals).
 */
import type { HostOpResult } from './host_bridge_types';

const SCHEME_PREFIX_RE = /^([a-zA-Z][a-zA-Z0-9+.-]*):/;
const DRIVE_PATH_RE = /^[a-zA-Z]:[\\/]/;
const TRAVERSAL_SEG_RE = /(^|[\\/])\.\.([\\/]|$)/;

export interface BrowserUrlValidationOk {
  ok: true;
  url: string;
}

export interface BrowserUrlValidationErr {
  ok: false;
  code: string;
  error: string;
}

export type BrowserUrlValidationResult = BrowserUrlValidationOk | BrowserUrlValidationErr;

/**
 * Strict protocol & path whitelist aligned with Electron P5-Shell:
 * Only http:/https: URLs or non-UNC, non-traversal local paths are allowed.
 */
export function validateSafeOpenTarget(targetPath: string): HostOpResult {
  const trimmed = targetPath.trim();
  if (!trimmed) {
    return { ok: false, error: 'empty target path' };
  }
  if (/[\0\r\n]/.test(trimmed)) {
    return { ok: false, error: 'control characters forbidden' };
  }
  if (trimmed.startsWith('\\\\') || trimmed.startsWith('//')) {
    return { ok: false, error: 'UNC network path forbidden' };
  }
  if (!DRIVE_PATH_RE.test(trimmed)) {
    const schemeMatch = SCHEME_PREFIX_RE.exec(trimmed);
    if (schemeMatch) {
      const scheme = schemeMatch[1].toLowerCase();
      if (scheme !== 'http' && scheme !== 'https') {
        return { ok: false, error: `scheme "${scheme}:" is not allowed` };
      }
      return { ok: true };
    }
  }
  if (TRAVERSAL_SEG_RE.test(trimmed)) {
    return { ok: false, error: 'path traversal ".." forbidden' };
  }
  return { ok: true };
}

export function validateBrowserNavUrl(url?: string): BrowserUrlValidationResult {
  const trimmed = (url ?? '').trim();
  if (!trimmed) {
    return { ok: false, code: 'EMPTY_URL', error: '请输入有效网址' };
  }
  if (trimmed.toLowerCase() !== 'about:blank') {
    const check = validateSafeOpenTarget(trimmed);
    if (!check.ok || !/^https?:/i.test(trimmed)) {
      return {
        ok: false,
        code: 'BLOCKED_SCHEME',
        error: check.error ?? 'only http/https URLs are allowed',
      };
    }
  }
  return { ok: true, url: trimmed };
}

export function normalizeClipboardPaths(raw: unknown): string[] {
  if (!Array.isArray(raw)) {
    return [];
  }
  const out: string[] = [];
  for (const entry of raw) {
    if (typeof entry === 'string') {
      const trimmed = entry.trim();
      if (trimmed) {
        out.push(trimmed);
      }
    }
  }
  return out;
}

export function clampZoomFactor(factor: number): number {
  return Math.min(1.5, Math.max(0.7, Math.round(factor * 100) / 100));
}

export function isValidAppUpdatePayload(res: unknown): boolean {
  if (!res || typeof res !== 'object' || Array.isArray(res)) {
    return false;
  }
  const rec = res as Record<string, unknown>;
  if (typeof rec.ok !== 'boolean') {
    return false;
  }
  const validProvider = rec.provider === 'gitea' || rec.provider === 'github';
  const unconfiguredError =
    rec.ok === false && rec.errorCode === 'config' && rec.provider === undefined;
  return validProvider || unconfiguredError;
}

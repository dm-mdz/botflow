import {
  hostBridge,
  type AppUpdateCheckResponse,
  type AppUpdateErrorCode,
  type AppUpdateProvider,
} from '../rpc/host_bridge';

const RAW_ENV_REPO = (
  import.meta.env as Record<string, string | undefined> | undefined
)?.VITE_BOTFLOW_GITHUB_REPO;

export const DEFAULT_GITHUB_REPO = (RAW_ENV_REPO || 'botflow-ai/botflow').trim() || 'botflow-ai/botflow';
export type { AppUpdateErrorCode, AppUpdateProvider };

export interface ParsedSemver {
  readonly major: number;
  readonly minor: number;
  readonly patch: number;
  readonly prerelease: string | null;
}

export interface UpdateCheckResult {
  readonly status: 'up-to-date' | 'update-available' | 'error';
  readonly provider?: AppUpdateProvider;
  readonly currentVersion: string;
  readonly latestVersion?: string;
  readonly releaseUrl?: string;
  readonly notes?: string;
  readonly error?: string;
  readonly errorCode?: AppUpdateErrorCode;
}

export interface CheckLatestReleaseOptions {
  repo?: string;
  fetchFn?: typeof fetch;
  hostCheckFn?: (repo?: string) => Promise<AppUpdateCheckResponse | null>;
  timeoutMs?: number;
}

const SEMVER_RE =
  /^v?(\d+)\.(\d+)\.(\d+)(?:-([0-9A-Za-z-]+(?:\.[0-9A-Za-z-]+)*))?(?:\+[0-9A-Za-z-]+(?:\.[0-9A-Za-z-]+)*)?$/;
const CTRL_CHAR_RE = /[\u0000-\u001f\u007f]/;
const VALID_ERROR_CODES: ReadonlySet<string> = new Set<AppUpdateErrorCode>([
  'not-found',
  'rate-limited',
  'login-required',
  'invalid-version',
  'redirect-blocked',
  'config',
  'ipc-unavailable',
  'network',
]);

function sanitizeHttpUrl(raw: unknown): string | undefined {
  if (typeof raw !== 'string') return undefined;
  const trimmed = raw.trim();
  if (!trimmed || CTRL_CHAR_RE.test(trimmed)) return undefined;
  try {
    const parsed = new URL(trimmed);
    if ((parsed.protocol !== 'http:' && parsed.protocol !== 'https:') || parsed.origin === 'null') {
      return undefined;
    }
    if (parsed.username || parsed.password) return undefined;
    return trimmed;
  } catch {
    return undefined;
  }
}

function sanitizeGithubReleaseUrl(raw: unknown, repo: string): string | undefined {
  const safe = sanitizeHttpUrl(raw);
  if (!safe || /%2e%2e/i.test(safe)) return undefined;
  try {
    const u = new URL(safe);
    if (u.origin !== 'https://github.com') return undefined;
    if (!u.pathname.startsWith(`/${repo}/`) || u.pathname.split('/').includes('..')) return undefined;
    return safe;
  } catch {
    return undefined;
  }
}

const MAX_SEMVER_SEGMENT = 2147483647;

export function parseSemver(raw: string): ParsedSemver | null {
  const match = SEMVER_RE.exec(raw.trim());
  if (!match) return null;
  const major = Number(match[1]);
  const minor = Number(match[2]);
  const patch = Number(match[3]);
  if (
    !Number.isSafeInteger(major) ||
    !Number.isSafeInteger(minor) ||
    !Number.isSafeInteger(patch) ||
    major > MAX_SEMVER_SEGMENT ||
    minor > MAX_SEMVER_SEGMENT ||
    patch > MAX_SEMVER_SEGMENT
  ) {
    return null;
  }
  return {
    major,
    minor,
    patch,
    prerelease: match[4] ? match[4].trim() : null,
  };
}

function comparePrerelease(a: string | null, b: string | null): number {
  if (a === b) return 0;
  if (a === null) return 1;
  if (b === null) return -1;
  const aParts = a.split('.');
  const bParts = b.split('.');
  const len = Math.max(aParts.length, bParts.length);
  for (let i = 0; i < len; i += 1) {
    const ap = aParts[i];
    const bp = bParts[i];
    if (ap === undefined) return -1;
    if (bp === undefined) return 1;
    const aNum = /^\d+$/.test(ap) ? Number.parseInt(ap, 10) : null;
    const bNum = /^\d+$/.test(bp) ? Number.parseInt(bp, 10) : null;
    if (aNum !== null && bNum !== null) {
      if (aNum !== bNum) return aNum > bNum ? 1 : -1;
    } else if (aNum !== null) {
      return -1;
    } else if (bNum !== null) {
      return 1;
    } else if (ap !== bp) {
      return ap > bp ? 1 : -1;
    }
  }
  return 0;
}

/**
 * Compares two SemVer strings (`a` vs `b`).
 * Returns `1` if `a > b`, `-1` if `a < b`, or `0` if equal/unparseable.
 */
export function compareSemver(a: string, b: string): number {
  const pa = parseSemver(a);
  const pb = parseSemver(b);
  if (!pa || !pb) return 0;
  if (pa.major !== pb.major) return pa.major > pb.major ? 1 : -1;
  if (pa.minor !== pb.minor) return pa.minor > pb.minor ? 1 : -1;
  if (pa.patch !== pb.patch) return pa.patch > pb.patch ? 1 : -1;
  return comparePrerelease(pa.prerelease, pb.prerelease);
}

export function normalizeVersionString(raw: string): string {
  return raw.trim().replace(/^v/, '');
}

export function buildReleasesUrl(repo = DEFAULT_GITHUB_REPO): string {
  const cleanRepo = repo.trim().replace(/^\/+|\/+$/g, '') || DEFAULT_GITHUB_REPO;
  return `https://github.com/${cleanRepo}/releases`;
}

export function summarizeReleaseNotes(raw?: string | null, maxChars = 110): string {
  if (!raw || typeof raw !== 'string') return '';
  const cleaned = raw
    .replace(/```[\s\S]*?```/g, ' ')
    .replace(/\[([^\]]+)\]\([^)]+\)/g, '$1')
    .replace(/^[#>*\-\s]+/gm, '')
    .replace(/[`*_~]/g, '')
    .replace(/\s+/g, ' ')
    .trim();
  if (!cleaned) return '';
  if (cleaned.length <= maxChars) return cleaned;
  return `${cleaned.slice(0, Math.max(1, maxChars - 1)).trimEnd()}…`;
}

const DEFAULT_ERROR_MESSAGES: Record<AppUpdateErrorCode, string> = {
  'not-found': '暂未找到已发布的版本信息，请稍后重试',
  'rate-limited': '请求过于频繁，请稍后重试',
  'login-required': '需要登录本地版本源',
  'invalid-version': '无法解析远端版本号，请稍后重试',
  'redirect-blocked': '更新源跳转已拦截',
  config: '更新源配置无效',
  'ipc-unavailable': '桌面更新通道不可用，请重启应用后重试',
  network: '网络不可达，请稍后重试',
};

function resolveErrorCode(
  explicit?: string,
  status?: number,
  rateLimitRemaining?: string | null,
): AppUpdateErrorCode {
  if (explicit && VALID_ERROR_CODES.has(explicit)) return explicit as AppUpdateErrorCode;
  if (status === 404) return 'not-found';
  if (status === 429 || (status === 403 && rateLimitRemaining?.trim() === '0')) {
    return 'rate-limited';
  }
  if (status === 401 || status === 403) return 'login-required';
  if (status !== undefined && status >= 300 && status < 400) return 'redirect-blocked';
  return 'network';
}

function buildErrorResult(
  currentVersion: string,
  errorCode: AppUpdateErrorCode,
  provider?: AppUpdateProvider,
  releaseUrl?: string,
  rawError?: string,
): UpdateCheckResult {
  const allowUrl =
    Boolean(provider) &&
    errorCode !== 'config' &&
    errorCode !== 'ipc-unavailable' &&
    errorCode !== 'redirect-blocked';
  const safeUrl = allowUrl ? sanitizeHttpUrl(releaseUrl) : undefined;
  const error =
    typeof rawError === 'string' && rawError.trim() && errorCode === 'config'
      ? rawError.trim()
      : DEFAULT_ERROR_MESSAGES[errorCode];
  return {
    status: 'error',
    ...(provider ? { provider } : {}),
    currentVersion,
    ...(safeUrl ? { releaseUrl: safeUrl } : {}),
    errorCode,
    error,
  };
}

function evaluateReleasePayload(
  normalizedCurrent: string,
  rawTag: string,
  releaseUrl: string | undefined,
  rawBody: string,
  provider?: AppUpdateProvider,
  fallbackUrl?: string,
): UpdateCheckResult {
  const trimmedTag = rawTag.trim();
  const parsed = parseSemver(trimmedTag);
  const latestVersion = normalizeVersionString(trimmedTag);
  if (!latestVersion || !parsed) {
    return buildErrorResult(normalizedCurrent, 'invalid-version', provider, fallbackUrl);
  }
  const safeUrl = sanitizeHttpUrl(releaseUrl) ?? sanitizeHttpUrl(fallbackUrl);
  const notes = summarizeReleaseNotes(rawBody);
  if (compareSemver(latestVersion, normalizedCurrent) > 0) {
    return {
      status: 'update-available',
      ...(provider ? { provider } : {}),
      currentVersion: normalizedCurrent,
      latestVersion,
      ...(safeUrl ? { releaseUrl: safeUrl } : {}),
      ...(notes ? { notes } : {}),
    };
  }
  return {
    status: 'up-to-date',
    ...(provider ? { provider } : {}),
    currentVersion: normalizedCurrent,
    latestVersion,
    ...(safeUrl ? { releaseUrl: safeUrl } : {}),
  };
}

export async function checkLatestRelease(
  currentVersion: string,
  opts: CheckLatestReleaseOptions = {},
): Promise<UpdateCheckResult> {
  const normalizedCurrent = normalizeVersionString(currentVersion) || '0.0.0';
  const repo = (opts.repo || DEFAULT_GITHUB_REPO).trim().replace(/^\/+|\/+$/g, '') || DEFAULT_GITHUB_REPO;

  // Desktop Electron shell: strictly IPC-only fail-closed (0 renderer network fetch, 0 synthesized GitHub links).
  if (!opts.fetchFn) {
    const hostChecker = opts.hostCheckFn ?? ((r?: string) => hostBridge.checkAppUpdate(r));
    try {
      const hostRes = await hostChecker(repo);
      if (
        !hostRes ||
        typeof hostRes !== 'object' ||
        Array.isArray(hostRes) ||
        typeof hostRes.ok !== 'boolean'
      ) {
        return buildErrorResult(normalizedCurrent, 'ipc-unavailable');
      }
      const provider: AppUpdateProvider | undefined =
        hostRes.provider === 'gitea' || hostRes.provider === 'github'
          ? hostRes.provider
          : undefined;
      if (!provider) {
        if (hostRes.ok === false && hostRes.errorCode === 'config' && hostRes.provider === undefined) {
          return buildErrorResult(normalizedCurrent, 'config', undefined, undefined, hostRes.error);
        }
        return buildErrorResult(normalizedCurrent, 'ipc-unavailable');
      }
      const safeFallback = sanitizeHttpUrl(hostRes.fallbackUrl);
      const safeHtml = sanitizeHttpUrl(hostRes.htmlUrl);
      if (!hostRes.ok) {
        const code = resolveErrorCode(hostRes.errorCode, hostRes.status);
        return buildErrorResult(
          normalizedCurrent,
          code,
          provider,
          safeHtml ?? safeFallback,
          hostRes.error,
        );
      }
      return evaluateReleasePayload(
        normalizedCurrent,
        typeof hostRes.tagName === 'string' ? hostRes.tagName : '',
        safeHtml ?? safeFallback,
        typeof hostRes.notes === 'string' ? hostRes.notes : '',
        provider,
        safeFallback,
      );
    } catch {
      return buildErrorResult(normalizedCurrent, 'ipc-unavailable');
    }
  }

  // Explicit offline unit-test fetchFn path only.
  const fallbackReleaseUrl = buildReleasesUrl(repo);
  const timeoutMs = opts.timeoutMs ?? 8000;
  const controller = typeof AbortController !== 'undefined' ? new AbortController() : null;
  const timer =
    controller && timeoutMs > 0 ? setTimeout(() => controller.abort(), timeoutMs) : null;

  try {
    const apiUrl = `https://api.github.com/repos/${repo}/releases/latest`;
    const resp = await opts.fetchFn(apiUrl, {
      method: 'GET',
      redirect: 'manual',
      credentials: 'omit',
      headers: { Accept: 'application/vnd.github+json' },
      ...(controller ? { signal: controller.signal } : {}),
    });
    if (resp.type === 'opaqueredirect' || (resp.status >= 300 && resp.status < 400)) {
      return buildErrorResult(normalizedCurrent, 'redirect-blocked', 'github');
    }
    if (!resp.ok) {
      const code = resolveErrorCode(undefined, resp.status, resp.headers?.get?.('x-ratelimit-remaining'));
      return buildErrorResult(normalizedCurrent, code, 'github', fallbackReleaseUrl);
    }

    const data = (await resp.json()) as {
      tag_name?: unknown;
      html_url?: unknown;
      body?: unknown;
    } | null;
    const rawTag = typeof data?.tag_name === 'string' ? data.tag_name.trim() : '';
    const rawUrl = sanitizeGithubReleaseUrl(data?.html_url, repo);
    const rawBody = typeof data?.body === 'string' ? data.body : '';
    return evaluateReleasePayload(
      normalizedCurrent,
      rawTag,
      rawUrl,
      rawBody,
      'github',
      fallbackReleaseUrl,
    );
  } catch {
    return buildErrorResult(normalizedCurrent, 'network', 'github', fallbackReleaseUrl);
  } finally {
    if (timer) clearTimeout(timer);
  }
}

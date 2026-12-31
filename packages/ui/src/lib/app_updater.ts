import { checkAppUpdateRpc } from '../bindings/actions/settings_rpc_actions';
import { hostBridge, type AppUpdateCheckResponse, type AppUpdateErrorCode, type AppUpdateProvider } from '../rpc/host_bridge';

const RAW_ENV_REPO = (import.meta.env as Record<string, string | undefined> | undefined)?.VITE_BOTFLOW_GITHUB_REPO;
export const DEFAULT_GITHUB_REPO = (RAW_ENV_REPO || 'dm-mdz/botflow').trim() || 'dm-mdz/botflow';
export type { AppUpdateErrorCode, AppUpdateProvider };
export interface ParsedSemver { readonly major: number; readonly minor: number; readonly patch: number; readonly prerelease: string | null }
export interface UpdateCheckResult {
  readonly status: 'up-to-date' | 'update-available' | 'error';
  readonly provider?: AppUpdateProvider; readonly currentVersion: string; readonly latestVersion?: string;
  readonly releaseUrl?: string; readonly notes?: string; readonly error?: string; readonly errorCode?: AppUpdateErrorCode;
  readonly checkedAtMs?: number; readonly cooldownRemainingMs?: number; readonly offlineSkipped?: boolean;
}
export interface CheckLatestReleaseOptions {
  repo?: string; force?: boolean; fetchFn?: typeof fetch;
  hostCheckFn?: (repo?: string) => Promise<AppUpdateCheckResponse | null>; timeoutMs?: number;
}

const SEMVER_RE = /^v?(\d+)\.(\d+)\.(\d+)(?:-([0-9A-Za-z-]+(?:\.[0-9A-Za-z-]+)*))?(?:\+[0-9A-Za-z-]+(?:\.[0-9A-Za-z-]+)*)?$/;
const ERR_TABLE: Readonly<Record<AppUpdateErrorCode, readonly [string, string, string]>> = {
  'not-found': ['暂无已发布版本', 'No release published yet', '暂未找到已发布的版本信息，请稍后重试'],
  'rate-limited': ['请求过于频繁', 'Rate limited', '请求过于频繁，请稍后重试'],
  'login-required': ['需要登录版本源', 'Login required for release feed', '需要登录本地版本源'],
  'invalid-version': ['版本号格式无效', 'Invalid release version', '无法解析远端版本号，请稍后重试'],
  'redirect-blocked': ['更新源跳转已拦截', 'Release redirect blocked', '更新源跳转已拦截'],
  config: ['更新源配置无效', 'Invalid update source config', '更新源配置无效'],
  'ipc-unavailable': ['更新通道不可用', 'Update channel unavailable', '桌面更新通道不可用，请重启应用后重试'],
  network: ['网络不可达', 'Network unreachable', '网络不可达，请稍后重试'],
};
const VALID_ERR = new Set<string>(Object.keys(ERR_TABLE));

export function formatAppUpdateErrorLabel(
  code: AppUpdateErrorCode | undefined,
  en: boolean,
  opts?: { localFeed?: boolean; unsupportedHost?: boolean; networkFallback?: string },
): string {
  if (code === 'login-required' && opts?.localFeed) return en ? 'Login required for local release feed' : '需要登录本地版本源';
  if (code === 'ipc-unavailable' && opts?.unsupportedHost) return en ? 'Update check unsupported on this host' : '当前宿主不支持在线检查更新';
  if (!code || code === 'network' || !(code in ERR_TABLE)) return opts?.networkFallback ?? ERR_TABLE.network[en ? 1 : 0];
  return ERR_TABLE[code][en ? 1 : 0];
}

function sanitizeHttpUrl(raw: unknown, githubRepo?: string): string | undefined {
  const s = typeof raw === 'string' ? raw.trim() : '';
  if (!s || /[\u0000-\u001f\u007f]/.test(s) || (githubRepo && /%2e%2e/i.test(s))) return undefined;
  try {
    const u = new URL(s);
    if ((u.protocol !== 'http:' && u.protocol !== 'https:') || u.origin === 'null' || u.username || u.password) return undefined;
    return githubRepo && (u.origin !== 'https://github.com' || !u.pathname.startsWith(`/${githubRepo}/`) || u.pathname.split('/').includes('..')) ? undefined : s;
  } catch { return undefined; }
}
export function parseSemver(raw: string): ParsedSemver | null {
  const m = SEMVER_RE.exec(raw.trim());
  if (!m) return null;
  const [major, minor, patch] = [Number(m[1]), Number(m[2]), Number(m[3])];
  return [major, minor, patch].every((n) => Number.isSafeInteger(n) && n <= 2147483647) ? { major, minor, patch, prerelease: m[4] ? m[4].trim() : null } : null;
}
export function compareSemver(a: string, b: string): number {
  const [pa, pb] = [parseSemver(a), parseSemver(b)];
  if (!pa || !pb) return 0;
  for (const [x, y] of [[pa.major, pb.major], [pa.minor, pb.minor], [pa.patch, pb.patch]] as const) if (x !== y) return x > y ? 1 : -1;
  if (pa.prerelease === pb.prerelease) return 0;
  if (pa.prerelease === null || pb.prerelease === null) return pa.prerelease === null ? 1 : -1;
  const [ap, bp] = [pa.prerelease.split('.'), pb.prerelease.split('.')];
  for (let i = 0; i < Math.max(ap.length, bp.length); i += 1) {
    if (ap[i] === undefined || bp[i] === undefined) return ap[i] === undefined ? -1 : 1;
    const [an, bn] = [/^\d+$/.test(ap[i]!) ? Number.parseInt(ap[i]!, 10) : null, /^\d+$/.test(bp[i]!) ? Number.parseInt(bp[i]!, 10) : null];
    if (an !== null && bn !== null && an !== bn) return an > bn ? 1 : -1;
    if ((an !== null) !== (bn !== null)) return an !== null ? -1 : 1;
    if (ap[i] !== bp[i]) return ap[i]! > bp[i]! ? 1 : -1;
  }
  return 0;
}
export const normalizeVersionString = (raw: string): string => raw.trim().replace(/^v/, '');
export const buildReleasesUrl = (repo = DEFAULT_GITHUB_REPO): string => `https://github.com/${repo.trim().replace(/^\/+|\/+$/g, '') || DEFAULT_GITHUB_REPO}/releases`;
export function summarizeReleaseNotes(raw?: string | null, maxChars = 110): string {
  const c = typeof raw === 'string' ? raw.replace(/```[\s\S]*?```/g, ' ').replace(/\[([^\]]+)\]\([^)]+\)/g, '$1').replace(/^[#>*\-\s]+/gm, '').replace(/[`*_~]/g, '').replace(/\s+/g, ' ').trim() : '';
  return !c ? '' : c.length <= maxChars ? c : `${c.slice(0, Math.max(1, maxChars - 1)).trimEnd()}…`;
}
const resolveErr = (explicit?: string, st?: number, rl?: string | null): AppUpdateErrorCode =>
  explicit && VALID_ERR.has(explicit) ? (explicit as AppUpdateErrorCode)
    : st === 404 ? 'not-found' : st === 429 || (st === 403 && rl?.trim() === '0') ? 'rate-limited'
      : st === 401 || st === 403 ? 'login-required' : st !== undefined && st >= 300 && st < 400 ? 'redirect-blocked' : 'network';
const buildErr = (cur: string, code: AppUpdateErrorCode, provider?: AppUpdateProvider, url?: string, rawErr?: string): UpdateCheckResult => ({
  status: 'error', ...(provider ? { provider } : {}), currentVersion: cur,
  ...(provider && code !== 'config' && code !== 'ipc-unavailable' && code !== 'redirect-blocked' && sanitizeHttpUrl(url) ? { releaseUrl: sanitizeHttpUrl(url) } : {}),
  errorCode: code, error: typeof rawErr === 'string' && rawErr.trim() && code === 'config' ? rawErr.trim() : ERR_TABLE[code][2],
});
function evalTag(cur: string, rawTag: string, url: string | undefined, body: string, provider?: AppUpdateProvider, fb?: string): UpdateCheckResult {
  const latest = normalizeVersionString(rawTag);
  if (!latest || !parseSemver(rawTag)) return buildErr(cur, 'invalid-version', provider, fb);
  const safeUrl = sanitizeHttpUrl(url) ?? sanitizeHttpUrl(fb);
  const avail = compareSemver(latest, cur) > 0;
  const notes = avail ? summarizeReleaseNotes(body) : '';
  return { status: avail ? 'update-available' : 'up-to-date', ...(provider ? { provider } : {}), currentVersion: cur, latestVersion: latest, ...(safeUrl ? { releaseUrl: safeUrl } : {}), ...(notes ? { notes } : {}) };
}
export async function checkLatestRelease(currentVersion: string, opts: CheckLatestReleaseOptions = {}): Promise<UpdateCheckResult> {
  const cur = normalizeVersionString(currentVersion) || '0.0.0';
  const repo = (opts.repo || DEFAULT_GITHUB_REPO).trim().replace(/^\/+|\/+$/g, '') || DEFAULT_GITHUB_REPO;
  if (opts.fetchFn) {
    const fb = buildReleasesUrl(repo);
    const ctrl = typeof AbortController !== 'undefined' ? new AbortController() : null;
    const timer = ctrl && (opts.timeoutMs ?? 8000) > 0 ? setTimeout(() => ctrl.abort(), opts.timeoutMs ?? 8000) : null;
    try {
      const resp = await opts.fetchFn(`https://api.github.com/repos/${repo}/releases/latest`, { method: 'GET', redirect: 'manual', credentials: 'omit', headers: { Accept: 'application/vnd.github+json' }, ...(ctrl ? { signal: ctrl.signal } : {}) });
      if (resp.type === 'opaqueredirect' || (resp.status >= 300 && resp.status < 400)) return buildErr(cur, 'redirect-blocked', 'github');
      if (!resp.ok) return buildErr(cur, resolveErr(undefined, resp.status, resp.headers?.get?.('x-ratelimit-remaining')), 'github', fb);
      const data = (await resp.json()) as { tag_name?: unknown; html_url?: unknown; body?: unknown } | null;
      return evalTag(cur, typeof data?.tag_name === 'string' ? data.tag_name : '', sanitizeHttpUrl(data?.html_url, repo), typeof data?.body === 'string' ? data.body : '', 'github', fb);
    } catch { return buildErr(cur, 'network', 'github', fb); } finally { if (timer) clearTimeout(timer); }
  }
  if (opts.hostCheckFn || (typeof window !== 'undefined' && typeof (window as { bfHost?: { checkAppUpdate?: unknown } }).bfHost?.checkAppUpdate === 'function')) {
    try {
      const h = await (opts.hostCheckFn ? opts.hostCheckFn(repo) : hostBridge.checkAppUpdate(repo));
      if (!h || typeof h !== 'object' || Array.isArray(h) || typeof h.ok !== 'boolean') return buildErr(cur, 'ipc-unavailable');
      const prov: AppUpdateProvider | undefined = h.provider === 'gitea' || h.provider === 'github' ? h.provider : undefined;
      if (!prov) return h.ok === false && h.errorCode === 'config' && h.provider === undefined ? buildErr(cur, 'config', undefined, undefined, h.error) : buildErr(cur, 'ipc-unavailable');
      const [safeFb, safeHtml] = [sanitizeHttpUrl(h.fallbackUrl), sanitizeHttpUrl(h.htmlUrl)];
      return !h.ok ? buildErr(cur, resolveErr(h.errorCode, h.status), prov, safeHtml ?? safeFb, h.error)
        : evalTag(cur, typeof h.tagName === 'string' ? h.tagName : '', safeHtml ?? safeFb, typeof h.notes === 'string' ? h.notes : '', prov, safeFb);
    } catch { return buildErr(cur, 'ipc-unavailable'); }
  }
  try {
    const r = await checkAppUpdateRpc(opts.force === true);
    if (!r || typeof r !== 'object' || (typeof r.update_available !== 'boolean' && typeof r.latest_version !== 'string' && r.offline_skipped !== true)) return buildErr(cur, 'ipc-unavailable');
    const avail = Boolean(r.update_available);
    const [safeUrl, notes] = [sanitizeHttpUrl(r.release_url), avail ? summarizeReleaseNotes(r.release_notes) : ''];
    return {
      status: avail ? 'update-available' : 'up-to-date', currentVersion: normalizeVersionString(r.current_version || cur) || cur,
      latestVersion: typeof r.latest_version === 'string' ? normalizeVersionString(r.latest_version) : cur,
      ...(safeUrl ? { releaseUrl: safeUrl } : {}), ...(notes ? { notes } : {}),
      ...(typeof r.checked_at_ms === 'number' ? { checkedAtMs: r.checked_at_ms } : {}),
      ...(typeof r.cooldown_remaining_ms === 'number' ? { cooldownRemainingMs: r.cooldown_remaining_ms } : {}),
      ...(typeof r.offline_skipped === 'boolean' ? { offlineSkipped: r.offline_skipped } : {}),
    };
  } catch { return buildErr(cur, 'ipc-unavailable'); }
}

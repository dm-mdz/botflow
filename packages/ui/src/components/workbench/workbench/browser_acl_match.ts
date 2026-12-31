import type { BrowserAclRule } from '../../settings';

export interface BrowserUrlAclVerdict {
  allowed: boolean; reason?: 'blacklist' | 'whitelist'; matchedPattern?: string;
}

/** Case-insensitive glob matcher supporting `*` and `?` without regex backtracking. */
function globMatchIgnoreCase(pattern: string, text: string): boolean {
  const p = pattern.toLowerCase();
  const s = text.toLowerCase();
  let pi = 0;
  let si = 0;
  let starIdx = -1;
  let matchIdx = 0;
  while (si < s.length) {
    if (pi < p.length && (p[pi] === '?' || p[pi] === s[si])) {
      pi += 1;
      si += 1;
    } else if (pi < p.length && p[pi] === '*') {
      starIdx = pi++;
      matchIdx = si;
    } else if (starIdx !== -1) {
      pi = starIdx + 1;
      si = ++matchIdx;
    } else {
      return false;
    }
  }
  while (pi < p.length && p[pi] === '*') pi += 1;
  return pi === p.length;
}

function parseCleanUrl(rawUrl: string): { host: string; cleanUrl: string } | null {
  const trimmed = rawUrl.trim();
  if (!trimmed || /[\x00-\x1f\x7f\\]/.test(trimmed)) return null;
  try {
    const u = new URL(trimmed);
    const host = u.hostname.toLowerCase();
    return host ? { host, cleanUrl: `${u.protocol}//${u.host.toLowerCase()}${u.pathname}${u.search}${u.hash}` } : null;
  } catch {
    return null;
  }
}

/** Evaluates a URL against enabled project browser ACL rules (mirrors backend `bf_biz_tool_browser_acl_check`). */
export function evaluateBrowserUrlAcl(rawUrl: string, rules: readonly BrowserAclRule[]): BrowserUrlAclVerdict {
  const enabled = rules.filter((r) => r.enabled === true && r.pattern.trim().length > 0);
  if (enabled.length === 0) return { allowed: true };
  const parsed = parseCleanUrl(rawUrl);
  if (!parsed) return { allowed: false, reason: 'blacklist', matchedPattern: 'invalid-url' };
  let hasWhitelist = false;
  let whitelistMatched = false;
  for (const rule of enabled) {
    const pat = rule.pattern.trim();
    const hit = globMatchIgnoreCase(pat, pat.includes('://') || pat.includes('/') ? parsed.cleanUrl : parsed.host);
    if (rule.mode === 'blacklist') {
      if (hit) return { allowed: false, reason: 'blacklist', matchedPattern: pat };
    } else {
      hasWhitelist = true;
      if (hit) whitelistMatched = true;
    }
  }
  return hasWhitelist && !whitelistMatched ? { allowed: false, reason: 'whitelist' } : { allowed: true };
}

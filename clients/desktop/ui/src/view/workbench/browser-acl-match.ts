import type { BrowserAclRule } from '../settings/bot-exec-helpers';

export interface BrowserUrlAclVerdict {
  allowed: boolean;
  reason?: 'blacklist' | 'whitelist';
  matchedPattern?: string;
}

/**
 * Case-insensitive glob matcher supporting `*` and `?` without regex backtracking.
 */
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
      starIdx = pi;
      matchIdx = si;
      pi += 1;
    } else if (starIdx !== -1) {
      pi = starIdx + 1;
      matchIdx += 1;
      si = matchIdx;
    } else {
      return false;
    }
  }
  while (pi < p.length && p[pi] === '*') {
    pi += 1;
  }
  return pi === p.length;
}

function parseCleanUrl(rawUrl: string): { host: string; cleanUrl: string } | null {
  const trimmed = rawUrl.trim();
  if (!trimmed) return null;
  for (let i = 0; i < trimmed.length; i++) {
    const code = trimmed.charCodeAt(i);
    if (code < 0x20 || code === 0x7f || trimmed[i] === '\\') {
      return null;
    }
  }
  try {
    const parsed = new URL(trimmed);
    const host = parsed.hostname.toLowerCase();
    if (!host) return null;
    const cleanUrl = `${parsed.protocol}//${parsed.host.toLowerCase()}${parsed.pathname}${parsed.search}${parsed.hash}`;
    return { host, cleanUrl };
  } catch {
    return null;
  }
}

/**
 * Evaluates a target URL against enabled project browser ACL rules.
 * Mirrors backend `bf_biz_tool_browser_acl_check` semantics:
 * - Strips userinfo@ before host & full-URL matching;
 * - Patterns containing `://` or `/` match `cleanUrl`, otherwise match `host`;
 * - Any matching enabled blacklist rule denies immediately;
 * - If any enabled whitelist rules exist, at least one must match.
 */
export function evaluateBrowserUrlAcl(
  rawUrl: string,
  rules: readonly BrowserAclRule[],
): BrowserUrlAclVerdict {
  const enabledRules = rules.filter((r) => r.enabled === true && r.pattern.trim().length > 0);
  if (enabledRules.length === 0) {
    return { allowed: true };
  }

  const parsed = parseCleanUrl(rawUrl);
  if (!parsed) {
    return { allowed: false, reason: 'blacklist', matchedPattern: 'invalid-url' };
  }

  let hasWhitelist = false;
  let whitelistMatched = false;

  for (const rule of enabledRules) {
    const pat = rule.pattern.trim();
    const isFullUrlPat = pat.includes('://') || pat.includes('/');
    const target = isFullUrlPat ? parsed.cleanUrl : parsed.host;
    const hit = globMatchIgnoreCase(pat, target);

    if (rule.mode === 'blacklist') {
      if (hit) {
        return { allowed: false, reason: 'blacklist', matchedPattern: pat };
      }
    } else {
      hasWhitelist = true;
      if (hit) {
        whitelistMatched = true;
      }
    }
  }

  if (hasWhitelist && !whitelistMatched) {
    return { allowed: false, reason: 'whitelist' };
  }
  return { allowed: true };
}

export interface BrowserLoadError {
  code?: number;
  description: string;
  url?: string;
}

export interface BrowserStageRect {
  x: number;
  y: number;
  width: number;
  height: number;
}

export function extractBrowserOrigin(rawUrl: string): string {
  try {
    return new URL(rawUrl).origin;
  } catch {
    return '';
  }
}

export function normalizeBrowserAddressInput(raw: string): string {
  if (/^https?:\/\//i.test(raw)) return raw;
  if (/^(localhost|127\.0\.0\.1)([:/]|$)/i.test(raw)) return `http://${raw}`;
  return `https://${raw}`;
}

export function readBrowserAnchorRect(el: HTMLElement | null): BrowserStageRect {
  const r = el?.getBoundingClientRect() ?? { x: 0, y: 0, width: 640, height: 480 };
  return {
    x: Math.max(0, Math.round(r.x)),
    y: Math.max(0, Math.round(r.y)),
    width: Math.max(0, Math.round(r.width)),
    height: Math.max(0, Math.round(r.height)),
  };
}

export function formatCdpPageInfo(
  res: Record<string, unknown>,
  fallbackUrl: string,
): string {
  const outerRes =
    res.result && typeof res.result === 'object'
      ? (res.result as Record<string, unknown>)
      : undefined;
  const innerRes =
    outerRes?.result && typeof outerRes.result === 'object'
      ? (outerRes.result as Record<string, unknown>)
      : undefined;
  const rawVal = innerRes?.value ?? outerRes?.value ?? res.value ?? res.title;
  if (typeof rawVal === 'string' && rawVal.trim()) {
    try {
      const parsed = JSON.parse(rawVal) as { title?: string; url?: string };
      const parts = [
        parsed.title ? `页面标题：${parsed.title}` : '',
        parsed.url ?? '',
      ].filter(Boolean);
      return parts.join(' · ') || `页面标题：${rawVal.trim()}`;
    } catch {
      return `页面标题：${rawVal.trim()}`;
    }
  }
  return `已连接页面 · ${fallbackUrl.trim() || '空白页'}`;
}

export function classifyCdpError(
  err: unknown,
  url?: string,
): { message: string; isAclDenied: boolean } {
  const msg = err instanceof Error ? err.message : '浏览器指令执行失败';
  const isAclDenied =
    /ACL|BF_TOOL_E_ACL_DENIED/i.test(msg) ||
    (typeof err === 'object' &&
      err !== null &&
      'errorName' in err &&
      (err as { errorName?: string }).errorName === 'BF_TOOL_E_ACL_DENIED');
  return {
    isAclDenied,
    message:
      isAclDenied && typeof url === 'string'
        ? `已拦截访问 ${url}（后端访问控制策略拒绝）`
        : msg,
  };
}

export function formatAclBlockedMessage(
  target: string,
  reason: string | undefined,
  matchedPattern?: string,
): string {
  return reason === 'blacklist' && matchedPattern
    ? `已拦截访问 ${target}（命中黑名单规则：${matchedPattern}）`
    : `已拦截访问 ${target}（未命中项目白名单规则）`;
}

export function isBrowserNavAclCancel(
  code: string | undefined,
  hasAclBlockedMsg: boolean,
): boolean {
  return (
    code === 'ACL_BLOCKED' ||
    (hasAclBlockedMsg &&
      (code === 'ERR_FAILED' ||
        code === 'ERR_ABORTED' ||
        code === 'ERR_BLOCKED_BY_CLIENT'))
  );
}

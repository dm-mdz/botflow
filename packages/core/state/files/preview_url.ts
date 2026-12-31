/**
 * Pure file preview URL helpers for L1 files state (0 DOM/UI imports).
 */

export function isCoreFilePreviewUrl(rawUrl: string): boolean {
  const trimmed = rawUrl.trim();
  if (!trimmed) {
    return false;
  }
  if (/^\/file\/[A-Za-z0-9._~%-]+(?:[?#].*)?$/.test(trimmed)) {
    return true;
  }
  try {
    const parsed = new URL(trimmed);
    return (
      (parsed.protocol === 'http:' || parsed.protocol === 'https:') &&
      /^\/file\/[A-Za-z0-9._~%-]+$/.test(parsed.pathname)
    );
  } catch {
    return false;
  }
}

export function toCoreImageThumbUrl(rawUrl: string, maxEdge = 640): string {
  const trimmed = rawUrl.trim();
  if (!trimmed || !isCoreFilePreviewUrl(trimmed)) {
    return trimmed;
  }
  try {
    const isRelative = trimmed.startsWith('/');
    const parsed = new URL(trimmed, 'http://127.0.0.1');
    parsed.searchParams.set('thumb', '1');
    parsed.searchParams.set('max', String(maxEdge));
    return isRelative ? `${parsed.pathname}${parsed.search}${parsed.hash}` : parsed.toString();
  } catch {
    const sep = trimmed.includes('?') ? '&' : '?';
    return `${trimmed}${sep}thumb=1&max=${maxEdge}`;
  }
}

export function toCoreImageOriginalUrl(rawUrl: string): string {
  const trimmed = rawUrl.trim();
  if (!trimmed || !isCoreFilePreviewUrl(trimmed)) {
    return trimmed;
  }
  try {
    const isRelative = trimmed.startsWith('/');
    const parsed = new URL(trimmed, 'http://127.0.0.1');
    parsed.searchParams.delete('thumb');
    parsed.searchParams.delete('max');
    return isRelative ? `${parsed.pathname}${parsed.search}${parsed.hash}` : parsed.toString();
  } catch {
    return trimmed.replace(/[?&](?:thumb|max)=[^&]*/g, '').replace(/\?$/, '');
  }
}

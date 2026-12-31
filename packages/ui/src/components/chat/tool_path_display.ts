/**
 * Compact display-title formatting for file-prefixed tool steps.
 * Split from tool_media_path.ts to keep files <= 500L and functions <= 100L (BF-ARCH-05).
 */
export interface FormattedToolStepTitle {
  label: string;
  tooltip: string;
}

const WIN_ABS_RE = /^[A-Za-z]:[\\/]/;
const UNIX_HOME_RE = /^\/(?:Users|home)\/[^/]+(?:\/(.*))?$/;
const WIN_HOME_RE = /^[A-Za-z]:\/Users\/[^/]+(?:\/(.*))?$/i;
const ADJACENT_CONTAINER_RE = /^(?:projects|repos|worktrees|workspace|workspaces)$/i;

export function formatHomeDisplayPath(homeRest: string, maxChars = 48): string {
  const segs = homeRest.split('/').filter(Boolean);
  if (segs.length === 0) return '~';
  const full = `~/${segs.join('/')}`;
  if (full.length <= maxChars && segs.length <= 3) return full;
  if (segs.length >= 3) return `~/${segs[0]}/.../${segs[segs.length - 1]}`;
  return full;
}

export function formatSegmentedDisplayPath(
  segs: readonly string[],
  maxChars = 48,
  maxFullSegs = 4,
): string {
  if (segs.length === 0) return '';
  const full = segs.join('/');
  if (full.length <= maxChars && segs.length <= maxFullSegs) return full;
  if (segs.length >= 5) {
    const withThreeTail = `${segs[0]}/.../${segs.slice(-3).join('/')}`;
    if (withThreeTail.length <= maxChars) return withThreeTail;
  }
  if (segs.length >= 4) {
    const withTwoTail = `${segs[0]}/.../${segs.slice(-2).join('/')}`;
    if (withTwoTail.length <= maxChars) return withTwoTail;
  }
  if (segs.length >= 3) return `${segs[0]}/.../${segs[segs.length - 1]}`;
  return full;
}

function splitAbsForPrefix(absPath: string): { root: string; segs: string[]; cmpSegs: string[] } {
  const isWin = WIN_ABS_RE.test(absPath);
  const root = isWin ? `${absPath.slice(0, 2)}/` : '/';
  const body = isWin ? absPath.slice(2) : absPath;
  const segs = body.split('/').filter(Boolean);
  const cmpSegs = isWin ? segs.map((s) => s.toLowerCase()) : segs;
  return { root, segs, cmpSegs };
}

function formatCanonicalWorkspaceRelative(
  canonical: string,
  wsCanonical: string,
): FormattedToolStepTitle | null {
  const wsNorm = wsCanonical.replace(/\/+$/, '');
  const isWin = WIN_ABS_RE.test(canonical);
  const canCmp = isWin ? canonical.toLowerCase() : canonical;
  const wsCmp = isWin ? wsNorm.toLowerCase() : wsNorm;
  if (!wsCmp || (canCmp !== wsCmp && !canCmp.startsWith(`${wsCmp}/`))) return null;
  const rel = canonical.slice(wsNorm.length).replace(/^\/+/, '');
  if (!rel) return { label: '.', tooltip: canonical };
  const relSegs = rel.split('/').filter(Boolean);
  return {
    label: rel.length <= 64 ? rel : formatSegmentedDisplayPath(relSegs, 64, 5),
    tooltip: canonical,
  };
}

function formatCanonicalAdjacentProject(
  canonical: string,
  wsCanonical: string,
): FormattedToolStepTitle | null {
  const wsParts = splitAbsForPrefix(wsCanonical);
  const canParts = splitAbsForPrefix(canonical);
  if (wsParts.root.toLowerCase() !== canParts.root.toLowerCase()) return null;
  let common = 0;
  const limit = Math.min(wsParts.cmpSegs.length, canParts.cmpSegs.length);
  while (common < limit && wsParts.cmpSegs[common] === canParts.cmpSegs[common]) {
    common += 1;
  }
  if (common < 2) return null;
  let div = canParts.segs.slice(common);
  if (div.length >= 3 && ADJACENT_CONTAINER_RE.test(div[0] ?? '')) {
    div = div.slice(1);
  }
  if (div.length === 0) return null;
  return { label: formatSegmentedDisplayPath(div, 48, 4), tooltip: canonical };
}

export function formatCanonicalPathDisplay(
  canonical: string,
  wsCanonical: string | null,
): FormattedToolStepTitle {
  if (wsCanonical) {
    const relHit = formatCanonicalWorkspaceRelative(canonical, wsCanonical);
    if (relHit) return relHit;
  }
  const unixHome = UNIX_HOME_RE.exec(canonical);
  if (unixHome) return { label: formatHomeDisplayPath(unixHome[1] ?? ''), tooltip: canonical };
  const winHome = WIN_HOME_RE.exec(canonical);
  if (winHome) return { label: formatHomeDisplayPath(winHome[1] ?? ''), tooltip: canonical };
  if (wsCanonical) {
    const adjHit = formatCanonicalAdjacentProject(canonical, wsCanonical);
    if (adjHit) return adjHit;
  }
  if (canonical.length <= 48) return { label: canonical, tooltip: canonical };
  const absParts = splitAbsForPrefix(canonical);
  if (absParts.segs.length >= 4) {
    return {
      label: `${absParts.root}${formatSegmentedDisplayPath(absParts.segs, 48, 3)}`,
      tooltip: canonical,
    };
  }
  return { label: canonical, tooltip: canonical };
}

export function formatRelativeFallbackDisplay(
  rawPath: string,
  originalTitle: string,
): FormattedToolStepTitle {
  const slashNorm = rawPath.replace(/\\/g, '/');
  const hadDotDot = /^(?:\.\.\/)+/.test(slashNorm);
  const stripped = slashNorm.replace(/^(?:\.\.?\/)+/, '');
  if (!stripped) return { label: originalTitle, tooltip: originalTitle };
  const relHome = /^(?:Users|home)\/[^/]+(?:\/(.*))?$/.exec(stripped);
  if (relHome) {
    return { label: formatHomeDisplayPath(relHome[1] ?? ''), tooltip: `/${stripped}` };
  }
  let segs = stripped.split('/').filter(Boolean);
  if (hadDotDot && segs.length >= 3 && ADJACENT_CONTAINER_RE.test(segs[0] ?? '')) {
    segs = segs.slice(1);
  }
  const label = hadDotDot
    ? formatSegmentedDisplayPath(segs, 48, 4)
    : stripped.length <= 64
      ? stripped
      : formatSegmentedDisplayPath(segs, 64, 5);
  return { label: label || stripped, tooltip: stripped };
}

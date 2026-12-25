import {
  CODE_EXTS,
  DOC_EXTS,
  HTML_EXTS,
  MARKDOWN_EXTS,
  TEXT_EXTS,
  extractFileExtLower,
} from '../../lib/file-types';

export const TOOL_IMAGE_EXTS: ReadonlySet<string> = new Set([
  'png',
  'jpg',
  'jpeg',
  'webp',
  'gif',
  'bmp',
  'svg',
  'avif',
]);

const EXTRA_SOURCE_EXTS: ReadonlySet<string> = new Set([
  'lock',
  'env',
  'cmake',
  'proto',
  'graphql',
  'gql',
  'gradle',
  'properties',
  'diff',
  'patch',
  'bat',
  'cmd',
  'zsh',
  'fish',
  'bash',
  'mts',
  'cts',
  'd.ts',
  'jsonc',
  'json5',
  'mdx',
  'rst',
  'tex',
]);

const WIN_ABS_RE = /^[A-Za-z]:[\\/]/;
const WIN_UNC_RE = /^\\\\[^\\]+\\[^\\]+/;
const MAC_ONLY_ROOT_RE = /^\/(?:Users|Applications|Volumes|Library)\//;
const LINUX_ONLY_ROOT_RE = /^\/home\//;
const MAC_BOTFLOW_DATA_RE = /\/Library\/Application Support\/botflow-desktop\//i;
const UNIX_KNOWN_ROOT_RE = /^(?:Users|home|tmp|var|opt|Applications|Volumes|etc|usr|private)\//;

export type HostOsFamily = 'win' | 'mac' | 'linux';

export function detectCurrentHostOs(): HostOsFamily {
  const host = typeof window !== 'undefined' ? (window as { bfHost?: { windowChromeStyle?: string } }).bfHost : undefined;
  const style = host?.windowChromeStyle;
  if (style === 'win' || style === 'mac' || style === 'linux') return style;
  if (typeof navigator !== 'undefined') {
    const plat = `${navigator.platform ?? ''} ${navigator.userAgent ?? ''}`.toLowerCase();
    if (plat.includes('mac') || plat.includes('darwin')) return 'mac';
    if (/\bwin(?:32|64|dows|nt)\b/.test(plat)) return 'win';
    if (plat.includes('linux')) return 'linux';
  }
  const procPlat = (globalThis as { process?: { platform?: string } }).process?.platform;
  if (procPlat === 'win32') return 'win';
  if (procPlat === 'darwin') return 'mac';
  return 'linux';
}

/**
 * Guards against emitting raw `file:///` URLs for foreign-host paths synced across machines
 * (e.g. macOS user Library/Application Support/botflow-desktop attachments on a Windows/Linux Follower,
 * or Windows drive paths on macOS/Linux).
 */
export function isLocalPathCompatibleWithCurrentHost(
  absPath: string | null | undefined,
  hostOs?: HostOsFamily,
): boolean {
  const raw = typeof absPath === 'string' ? absPath.trim() : '';
  if (!raw) return false;
  const normalized = /^\/[A-Za-z]:[\\/]/.test(raw) ? raw.slice(1) : raw;
  const os = hostOs ?? detectCurrentHostOs();
  const isWinPath = WIN_ABS_RE.test(normalized) || WIN_UNC_RE.test(normalized);
  if (os === 'win') {
    return isWinPath;
  }
  if (isWinPath) return false;
  if (!normalized.startsWith('/')) return false;
  if (os === 'linux' && (MAC_ONLY_ROOT_RE.test(normalized) || MAC_BOTFLOW_DATA_RE.test(normalized))) {
    return false;
  }
  if (os === 'mac' && LINUX_ONLY_ROOT_RE.test(normalized)) {
    return false;
  }
  return true;
}
const EXPLICIT_FILE_PREFIX_RE =
  /^(?:file|read_file|view_file|get-content|读取|查看文件|查看图像|查看图片)(?:\s*[:：]\s*|\s+)(.+)$/i;

export interface ExtractedToolPath {
  path: string;
  explicitFilePrefix: boolean;
}

export interface ResolvedToolImage {
  absPath: string;
  fileUri: string;
  name: string;
}

export interface FormattedToolStepTitle {
  label: string;
  tooltip: string;
}

const UNIX_HOME_RE = /^\/(?:Users|home)\/[^/]+(?:\/(.*))?$/;
const WIN_HOME_RE = /^[A-Za-z]:\/Users\/[^/]+(?:\/(.*))?$/i;
const ADJACENT_CONTAINER_RE = /^(?:projects|repos|worktrees|workspace|workspaces)$/i;

function hasControlChars(s: string): boolean {
  for (let i = 0; i < s.length; i += 1) {
    const code = s.charCodeAt(i);
    if (code <= 0x1f || code === 0x7f) return true;
  }
  return false;
}

function cleanCandidatePath(raw: string): string | null {
  let s = raw.trim();
  if (!s) return null;
  // Strip wrapping quotes or backticks.
  if (
    (s.startsWith('"') && s.endsWith('"')) ||
    (s.startsWith("'") && s.endsWith("'")) ||
    (s.startsWith('`') && s.endsWith('`'))
  ) {
    s = s.slice(1, -1).trim();
  }
  // Strip trailing line/column/range markers such as :12, :12-34, :12:5, #L10-L20.
  s = s.replace(/#L\d+(?:-L?\d+)?$/i, '').trim();
  s = s.replace(/:(\d+)(?::\d+)?(?:-\d+(?::\d+)?)?$/, '').trim();
  // Strip trailing punctuation often appended in summaries.
  s = s.replace(/[),.;:!?'"`]+$/, '').trim();
  if (!s || s.length > 2048 || hasControlChars(s)) return null;
  const low = s.toLowerCase();
  if (
    low.startsWith('http://') ||
    low.startsWith('https://') ||
    low.startsWith('javascript:') ||
    low.startsWith('data:') ||
    low.startsWith('vbscript:') ||
    low.startsWith('botflow:')
  ) {
    return null;
  }
  return s;
}

/**
 * Extracts a file path from a tool step title such as:
 * - `File ../../../../Users/example/.../media_0.png`
 * - `File ../Projects/BotFlow_C_wt_opt/clients/desktop/ui/src/rpc/client.ts`
 * - `read_file: /Users/example/app.ts`
 */
export function extractToolFilePath(title: string): ExtractedToolPath | null {
  const trimmed = (title || '').trim();
  if (!trimmed) return null;

  const prefixMatch = EXPLICIT_FILE_PREFIX_RE.exec(trimmed);
  if (prefixMatch && prefixMatch[1]) {
    const cleaned = cleanCandidatePath(prefixMatch[1]);
    if (cleaned) {
      return { path: cleaned, explicitFilePrefix: true };
    }
  }

  // Match bare path-like titles containing a separator and file extension (not URLs).
  if (!/\s/.test(trimmed) && /[\\/]/.test(trimmed)) {
    const cleaned = cleanCandidatePath(trimmed);
    if (cleaned && extractFileExtLower(cleaned)) {
      return { path: cleaned, explicitFilePrefix: false };
    }
  }

  // Extract embedded image path inside generic titles (e.g. `view /abs/path/shot.png`).
  const imgTokenMatch = trimmed.match(
    /((?:file:\/\/\/|[A-Za-z]:[\\/]|\/|\.{1,2}[\\/])[^\s"'`<>]+\.(?:png|jpe?g|webp|gif|bmp|svg|avif))/i,
  );
  if (imgTokenMatch && imgTokenMatch[1]) {
    const cleaned = cleanCandidatePath(imgTokenMatch[1]);
    if (cleaned) {
      return { path: cleaned, explicitFilePrefix: false };
    }
  }

  return null;
}

export function isToolImagePath(rawPath: string): boolean {
  const ext = extractFileExtLower(rawPath);
  return ext.length > 0 && TOOL_IMAGE_EXTS.has(ext);
}

export function isToolSourceOrTextPath(rawPath: string): boolean {
  const ext = extractFileExtLower(rawPath);
  if (!ext) return false;
  return (
    CODE_EXTS.has(ext) ||
    MARKDOWN_EXTS.has(ext) ||
    TEXT_EXTS.has(ext) ||
    DOC_EXTS.has(ext) ||
    HTML_EXTS.has(ext) ||
    EXTRA_SOURCE_EXTS.has(ext)
  );
}

function normalizePosixSegments(rawSegments: readonly string[]): string[] {
  const stack: string[] = [];
  for (const seg of rawSegments) {
    if (!seg || seg === '.') continue;
    if (seg === '..') {
      if (stack.length > 0) stack.pop();
      continue;
    }
    stack.push(seg);
  }
  return stack;
}

function decodeFileUriToLocalPath(raw: string): string | null {
  let s = raw.slice('file:///'.length);
  const hashIdx = s.indexOf('#');
  if (hashIdx >= 0) s = s.slice(0, hashIdx);
  const qIdx = s.indexOf('?');
  if (qIdx >= 0) s = s.slice(0, qIdx);
  if (/%[0-9a-fA-F]{2}/.test(s)) {
    try {
      s = decodeURIComponent(s);
    } catch {
      return null;
    }
  }
  if (/^\/[A-Za-z]:[\\/]/.test(s)) s = s.slice(1);
  if (!WIN_ABS_RE.test(s) && !s.startsWith('/')) s = `/${s}`;
  return s;
}

/**
 * Resolves an absolute or workspace-relative local path (including `../../../../...`)
 * into a clean canonical absolute local path with all `.` / `..` segments collapsed.
 */
export function resolveCanonicalLocalPath(
  rawPath: string | null | undefined,
  workspacePath?: string | null,
): string | null {
  let cleaned = typeof rawPath === 'string' ? cleanCandidatePath(rawPath) : null;
  if (!cleaned) return null;

  if (cleaned.toLowerCase().startsWith('file:///')) {
    cleaned = decodeFileUriToLocalPath(cleaned);
    if (!cleaned || hasControlChars(cleaned)) return null;
  }

  if (/^\/[A-Za-z]:[\\/]/.test(cleaned)) {
    cleaned = cleaned.slice(1);
  }

  // Case 1: Windows absolute path (e.g. C:\Users\a\..\b.png)
  if (WIN_ABS_RE.test(cleaned)) {
    const drive = cleaned.slice(0, 2);
    const rest = cleaned.slice(2).replace(/\\/g, '/').split('/');
    const stack = normalizePosixSegments(rest);
    return `${drive}/${stack.join('/')}`;
  }

  // Case 2: POSIX absolute path (e.g. /Users/example/../example/media_0.png)
  if (cleaned.startsWith('/')) {
    const stack = normalizePosixSegments(cleaned.split('/'));
    return `/${stack.join('/')}`;
  }

  // Case 3: Relative path resolved against project workspacePath
  const baseRaw = typeof workspacePath === 'string' ? workspacePath.trim() : '';
  if (baseRaw && !hasControlChars(baseRaw)) {
    const baseClean = /^\/[A-Za-z]:[\\/]/.test(baseRaw) ? baseRaw.slice(1) : baseRaw;
    if (WIN_ABS_RE.test(baseClean)) {
      const drive = baseClean.slice(0, 2);
      const baseParts = baseClean.slice(2).replace(/\\/g, '/').split('/');
      const relParts = cleaned.replace(/\\/g, '/').split('/');
      const stack = normalizePosixSegments([...baseParts, ...relParts]);
      return `${drive}/${stack.join('/')}`;
    }
    if (baseClean.startsWith('/')) {
      const baseParts = baseClean.replace(/\\/g, '/').split('/');
      const relParts = cleaned.replace(/\\/g, '/').split('/');
      const stack = normalizePosixSegments([...baseParts, ...relParts]);
      return `/${stack.join('/')}`;
    }
  }

  // Fallback when workspacePath is unavailable: if a leading `../` chain lands on a known
  // POSIX top-level root (e.g. `../../../../Users/example/.../media_0.png`), anchor at `/`.
  const normalizedRel = cleaned.replace(/\\/g, '/');
  const strippedDotDot = normalizedRel.replace(/^(?:\.\.\/)+/, '');
  if (strippedDotDot !== normalizedRel && UNIX_KNOWN_ROOT_RE.test(strippedDotDot)) {
    const stack = normalizePosixSegments(strippedDotDot.split('/'));
    return `/${stack.join('/')}`;
  }

  return null;
}

/**
 * Converts a canonical absolute local path into a `file:///` URI (never `botflow://`).
 */
export function toCanonicalFileUri(absPath: string): string {
  const slashPath = absPath.replace(/\\/g, '/');
  if (WIN_ABS_RE.test(slashPath)) {
    const drive = slashPath.slice(0, 2);
    const segs = slashPath
      .slice(2)
      .split('/')
      .filter((s) => s.length > 0)
      .map((s) => encodeURIComponent(s));
    return `file:///${drive}/${segs.join('/')}`;
  }
  const segs = slashPath
    .split('/')
    .filter((s) => s.length > 0)
    .map((s) => encodeURIComponent(s));
  return `file:///${segs.join('/')}`;
}

export function resolveToolImageTarget(
  rawPath: string | null | undefined,
  workspacePath?: string | null,
  hostOs?: HostOsFamily,
): ResolvedToolImage | null {
  const absPath = resolveCanonicalLocalPath(rawPath, workspacePath);
  if (!absPath || !isToolImagePath(absPath)) return null;
  if (!isLocalPathCompatibleWithCurrentHost(absPath, hostOs)) return null;
  const parts = absPath.split(/[\\/]/).filter(Boolean);
  const name = parts[parts.length - 1] ?? absPath;
  return {
    absPath,
    fileUri: toCanonicalFileUri(absPath),
    name,
  };
}

function formatHomeDisplayPath(homeRest: string, maxChars = 48): string {
  const segs = homeRest.split('/').filter(Boolean);
  if (segs.length === 0) return '~';
  const full = `~/${segs.join('/')}`;
  if (full.length <= maxChars && segs.length <= 3) return full;
  if (segs.length >= 3) {
    return `~/${segs[0]}/.../${segs[segs.length - 1]}`;
  }
  return full;
}

function formatSegmentedDisplayPath(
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
  if (segs.length >= 3) {
    return `${segs[0]}/.../${segs[segs.length - 1]}`;
  }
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

/**
 * Formats a tool step title for compact display in TurnProcessPanel.
 * File-prefixed steps (`File ...`, `read_file ...`, `view_file ...`) are resolved to clean
 * workspace-relative, `~/` home-collapsed, or adjacent-project paths without raw `File ../../../../`
 * chains, while keeping the full canonical absolute path in `tooltip`.
 * Non-file tool titles (shell commands, MCP tools, git commands) are returned unchanged.
 */
export function formatToolStepDisplayTitle(
  title: string,
  workspacePath?: string | null,
): FormattedToolStepTitle {
  const trimmed = (title || '').trim();
  if (!trimmed) return { label: '', tooltip: '' };

  const extracted = extractToolFilePath(trimmed);
  const isBareDotDotPath = !/\s/.test(trimmed) && /^(?:\.\.?[\\/])+/.test(trimmed);
  if (!extracted?.explicitFilePrefix && !isBareDotDotPath) {
    return { label: trimmed, tooltip: trimmed };
  }

  const rawPath = extracted?.explicitFilePrefix ? extracted.path : trimmed;
  const canonical = resolveCanonicalLocalPath(rawPath, workspacePath);
  const wsCanonical =
    workspacePath && workspacePath.trim() ? resolveCanonicalLocalPath(workspacePath.trim()) : null;

  if (canonical) {
    if (wsCanonical) {
      const wsNorm = wsCanonical.replace(/\/+$/, '');
      const isWin = WIN_ABS_RE.test(canonical);
      const canCmp = isWin ? canonical.toLowerCase() : canonical;
      const wsCmp = isWin ? wsNorm.toLowerCase() : wsNorm;
      if (wsCmp && (canCmp === wsCmp || canCmp.startsWith(`${wsCmp}/`))) {
        const rel = canonical.slice(wsNorm.length).replace(/^\/+/, '');
        if (!rel) return { label: '.', tooltip: canonical };
        const relSegs = rel.split('/').filter(Boolean);
        return {
          label: rel.length <= 64 ? rel : formatSegmentedDisplayPath(relSegs, 64, 5),
          tooltip: canonical,
        };
      }
    }

    const unixHome = UNIX_HOME_RE.exec(canonical);
    if (unixHome) {
      return { label: formatHomeDisplayPath(unixHome[1] ?? ''), tooltip: canonical };
    }
    const winHome = WIN_HOME_RE.exec(canonical);
    if (winHome) {
      return { label: formatHomeDisplayPath(winHome[1] ?? ''), tooltip: canonical };
    }

    if (wsCanonical) {
      const wsParts = splitAbsForPrefix(wsCanonical);
      const canParts = splitAbsForPrefix(canonical);
      if (wsParts.root.toLowerCase() === canParts.root.toLowerCase()) {
        let common = 0;
        const limit = Math.min(wsParts.cmpSegs.length, canParts.cmpSegs.length);
        while (common < limit && wsParts.cmpSegs[common] === canParts.cmpSegs[common]) {
          common += 1;
        }
        if (common >= 2) {
          let div = canParts.segs.slice(common);
          if (div.length >= 3 && ADJACENT_CONTAINER_RE.test(div[0] ?? '')) {
            div = div.slice(1);
          }
          if (div.length > 0) {
            return { label: formatSegmentedDisplayPath(div, 48, 4), tooltip: canonical };
          }
        }
      }
    }

    if (canonical.length <= 48) {
      return { label: canonical, tooltip: canonical };
    }
    const absParts = splitAbsForPrefix(canonical);
    if (absParts.segs.length >= 4) {
      return {
        label: `${absParts.root}${formatSegmentedDisplayPath(absParts.segs, 48, 3)}`,
        tooltip: canonical,
      };
    }
    return { label: canonical, tooltip: canonical };
  }

  // Fallback when workspacePath is unavailable and rawPath is relative (including legacy 63B truncated DB entries).
  const slashNorm = rawPath.replace(/\\/g, '/');
  const hadDotDot = /^(?:\.\.\/)+/.test(slashNorm);
  const stripped = slashNorm.replace(/^(?:\.\.?\/)+/, '');
  if (!stripped) return { label: trimmed, tooltip: trimmed };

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

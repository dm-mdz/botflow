import { extractFileExtLower } from '../../lib/file_types';
import { formatCanonicalPathDisplay, formatRelativeFallbackDisplay, type FormattedToolStepTitle } from './tool_path_display';

export type { FormattedToolStepTitle };
export type HostOsFamily = 'win' | 'mac' | 'linux';
export interface ExtractedToolPath { path: string; explicitFilePrefix: boolean; }
export interface ResolvedToolImage { absPath: string; fileUri: string; name: string; }

export const TOOL_IMAGE_EXTS: ReadonlySet<string> = new Set(['png', 'jpg', 'jpeg', 'webp', 'gif', 'bmp', 'svg', 'avif']);

const WIN_ABS_RE = /^[A-Za-z]:[\\/]/;
const WIN_UNC_RE = /^\\\\[^\\]+\\[^\\]+/;
const MAC_ONLY_ROOT_RE = /^\/(?:Users|Applications|Volumes|Library)\//;
const LINUX_ONLY_ROOT_RE = /^\/home\//;
const MAC_BOTFLOW_DATA_RE = /\/Library\/Application Support\/botflow-desktop\//i;
const UNIX_KNOWN_ROOT_RE = /^(?:Users|home|tmp|var|opt|Applications|Volumes|etc|usr|private)\//;
const FILE_URI_RE = /^file:\/\/(?:localhost)?\//i;
const NON_LOCAL_RE = /^(?:https?|javascript|data|vbscript|botflow):/i;
const CTRL_RE = /[\x00-\x1f\x7f]/;
const EXPLICIT_FILE_PREFIX_RE = /^(?:file|read_file|view_file|get-content|读取|查看文件|查看图像|查看图片)(?:\s*[:：]\s*|\s+)(.+)$/i;

export function detectCurrentHostOs(): HostOsFamily {
  const style = typeof window !== 'undefined' ? (window as { bfHost?: { windowChromeStyle?: string } }).bfHost?.windowChromeStyle : undefined;
  if (style === 'win' || style === 'mac' || style === 'linux') return style;
  if (typeof navigator !== 'undefined') {
    const plat = `${navigator.platform ?? ''} ${navigator.userAgent ?? ''}`.toLowerCase();
    if (plat.includes('mac') || plat.includes('darwin')) return 'mac';
    if (/\bwin(?:32|64|dows|nt)\b/.test(plat)) return 'win';
    if (plat.includes('linux')) return 'linux';
  }
  const procPlat = (globalThis as { process?: { platform?: string } }).process?.platform;
  return procPlat === 'win32' ? 'win' : procPlat === 'darwin' ? 'mac' : 'linux';
}

export function isLocalPathCompatibleWithCurrentHost(absPath: string | null | undefined, hostOs?: HostOsFamily): boolean {
  const raw = typeof absPath === 'string' ? absPath.trim() : '';
  if (!raw) return false;
  const norm = /^\/[A-Za-z]:[\\/]/.test(raw) ? raw.slice(1) : raw;
  const os = hostOs ?? detectCurrentHostOs();
  const isWin = WIN_ABS_RE.test(norm) || WIN_UNC_RE.test(norm);
  if (os === 'win') return isWin;
  if (isWin || !norm.startsWith('/')) return false;
  if (os === 'linux' && (MAC_ONLY_ROOT_RE.test(norm) || MAC_BOTFLOW_DATA_RE.test(norm))) return false;
  return !(os === 'mac' && LINUX_ONLY_ROOT_RE.test(norm));
}

function cleanCandidatePath(raw: string): string | null {
  let s = raw.trim();
  if (!s) return null;
  if ((s[0] === '"' && s.endsWith('"')) || (s[0] === "'" && s.endsWith("'")) || (s[0] === '`' && s.endsWith('`'))) s = s.slice(1, -1).trim();
  s = s.replace(/#L\d+(?:-L?\d+)?$/i, '').replace(/:(\d+)(?::\d+)?(?:-\d+(?::\d+)?)?$/, '').replace(/[),.;:!?'"`]+$/, '').trim();
  return !s || s.length > 2048 || CTRL_RE.test(s) || NON_LOCAL_RE.test(s) ? null : s;
}

export function extractToolFilePath(title: string): ExtractedToolPath | null {
  const trimmed = (title || '').trim();
  if (!trimmed) return null;
  const pfx = EXPLICIT_FILE_PREFIX_RE.exec(trimmed);
  if (pfx?.[1]) {
    const cleaned = cleanCandidatePath(pfx[1]);
    if (cleaned) return { path: cleaned, explicitFilePrefix: true };
  }
  if (!/\s/.test(trimmed) && /[\\/]/.test(trimmed)) {
    const cleaned = cleanCandidatePath(trimmed);
    if (cleaned && extractFileExtLower(cleaned)) return { path: cleaned, explicitFilePrefix: false };
  }
  const img = /((?:file:\/\/\/|[A-Za-z]:[\\/]|\/|\.{1,2}[\\/])[^\s"'`<>]+\.(?:png|jpe?g|webp|gif|bmp|svg|avif))/i.exec(trimmed);
  const cleaned = img?.[1] ? cleanCandidatePath(img[1]) : null;
  return cleaned ? { path: cleaned, explicitFilePrefix: false } : null;
}

export const isToolImagePath = (rawPath: string): boolean => TOOL_IMAGE_EXTS.has(extractFileExtLower(rawPath));

function normalizePosixSegments(rawSegments: readonly string[]): string[] {
  const stack: string[] = [];
  for (const seg of rawSegments) {
    if (!seg || seg === '.') continue;
    if (seg === '..') stack.pop();
    else stack.push(seg);
  }
  return stack;
}

function joinRootPath(rootBase: string, relParts: readonly string[]): string {
  const clean = /^\/[A-Za-z]:[\\/]/.test(rootBase) ? rootBase.slice(1) : rootBase;
  const isWin = WIN_ABS_RE.test(clean);
  const stack = normalizePosixSegments([...(isWin ? clean.slice(2) : clean).replace(/\\/g, '/').split('/'), ...relParts]);
  return isWin ? `${clean.slice(0, 2)}/${stack.join('/')}` : `/${stack.join('/')}`;
}

export function resolveCanonicalLocalPath(rawPath: string | null | undefined, workspacePath?: string | null): string | null {
  let cleaned = typeof rawPath === 'string' ? cleanCandidatePath(rawPath) : null;
  if (!cleaned) return null;
  if (FILE_URI_RE.test(cleaned)) {
    let s = cleaned.replace(FILE_URI_RE, '').split(/[?#]/)[0] ?? '';
    if (/%[0-9a-fA-F]{2}/.test(s)) {
      try { s = decodeURIComponent(s); } catch { return null; }
    }
    if (/^\/[A-Za-z]:[\\/]/.test(s)) s = s.slice(1);
    cleaned = !WIN_ABS_RE.test(s) && !s.startsWith('/') ? `/${s}` : s;
    if (!cleaned || CTRL_RE.test(cleaned)) return null;
  }
  if (/^\/[A-Za-z]:[\\/]/.test(cleaned)) cleaned = cleaned.slice(1);
  if (WIN_ABS_RE.test(cleaned) || cleaned.startsWith('/')) return joinRootPath(cleaned, []);
  const baseRaw = typeof workspacePath === 'string' ? workspacePath.trim() : '';
  if (baseRaw && !CTRL_RE.test(baseRaw) && (WIN_ABS_RE.test(baseRaw.replace(/^\//, '')) || baseRaw.startsWith('/'))) {
    return joinRootPath(baseRaw, cleaned.replace(/\\/g, '/').split('/'));
  }
  const rel = cleaned.replace(/\\/g, '/');
  const stripped = rel.replace(/^(?:\.\.\/)+/, '');
  return stripped !== rel && UNIX_KNOWN_ROOT_RE.test(stripped) ? `/${normalizePosixSegments(stripped.split('/')).join('/')}` : null;
}

export function toCanonicalFileUri(absPath: string): string {
  const slash = absPath.replace(/\\/g, '/');
  const isWin = WIN_ABS_RE.test(slash);
  const segs = (isWin ? slash.slice(2) : slash).split('/').filter(Boolean).map(encodeURIComponent);
  return isWin ? `file:///${slash.slice(0, 2)}/${segs.join('/')}` : `file:///${segs.join('/')}`;
}

export function resolveToolImageTarget(rawPath: string | null | undefined, workspacePath?: string | null, hostOs?: HostOsFamily): ResolvedToolImage | null {
  const absPath = resolveCanonicalLocalPath(rawPath, workspacePath);
  if (!absPath || !isToolImagePath(absPath) || !isLocalPathCompatibleWithCurrentHost(absPath, hostOs)) return null;
  const parts = absPath.split(/[\\/]/).filter(Boolean);
  return { absPath, fileUri: toCanonicalFileUri(absPath), name: parts[parts.length - 1] ?? absPath };
}

export function formatToolStepDisplayTitle(title: string, workspacePath?: string | null): FormattedToolStepTitle {
  const trimmed = (title || '').trim();
  if (!trimmed) return { label: '', tooltip: '' };
  const extracted = extractToolFilePath(trimmed);
  const isBareDotDot = !/\s/.test(trimmed) && /^(?:\.\.?[\\/])+/.test(trimmed);
  if (!extracted?.explicitFilePrefix && !isBareDotDot) return { label: trimmed, tooltip: trimmed };
  const rawPath = extracted?.explicitFilePrefix ? extracted.path : trimmed;
  const canonical = resolveCanonicalLocalPath(rawPath, workspacePath);
  const wsCanonical = workspacePath?.trim() ? resolveCanonicalLocalPath(workspacePath.trim()) : null;
  return canonical ? formatCanonicalPathDisplay(canonical, wsCanonical) : formatRelativeFallbackDisplay(rawPath, trimmed);
}

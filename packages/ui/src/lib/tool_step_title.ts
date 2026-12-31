import type { StreamToolStepLike } from '../bindings/stream_turn_helpers';

const RAW_JSON_OBJECT_RE = /^\{\s*(?:"|\})/;
const RAW_JSON_ARRAY_RE = /^\[\s*(?:\{|\[|"|-?\d|true|false|null|\])/;
const RAW_STDOUT_PREFIX_RE = /^(?:Showing lines \d+|Command exited with code|Exit code:|total \d+\b|diff --git\b|HTTP\/\d|STDOUT:|STDERR:)/i;
const CLEAN_SINGLE_TOKEN_RE = /^[\w./:@-]{1,48}$/;
const DISPLAY_PATH_RE = /(?:\.\.[\\/]){2,}[^\s'"`)\]]+|(?<![A-Za-z0-9_-])\/(?:Users|Volumes|private\/var|home)\/[^\s'"`)\]]+|(?<![A-Za-z0-9_])[A-Za-z]:[\\/]Users[\\/][^\s'"`)\]]+/g;
const TRAILING_PUNCT_RE = /([,;.!?。，；：:]+)$/;
const LINE_SUFFIX_RE = /(:\d+(?::\d+)?)$/;

const TOOL_SEMANTIC_LABELS: Readonly<Record<string, string>> = {
  read_file: '读取文件', view_file: '读取文件', run_command: '执行命令',
  edit_file: '编辑文件', write_file: '写入文件', list_dir: '列出目录',
  grep_search: '搜索代码', search_files: '搜索文件', search_web: '检索网页',
};

const MAX_SUMMARY_CHARS = 56;

function shortenDisplayPathToken(rawToken: string): string {
  const punct = TRAILING_PUNCT_RE.exec(rawToken)?.[1] ?? '';
  const bodyWithLine = punct ? rawToken.slice(0, -punct.length) : rawToken;
  const lineSuffix = LINE_SUFFIX_RE.exec(bodyWithLine)?.[1] ?? '';
  const pathBody = lineSuffix ? bodyWithLine.slice(0, -lineSuffix.length) : bodyWithLine;
  const segs = pathBody.split(/[\\/]+/).filter((s) => s.length > 0 && s !== '.' && s !== '..');
  if (segs[0] && /^[A-Za-z]:$/.test(segs[0])) segs.shift();
  const first = (segs[0] ?? '').toLowerCase();
  const isUserHome = first === 'users' || first === 'home';
  if (isUserHome || first === 'volumes') {
    segs.splice(0, Math.min(2, segs.length));
  } else if (first === 'private' && (segs[1] ?? '').toLowerCase() === 'var') {
    segs.splice(0, 2);
    if ((segs[0] ?? '').toLowerCase() === 'folders') {
      const tIdx = segs.indexOf('T');
      segs.splice(0, tIdx >= 0 && tIdx <= 4 ? tIdx + 1 : Math.min(3, segs.length));
    }
  }
  const shortPath = segs.length >= 2
    ? `…/${segs[segs.length - 2]}/${segs[segs.length - 1]}`
    : (segs[0] ?? (isUserHome ? '~' : '…'));
  return `${shortPath}${lineSuffix}${punct}`;
}

export function sanitizeDisplayPaths(text: string): string {
  return text ? text.replace(DISPLAY_PATH_RE, shortenDisplayPathToken) : text;
}

export function looksLikeRawToolOutput(raw: string | undefined | null): boolean {
  const trimmed = (raw ?? '').trim();
  if (!trimmed) return false;
  if (RAW_JSON_OBJECT_RE.test(trimmed) || RAW_JSON_ARRAY_RE.test(trimmed) || RAW_STDOUT_PREFIX_RE.test(trimmed)) {
    return true;
  }
  const lines = trimmed.split(/\r?\n/);
  const first = lines[0]?.trim() ?? '';
  return lines.length >= 3 && (first.length > 64 || !CLEAN_SINGLE_TOKEN_RE.test(first));
}

export function mergeToolStepUpdate(
  prev: { id?: string; name?: string; status?: string; summary?: string } | undefined,
  incoming: StreamToolStepLike,
): StreamToolStepLike {
  const prevName = (prev?.name ?? '').trim();
  const incName = (incoming.name ?? '').trim();
  const prevSummary = (prev?.summary ?? '').trim();
  const incSummary = (incoming.summary ?? '').trim();
  const prevNameClean = Boolean(prevName && !looksLikeRawToolOutput(prevName));
  const incNameClean = Boolean(incName && !looksLikeRawToolOutput(incName));
  const nextName = prevNameClean && (!incName || !incNameClean || incName === incSummary) ? prevName : incName;
  const fallbackSummary = prevSummary && !looksLikeRawToolOutput(prevSummary) ? prevSummary : '';
  const nextSummary = incSummary ? (looksLikeRawToolOutput(incSummary) ? fallbackSummary : incSummary) : fallbackSummary;
  return { id: incoming.id || prev?.id || 'tool', name: nextName, status: incoming.status, summary: nextSummary };
}

function inferFallbackLabelFromRaw(raw: string): string {
  const trimmed = raw.trim();
  if (/^Showing lines \d+/i.test(trimmed)) return '读取文件';
  if (/^(?:Command exited with code|Exit code:|STDOUT:|STDERR:)/i.test(trimmed)) return '执行命令';
  return /^diff --git\b/.test(trimmed) ? '查看代码变更' : '工具调用';
}

function clipSingleLine(text: string): string {
  const oneLine = text.replace(/[\r\n]+/g, ' ').trim();
  return oneLine.length <= MAX_SUMMARY_CHARS ? oneLine : `${oneLine.slice(0, MAX_SUMMARY_CHARS - 1)}…`;
}

export function formatDynamicToolStepTitle(step: { name?: string; title?: string; summary?: string }): string {
  const rawName = (step.name ?? '').trim();
  const rawTitle = (step.title ?? '').trim();
  const rawSummary = (step.summary ?? '').trim();
  const cleanName = rawName && !looksLikeRawToolOutput(rawName) ? sanitizeDisplayPaths(rawName) : '';
  const cleanTitle = rawTitle && !looksLikeRawToolOutput(rawTitle) ? sanitizeDisplayPaths(rawTitle) : '';
  const cleanSummary = rawSummary && !looksLikeRawToolOutput(rawSummary) && !/[\r\n]/.test(rawSummary)
    ? clipSingleLine(sanitizeDisplayPaths(rawSummary))
    : '';
  const baseRaw = cleanName || cleanTitle;
  if (baseRaw) {
    const display = TOOL_SEMANTIC_LABELS[baseRaw.toLowerCase()] ?? baseRaw;
    return cleanSummary && cleanSummary !== baseRaw && cleanSummary !== display ? `${display} · ${cleanSummary}` : display;
  }
  if (cleanSummary) return cleanSummary;
  const dirtySample = rawTitle || rawName || rawSummary;
  return dirtySample ? inferFallbackLabelFromRaw(dirtySample) : '执行工具';
}

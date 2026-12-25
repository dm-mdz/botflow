import type { StreamToolStepLike } from '../stores/stream_metrics';

const RAW_JSON_OBJECT_RE = /^\{\s*(?:"|\})/;
const RAW_JSON_ARRAY_RE = /^\[\s*(?:\{|\[|"|-?\d|true|false|null|\])/;
const RAW_STDOUT_PREFIX_RE =
  /^(?:Showing lines \d+|Command exited with code|Exit code:|total \d+\b|diff --git\b|HTTP\/\d|STDOUT:|STDERR:)/i;
const CLEAN_SINGLE_TOKEN_RE = /^[\w./:@-]{1,48}$/;

const TOOL_SEMANTIC_LABELS: Readonly<Record<string, string>> = {
  read_file: '读取文件',
  view_file: '读取文件',
  run_command: '执行命令',
  edit_file: '编辑文件',
  write_file: '写入文件',
  list_dir: '列出目录',
  grep_search: '搜索代码',
  search_files: '搜索文件',
  search_web: '检索网页',
};

const MAX_SUMMARY_CHARS = 56;

export function looksLikeRawToolOutput(raw: string | undefined | null): boolean {
  if (!raw) return false;
  const trimmed = raw.trim();
  if (!trimmed) return false;
  if (RAW_JSON_OBJECT_RE.test(trimmed) || RAW_JSON_ARRAY_RE.test(trimmed)) return true;
  if (RAW_STDOUT_PREFIX_RE.test(trimmed)) return true;
  const lines = trimmed.split(/\r?\n/);
  if (lines.length >= 3) {
    const first = lines[0]!.trim();
    if (first.length > 64 || !CLEAN_SINGLE_TOKEN_RE.test(first)) return true;
  }
  return false;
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
  const incNameMirrorsSummary = Boolean(incName && incSummary && incName === incSummary);

  let nextName = incName;
  if (prevNameClean && (!incName || incNameMirrorsSummary || !incNameClean)) {
    nextName = prevName;
  } else if (!incNameClean && prevNameClean) {
    nextName = prevName;
  }

  let nextSummary = '';
  if (incSummary) {
    if (looksLikeRawToolOutput(incSummary)) {
      nextSummary = prevSummary && !looksLikeRawToolOutput(prevSummary) ? prevSummary : '';
    } else {
      nextSummary = incSummary;
    }
  } else if (prevSummary && !looksLikeRawToolOutput(prevSummary)) {
    nextSummary = prevSummary;
  }

  return {
    id: incoming.id || prev?.id || 'tool',
    name: nextName,
    status: incoming.status,
    summary: nextSummary,
  };
}

function inferFallbackLabelFromRaw(raw: string): string {
  const trimmed = raw.trim();
  if (/^Showing lines \d+/i.test(trimmed)) return '读取文件';
  if (/^(?:Command exited with code|Exit code:|STDOUT:|STDERR:)/i.test(trimmed)) return '执行命令';
  if (/^diff --git\b/.test(trimmed)) return '查看代码变更';
  return '工具调用';
}

function mapToolDisplayName(name: string): string {
  const trimmed = name.trim();
  const mapped = TOOL_SEMANTIC_LABELS[trimmed.toLowerCase()];
  return mapped ?? trimmed;
}

function clipSingleLine(text: string): string {
  const oneLine = text.replace(/[\r\n]+/g, ' ').trim();
  if (oneLine.length <= MAX_SUMMARY_CHARS) return oneLine;
  return `${oneLine.slice(0, MAX_SUMMARY_CHARS - 1)}…`;
}

export function formatDynamicToolStepTitle(step: {
  name?: string;
  title?: string;
  summary?: string;
}): string {
  const rawName = (step.name ?? '').trim();
  const rawTitle = (step.title ?? '').trim();
  const rawSummary = (step.summary ?? '').trim();

  const cleanName = rawName && !looksLikeRawToolOutput(rawName) ? rawName : '';
  const cleanTitle = rawTitle && !looksLikeRawToolOutput(rawTitle) ? rawTitle : '';
  const cleanSummary =
    rawSummary && !looksLikeRawToolOutput(rawSummary) && !/[\r\n]/.test(rawSummary)
      ? clipSingleLine(rawSummary)
      : '';

  const baseRaw = cleanName || cleanTitle;
  if (baseRaw) {
    const display = mapToolDisplayName(baseRaw);
    if (cleanSummary && cleanSummary !== baseRaw && cleanSummary !== display) {
      return `${display} · ${cleanSummary}`;
    }
    return display;
  }

  if (cleanSummary) {
    return cleanSummary;
  }

  const dirtySample = rawTitle || rawName || rawSummary;
  return dirtySample ? inferFallbackLabelFromRaw(dirtySample) : '执行工具';
}

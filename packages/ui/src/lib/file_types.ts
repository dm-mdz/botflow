/**
 * Single authoritative file extension, MIME type, attachment kind,
 * local preview kind, and explorer category classification module (BF-109).
 * Zero imports from store/ or view/ so every UI layer can consume it cleanly.
 */

export type FileAttachmentKind = 'image' | 'video' | 'audio' | 'file';

export type FilePreviewKind =
  'image' | 'pdf' | 'video' | 'audio' | 'html' | 'markdown' | 'code' | 'text' | 'external';

export type FileExplorerCategory =
  'downloads' | 'documents' | 'images' | 'music' | 'video' | 'code';

export const IMAGE_EXTS: ReadonlySet<string> = new Set([
  'png',
  'jpg',
  'jpeg',
  'webp',
  'gif',
  'bmp',
  'avif',
  'svg',
  'ico',
  'tif',
  'tiff',
  'heic',
]);

export const VIDEO_EXTS: ReadonlySet<string> = new Set([
  'mp4',
  'mov',
  'mkv',
  'webm',
  'avi',
  'm4v',
  'wmv',
  'flv',
  '3gp',
]);

export const AUDIO_EXTS: ReadonlySet<string> = new Set([
  'mp3',
  'wav',
  'ogg',
  'flac',
  'm4a',
  'aac',
  'opus',
  'wma',
  'amr',
]);

export const PDF_EXTS: ReadonlySet<string> = new Set(['pdf']);
export const HTML_EXTS: ReadonlySet<string> = new Set(['html', 'htm']);
export const MARKDOWN_EXTS: ReadonlySet<string> = new Set(['md', 'markdown']);

export const CODE_EXTS: ReadonlySet<string> = new Set([
  'c',
  'h',
  'cpp',
  'hpp',
  'cc',
  'ts',
  'tsx',
  'js',
  'jsx',
  'mjs',
  'cjs',
  'svelte', 'vue', 'dart', 'ets', 'json', 'jsonl', 'ndjson', 'json5', 'yaml', 'yml', 'toml', 'xml',
  'py', 'go', 'rs', 'java', 'kt', 'kts', 'swift', 'm', 'mm', 'rb', 'php', 'lua', 'zig',
  'sh', 'zsh', 'bash', 'ps1', 'bat', 'cmd', 'css', 'scss', 'html', 'htm', 'sql', 'graphql', 'proto',
  'ini', 'cfg', 'conf', 'env', 'plist', 'gradle', 'cmake', 'mk', 'lock', 'diff', 'patch',
]);

export const SPREADSHEET_EXTS: ReadonlySet<string> = new Set(['xlsx', 'xls', 'csv', 'tsv', 'ods']);

export const PRESENTATION_EXTS: ReadonlySet<string> = new Set(['pptx', 'ppt', 'odp', 'key']);

export const TEXT_EXTS: ReadonlySet<string> = new Set(['txt', 'log', 'ini', 'cfg', 'conf', 'csv', 'tsv']);

export const DOC_EXTS: ReadonlySet<string> = new Set([
  'md', 'markdown', 'txt', 'pdf', 'doc', 'docx', 'xls', 'xlsx', 'ppt', 'pptx',
  'csv', 'tsv', 'rtf', 'odt', 'ods', 'odp', 'log',
]);

export const ARCHIVE_EXTS: ReadonlySet<string> = new Set([
  'zip', 'tar', 'gz', 'tgz', 'bz2', 'xz', '7z', 'rar',
]);

export type FileSemanticIcon =
  | 'folder'
  | 'image'
  | 'film'
  | 'music'
  | 'file-spreadsheet'
  | 'presentation'
  | 'file-archive'
  | 'file-code'
  | 'file-text'
  | 'file';

export function resolveFileSemanticIcon(
  mime?: string,
  nameOrPath?: string,
  kindHint?: FileAttachmentKind,
): FileSemanticIcon {
  const lowMime = (mime ?? '').trim().toLowerCase();
  if (lowMime === 'inode/directory') return 'folder';
  const raw = (nameOrPath ?? '').trim();
  const base = raw.split(/[\\/]/).filter(Boolean).pop() ?? raw;
  const dot = base.lastIndexOf('.');
  const ext = dot > 0 ? base.slice(dot + 1).toLowerCase() : '';

  if (kindHint === 'video' || lowMime.startsWith('video/') || VIDEO_EXTS.has(ext)) return 'film';
  if (kindHint === 'audio' || lowMime.startsWith('audio/') || AUDIO_EXTS.has(ext)) return 'music';
  if (kindHint === 'image' || lowMime.startsWith('image/') || IMAGE_EXTS.has(ext)) return 'image';
  if (
    SPREADSHEET_EXTS.has(ext) ||
    lowMime.includes('spreadsheet') ||
    lowMime === 'application/vnd.ms-excel' ||
    lowMime === 'text/csv' ||
    lowMime === 'text/tab-separated-values'
  ) {
    return 'file-spreadsheet';
  }
  if (
    PRESENTATION_EXTS.has(ext) ||
    lowMime.includes('presentation') ||
    lowMime === 'application/vnd.ms-powerpoint'
  ) {
    return 'presentation';
  }
  if (
    ARCHIVE_EXTS.has(ext) ||
    lowMime.includes('zip') ||
    lowMime.includes('tar') ||
    lowMime.includes('gzip') ||
    lowMime.includes('x-7z') ||
    lowMime.includes('vnd.rar') ||
    lowMime.includes('bzip2') ||
    lowMime.includes('x-xz')
  ) {
    return 'file-archive';
  }
  if (
    CODE_EXTS.has(ext) ||
    lowMime.includes('javascript') ||
    lowMime.includes('typescript') ||
    lowMime === 'application/json' ||
    lowMime === 'application/xml' ||
    lowMime === 'text/html' ||
    lowMime === 'text/css' ||
    lowMime === 'application/sql' ||
    lowMime === 'application/x-sh'
  ) {
    return 'file-code';
  }
  if (
    DOC_EXTS.has(ext) ||
    PDF_EXTS.has(ext) ||
    MARKDOWN_EXTS.has(ext) ||
    TEXT_EXTS.has(ext) ||
    lowMime === 'application/pdf' ||
    lowMime.includes('wordprocessingml') ||
    lowMime === 'application/msword' ||
    lowMime.includes('presentation') ||
    lowMime === 'application/vnd.ms-powerpoint' ||
    lowMime === 'text/markdown' ||
    lowMime === 'text/plain'
  ) {
    return 'file-text';
  }
  return 'file';
}

export const MIME_BY_EXT: Readonly<Record<string, string>> = {
  png: 'image/png',
  jpg: 'image/jpeg',
  jpeg: 'image/jpeg',
  webp: 'image/webp',
  gif: 'image/gif',
  bmp: 'image/bmp',
  avif: 'image/avif',
  svg: 'image/svg+xml',
  ico: 'image/x-icon',
  tif: 'image/tiff',
  tiff: 'image/tiff',
  heic: 'image/heic',
  mp4: 'video/mp4',
  mov: 'video/quicktime',
  mkv: 'video/x-matroska',
  webm: 'video/webm',
  avi: 'video/x-msvideo',
  m4v: 'video/x-m4v',
  wmv: 'video/x-ms-wmv',
  flv: 'video/x-flv',
  '3gp': 'video/3gpp',
  mp3: 'audio/mpeg',
  wav: 'audio/wav',
  ogg: 'audio/ogg',
  flac: 'audio/flac',
  m4a: 'audio/mp4',
  aac: 'audio/aac',
  opus: 'audio/opus',
  wma: 'audio/x-ms-wma',
  amr: 'audio/amr',
  pdf: 'application/pdf',
  html: 'text/html',
  htm: 'text/html',
  md: 'text/markdown',
  markdown: 'text/markdown',
  json: 'application/json',
  txt: 'text/plain',
  log: 'text/plain',
  csv: 'text/csv',
  xml: 'application/xml',
  yaml: 'text/yaml',
  yml: 'text/yaml',
  toml: 'application/toml',
  css: 'text/css',
  scss: 'text/x-scss',
  js: 'text/javascript',
  mjs: 'text/javascript',
  cjs: 'text/javascript',
  ts: 'text/typescript',
  tsx: 'text/typescript',
  jsx: 'text/javascript',
  dart: 'text/x-dart',
  py: 'text/x-python',
  go: 'text/x-go',
  rs: 'text/x-rust',
  java: 'text/x-java-source',
  c: 'text/x-c',
  h: 'text/x-c',
  cpp: 'text/x-c++',
  hpp: 'text/x-c++',
  cc: 'text/x-c++',
  sh: 'application/x-sh',
  sql: 'application/sql',
  zip: 'application/zip',
  tar: 'application/x-tar',
  gz: 'application/gzip',
  '7z': 'application/x-7z-compressed',
  rar: 'application/vnd.rar',
  doc: 'application/msword',
  docx: 'application/vnd.openxmlformats-officedocument.wordprocessingml.document',
  xls: 'application/vnd.ms-excel',
  xlsx: 'application/vnd.openxmlformats-officedocument.spreadsheetml.sheet',
  ppt: 'application/vnd.ms-powerpoint',
  pptx: 'application/vnd.openxmlformats-officedocument.presentationml.presentation',
  rtf: 'application/rtf',
  odt: 'application/vnd.oasis.opendocument.text',
  ods: 'application/vnd.oasis.opendocument.spreadsheet',
  odp: 'application/vnd.oasis.opendocument.presentation',
};

const KNOWN_LOCAL_EXTS: ReadonlySet<string> = new Set([
  ...IMAGE_EXTS,
  ...VIDEO_EXTS,
  ...AUDIO_EXTS,
  ...PDF_EXTS,
  ...HTML_EXTS,
  ...MARKDOWN_EXTS,
  ...CODE_EXTS,
  ...TEXT_EXTS,
  ...DOC_EXTS,
  ...ARCHIVE_EXTS,
]);

export function extractFileExtLower(pathOrName: string): string {
  const leaf = pathOrName.split(/[\\/]/).pop() ?? pathOrName;
  const dot = leaf.lastIndexOf('.');
  if (dot <= 0 || dot === leaf.length - 1) return '';
  return leaf.slice(dot + 1).toLowerCase();
}

export function inferMimeFromPath(pathOrName: string): string {
  const ext = extractFileExtLower(pathOrName);
  if (!ext) return 'application/octet-stream';
  return MIME_BY_EXT[ext] ?? 'application/octet-stream';
}

export function resolveEffectiveMimeType(mimeType: string | undefined, pathOrName: string): string {
  const clean = (mimeType ?? '').trim().toLowerCase();
  if (clean && clean !== 'application/octet-stream') return clean;
  return inferMimeFromPath(pathOrName);
}

export function isImageFilePath(pathOrName: string): boolean {
  return IMAGE_EXTS.has(extractFileExtLower(pathOrName));
}

export function isKnownLocalFileExt(pathOrName: string): boolean {
  return KNOWN_LOCAL_EXTS.has(extractFileExtLower(pathOrName));
}

export function classifyAttachmentKind(
  mimeType: string | undefined,
  pathOrName = '',
  rawKind?: unknown,
): FileAttachmentKind {
  if (rawKind === 'image' || rawKind === 'video' || rawKind === 'audio') {
    return rawKind;
  }
  const mime = resolveEffectiveMimeType(mimeType, pathOrName);
  if (mime.startsWith('image/')) return 'image';
  if (mime.startsWith('video/')) return 'video';
  if (mime.startsWith('audio/')) return 'audio';
  const ext = extractFileExtLower(pathOrName);
  if (ext) {
    if (IMAGE_EXTS.has(ext)) return 'image';
    if (VIDEO_EXTS.has(ext)) return 'video';
    if (AUDIO_EXTS.has(ext)) return 'audio';
  }
  return 'file';
}

export function classifyLocalPreviewKind(pathOrName: string): FilePreviewKind {
  const ext = extractFileExtLower(pathOrName);
  if (!ext) return 'external';
  if (IMAGE_EXTS.has(ext)) return 'image';
  if (PDF_EXTS.has(ext)) return 'pdf';
  if (VIDEO_EXTS.has(ext)) return 'video';
  if (AUDIO_EXTS.has(ext)) return 'audio';
  if (HTML_EXTS.has(ext)) return 'html';
  if (MARKDOWN_EXTS.has(ext)) return 'markdown';
  if (TEXT_EXTS.has(ext)) return 'text';
  if (CODE_EXTS.has(ext)) return 'code';
  return 'external';
}

export function classifyExplorerCategory(
  mimeType: string | undefined,
  pathOrName: string,
): FileExplorerCategory {
  const ext = extractFileExtLower(pathOrName);
  const mime = resolveEffectiveMimeType(mimeType, pathOrName);
  if (IMAGE_EXTS.has(ext) || mime.startsWith('image/')) return 'images';
  if (VIDEO_EXTS.has(ext) || mime.startsWith('video/')) return 'video';
  if (AUDIO_EXTS.has(ext) || mime.startsWith('audio/')) return 'music';
  if (DOC_EXTS.has(ext) || mime === 'application/pdf' || mime === 'text/markdown') {
    return 'documents';
  }
  if (CODE_EXTS.has(ext) || mime === 'application/json') return 'code';
  return 'downloads';
}

export type FileCardTone = 'pdf' | 'html' | 'md' | 'zip' | 'excel' | 'word' | 'ppt' | 'code' | 'file';
export interface FileCardMeta { readonly tone: FileCardTone; readonly extBadge: string; readonly label: string; readonly glyph?: 'PDF' | '</>' | 'MD'; }

export function isArchiveFile(pathOrName: string, mimeType?: string): boolean {
  const ext = extractFileExtLower(pathOrName);
  if (ext && ARCHIVE_EXTS.has(ext)) return true;
  const low = (mimeType ?? '').trim().toLowerCase();
  return low.includes('zip') || low.includes('tar') || low.includes('gzip') || low.includes('x-7z') || low.includes('vnd.rar');
}

export function resolveFileCardMeta(name: string, mimeType = ''): FileCardMeta {
  const ext = extractFileExtLower(name);
  const low = mimeType.trim().toLowerCase();
  if (low === 'application/pdf' || ext === 'pdf') return { tone: 'pdf', extBadge: 'PDF', label: 'PDF', glyph: 'PDF' };
  if (low === 'text/html' || HTML_EXTS.has(ext)) return { tone: 'html', extBadge: 'HTML', label: 'HTML', glyph: '</>' };
  if (low === 'text/markdown' || MARKDOWN_EXTS.has(ext)) return { tone: 'md', extBadge: 'MD', label: 'MD', glyph: 'MD' };
  if (isArchiveFile(name, low)) return { tone: 'zip', extBadge: (ext || 'zip').toUpperCase(), label: (ext || 'zip').toUpperCase() };
  if (low.includes('spreadsheet') || low === 'application/vnd.ms-excel' || SPREADSHEET_EXTS.has(ext)) return { tone: 'excel', extBadge: (ext || 'xls').toUpperCase(), label: ext === 'csv' ? 'CSV' : 'Excel' };
  if (low.includes('presentation') || low === 'application/vnd.ms-powerpoint' || PRESENTATION_EXTS.has(ext)) return { tone: 'ppt', extBadge: (ext || 'ppt').toUpperCase(), label: 'PPT' };
  if (low.includes('wordprocessingml') || low === 'application/msword' || ext === 'doc' || ext === 'docx') return { tone: 'word', extBadge: (ext || 'doc').toUpperCase(), label: 'Word' };
  if (CODE_EXTS.has(ext) || low === 'application/json') return { tone: 'code', extBadge: (ext || 'code').toUpperCase(), label: (ext || 'CODE').toUpperCase() };
  return { tone: 'file', extBadge: ext ? ext.toUpperCase() : 'FILE', label: '文件' };
}

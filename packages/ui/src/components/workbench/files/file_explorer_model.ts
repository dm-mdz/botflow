import { classifyExplorerCategory, resolveFileSemanticIcon } from '../../../lib/file_types';
import { t } from '../../../lib/i18n/index.svelte';
import { hostBridge } from '../../../app/host_platform_adapter';
import { prefsStore, type FileViewMode } from '../../../bindings/prefs.svelte';
import type { IconName } from '../../common';
import {
  classifyLocalFile,
  isCoreFilePreviewUrl,
  isPreviewableImagePath,
  resolveAttachmentLocalPath,
} from '../../common';
import {
  basename,
  classifyPreviewKind,
  fileExt,
  resolvePreviewUrl,
  type AttachItem,
} from './file_attach_helpers';

export type FileCategoryId =
  | 'home'
  | 'downloads'
  | 'documents'
  | 'images'
  | 'music'
  | 'video'
  | 'code';

export type ExplorerViewMode =
  | 'xl-icons'
  | 'lg-icons'
  | 'md-icons'
  | 'sm-icons'
  | 'list'
  | 'details'
  | 'tiles';

export type ExplorerSortKey = 'name' | 'date' | 'type' | 'size';
export type ExplorerSortDir = 'asc' | 'desc';

export interface ExplorerPrefs {
  viewMode: ExplorerViewMode;
  sortKey: ExplorerSortKey;
  sortDir: ExplorerSortDir;
  navCollapsed: boolean;
}

export interface FileCategoryMeta {
  id: FileCategoryId;
  label: string;
  shortLabel: string;
  icon: IconName;
}

export interface FolderSummary extends FileCategoryMeta {
  count: number;
  totalBytes: number;
}

export const DEFAULT_EXPLORER_PREFS: ExplorerPrefs = {
  viewMode: 'details',
  sortKey: 'date',
  sortDir: 'desc',
  navCollapsed: false,
};

let sessionSortKey: ExplorerSortKey = DEFAULT_EXPLORER_PREFS.sortKey;
let sessionSortDir: ExplorerSortDir = DEFAULT_EXPLORER_PREFS.sortDir;
let sessionNavCollapsed = DEFAULT_EXPLORER_PREFS.navCollapsed;

function mapPrefToExplorerMode(mode: FileViewMode): ExplorerViewMode {
  switch (mode) {
    case 'gallery':
      return 'xl-icons';
    case 'grid':
      return 'lg-icons';
    case 'icons':
      return 'md-icons';
    case 'compact':
      return 'sm-icons';
    case 'columns':
      return 'tiles';
    case 'timeline':
      return 'details';
    default:
      return 'details';
  }
}

function mapExplorerToPrefMode(mode: ExplorerViewMode): FileViewMode {
  switch (mode) {
    case 'xl-icons':
      return 'gallery';
    case 'lg-icons':
      return 'grid';
    case 'md-icons':
      return 'icons';
    case 'sm-icons':
      return 'compact';
    case 'tiles':
      return 'columns';
    case 'list':
      return 'list';
    default:
      return 'timeline';
  }
}

export const FILE_CATEGORIES: readonly FileCategoryMeta[] = [
  { id: 'home', label: '主页', shortLabel: '全部分类', icon: 'home' },
  { id: 'downloads', label: '下载 / 附件', shortLabel: '下载', icon: 'download' },
  { id: 'documents', label: '文档', shortLabel: '文档', icon: 'file-text' },
  { id: 'images', label: '图片', shortLabel: '图片', icon: 'image' },
  { id: 'music', label: '音乐', shortLabel: '音乐', icon: 'music' },
  { id: 'video', label: '视频', shortLabel: '视频', icon: 'film' },
  { id: 'code', label: '代码与配置', shortLabel: '代码', icon: 'file-code' },
] as const;

export const FOLDER_CATEGORIES: readonly FileCategoryMeta[] = FILE_CATEGORIES.filter(
  (c) => c.id !== 'home',
);

export const VIEW_MODE_OPTIONS: ReadonlyArray<{
  id: ExplorerViewMode;
  label: string;
  icon: IconName;
}> = [
  { id: 'xl-icons', label: '超大图标', icon: 'grid-xl' },
  { id: 'lg-icons', label: '大图标', icon: 'grid-lg' },
  { id: 'md-icons', label: '中图标', icon: 'grid-md' },
  { id: 'sm-icons', label: '小图标', icon: 'grid-sm' },
  { id: 'list', label: '列表', icon: 'list' },
  { id: 'details', label: '详细信息', icon: 'kanban' },
  { id: 'tiles', label: '平铺', icon: 'columns' },
] as const;

export const SORT_KEY_OPTIONS: ReadonlyArray<{ id: ExplorerSortKey; label: string }> = [
  { id: 'name', label: '名称' },
  { id: 'date', label: '修改日期' },
  { id: 'type', label: '类型' },
  { id: 'size', label: '大小' },
] as const;

export const SORT_DIR_OPTIONS: ReadonlyArray<{ id: ExplorerSortDir; label: string }> = [
  { id: 'asc', label: '递增' },
  { id: 'desc', label: '递减' },
] as const;

export function classifyFileCategory(item: AttachItem): Exclude<FileCategoryId, 'home'> {
  return classifyExplorerCategory(item.mime_type, item.file_path);
}

export function isAttachmentDownloadPath(filePath: string): boolean {
  const norm = filePath.replace(/\\/g, '/').toLowerCase();
  return norm.includes('/.botflow/attachments/') || norm.startsWith('.botflow/attachments/');
}

export function matchesFileCategory(item: AttachItem, cat: FileCategoryId): boolean {
  if (cat === 'home') return true;
  const primary = classifyFileCategory(item);
  if (primary === cat) return true;
  return cat === 'downloads' && isAttachmentDownloadPath(item.file_path);
}

export function buildFolderSummaries(items: readonly AttachItem[]): FolderSummary[] {
  return FOLDER_CATEGORIES.map((meta) => {
    let count = 0;
    let totalBytes = 0;
    for (const item of items) {
      if (matchesFileCategory(item, meta.id)) {
        count += 1;
        totalBytes += Math.max(0, item.size_bytes || 0);
      }
    }
    return { ...meta, count, totalBytes };
  });
}

export function fileIconForItem(item: AttachItem): IconName {
  return resolveFileSemanticIcon(item.mime_type, item.file_path);
}

export function fileTypeLabel(item: AttachItem): string {
  const ext = fileExt(item.file_path);
  const cat = classifyFileCategory(item);
  if (cat === 'images') return `${ext} ${t('图片')}`;
  if (cat === 'video') return `${ext} ${t('视频')}`;
  if (cat === 'music') return `${ext} ${t('音频')}`;
  if (cat === 'documents') return `${ext} ${t('文档')}`;
  if (cat === 'code') return `${ext} ${t('代码')}`;
  return ext === 'FILE' ? t('文件') : `${ext} ${t('文件')}`;
}

export function formatExplorerDate(ms: number): string {
  if (!Number.isFinite(ms) || ms <= 0) return '—';
  const d = new Date(ms);
  const y = d.getFullYear();
  const m = String(d.getMonth() + 1).padStart(2, '0');
  const day = String(d.getDate()).padStart(2, '0');
  const hh = String(d.getHours()).padStart(2, '0');
  const mm = String(d.getMinutes()).padStart(2, '0');
  return `${y}/${m}/${day} ${hh}:${mm}`;
}

export interface BotFilterOption {
  id: string;
  label: string;
  count: number;
}

export function buildBotFilterOptions(
  items: readonly AttachItem[],
  projBots: ReadonlyArray<{ id: number; name: string }>,
): BotFilterOption[] {
  const counts = new Map<string, number>();
  let sharedCount = 0;
  for (const item of items) {
    const bid = typeof item.bot_id === 'number' && Number.isFinite(item.bot_id) ? item.bot_id : 0;
    if (bid > 0) {
      const k = String(bid);
      counts.set(k, (counts.get(k) ?? 0) + 1);
    } else {
      sharedCount += 1;
    }
  }
  const seen = new Set<string>();
  const opts: BotFilterOption[] = [{ id: 'all', label: '全部 Bot', count: items.length }];
  for (const bot of projBots) {
    const k = String(bot.id);
    seen.add(k);
    opts.push({ id: k, label: bot.name, count: counts.get(k) ?? 0 });
  }
  for (const [bid, cnt] of counts.entries()) {
    if (!seen.has(bid)) opts.push({ id: bid, label: `Bot #${bid}`, count: cnt });
  }
  if (sharedCount > 0 && opts.length > 1) {
    opts.push({ id: 'shared', label: '项目共享', count: sharedCount });
  }
  return opts;
}

export function matchesBotFilter(item: AttachItem, botFilter: string | undefined): boolean {
  if (!botFilter || botFilter === 'all') return true;
  const bid = typeof item.bot_id === 'number' && Number.isFinite(item.bot_id) ? item.bot_id : 0;
  if (botFilter === 'shared') return bid <= 0;
  return String(bid) === botFilter;
}

export function filterAndSortFiles(
  items: readonly AttachItem[],
  opts: {
    category: FileCategoryId;
    query: string;
    sortKey: ExplorerSortKey;
    sortDir: ExplorerSortDir;
    botFilter?: string;
    ownerNameOf?: (item: AttachItem) => string;
  },
): AttachItem[] {
  const q = opts.query.trim().toLowerCase();
  const filtered = items.filter((item) => {
    if (!matchesBotFilter(item, opts.botFilter)) return false;
    if (!matchesFileCategory(item, opts.category)) return false;
    if (!q) return true;
    const name = basename(item.file_path).toLowerCase();
    const path = item.file_path.toLowerCase();
    const type = fileTypeLabel(item).toLowerCase();
    const owner = opts.ownerNameOf ? opts.ownerNameOf(item).toLowerCase() : '';
    return name.includes(q) || path.includes(q) || type.includes(q) || owner.includes(q);
  });

  const dir = opts.sortDir === 'asc' ? 1 : -1;
  return filtered.sort((a, b) => {
    let cmp = 0;
    if (opts.sortKey === 'name') {
      cmp = basename(a.file_path).localeCompare(basename(b.file_path), 'zh-Hans-CN', {
        numeric: true,
        sensitivity: 'base',
      });
    } else if (opts.sortKey === 'date') {
      cmp = (a.created_ms || 0) - (b.created_ms || 0);
    } else if (opts.sortKey === 'type') {
      cmp = fileTypeLabel(a).localeCompare(fileTypeLabel(b), 'zh-Hans-CN');
    } else {
      cmp = (a.size_bytes || 0) - (b.size_bytes || 0);
    }
    if (cmp !== 0) return cmp * dir;
    return (b.id - a.id) * dir;
  });
}

export function isImageThumbCandidate(item: AttachItem): boolean {
  const kind = classifyPreviewKind(item.mime_type, item.file_path);
  if (kind === 'video') return false;
  return kind === 'image' || isPreviewableImagePath(item.file_path);
}

export function buildCoreThumbUrl(rawUrl: string, width = 320): string {
  const trimmed = rawUrl.trim();
  if (!trimmed) return '';
  const resolved = resolvePreviewUrl(hostBridge.apiBaseUrl, trimmed);
  try {
    const parsed = new URL(resolved);
    parsed.searchParams.set('thumb', '1');
    parsed.searchParams.set('w', String(width));
    return parsed.toString();
  } catch {
    const sep = resolved.includes('?') ? '&' : '?';
    return `${resolved}${sep}thumb=1&w=${width}`;
  }
}

export function resolveFileThumbnailUrl(item: AttachItem, _workdir?: string | null): string | null {
  if (!isImageThumbCandidate(item)) return null;
  if (isCoreFilePreviewUrl(item.file_path)) {
    return buildCoreThumbUrl(item.file_path, 320);
  }
  return null;
}

export interface ThumbCacheEntry {
  url: string;
  isBlob: boolean;
  retryable403?: boolean;
}

export function revokeThumbEntry(entry?: { url: string; isBlob: boolean }): void {
  if (entry?.isBlob && typeof URL !== 'undefined' && typeof URL.revokeObjectURL === 'function') {
    URL.revokeObjectURL(entry.url);
  }
}

export async function fetchThumbObjectUrl(thumbUrl: string): Promise<ThumbCacheEntry | null> {
  if (
    typeof fetch !== 'function' ||
    typeof URL === 'undefined' ||
    typeof URL.createObjectURL !== 'function'
  ) {
    return { url: thumbUrl, isBlob: false };
  }
  const resp = await fetch(thumbUrl);
  if (!resp.ok) {
    return resp.status === 403 ? { url: '', isBlob: false, retryable403: true } : null;
  }
  if (typeof resp.blob !== 'function') {
    return { url: thumbUrl, isBlob: false };
  }
  const blob = await resp.blob();
  return { url: URL.createObjectURL(blob), isBlob: true };
}

export function loadExplorerPrefs(): ExplorerPrefs {
  return {
    viewMode: mapPrefToExplorerMode(prefsStore.fileViewMode),
    sortKey: sessionSortKey,
    sortDir: sessionSortDir,
    navCollapsed: sessionNavCollapsed,
  };
}

export function saveExplorerPrefs(prefs: ExplorerPrefs): void {
  prefsStore.set('fileViewMode', mapExplorerToPrefMode(prefs.viewMode));
  sessionSortKey = prefs.sortKey;
  sessionSortDir = prefs.sortDir;
  sessionNavCollapsed = prefs.navCollapsed;
}

import { callFilesRpc } from '../../../bindings/actions/files_rpc_actions';
import { hostBridge } from '../../../app/host_platform_adapter';
import { mediaPreviewStore } from '../../../bindings/media_preview.svelte';
import { routerStore } from '../../../bindings/router.svelte';
import {
  buildMediaPreviewTarget,
  isCrossDeviceOrAmbiguousOrigin,
  resolveAttachmentLocalPath,
  routeLocalFileClick,
  type MediaPreviewContext,
} from '../../common';
import type { AttachItem } from './file_attach_helpers';
import type {
  ExplorerPrefs,
  ExplorerSortDir,
  ExplorerSortKey,
  ExplorerViewMode,
  FileCategoryId,
  FolderSummary,
} from './file_explorer_model';

export const QUICK_FILE_VIEWS = [
  ['details', '详细信息', 'kanban'],
  ['lg-icons', '大图标', 'blocks'],
] as const;

export interface FilesPaneProps {
  projId?: number | null;
  paneVisible?: boolean;
  onPickFile?: () => Promise<string | null>;
}

export function openFileSmart(item: AttachItem, workdir?: string | null): void {
  const ctx: MediaPreviewContext = {
    ...(item.proj_id > 0 ? { projId: item.proj_id } : {}),
    ...(item.conv_id && item.conv_id > 0 ? { convId: item.conv_id } : {}),
    ...(item.bot_id && item.bot_id > 0 ? { botId: item.bot_id } : {}),
    ...(item.id > 0 ? { attachId: item.id } : {}),
    ...(item.sha256 ? { sha256: item.sha256 } : {}),
    ...(item.deviceId ? { deviceId: item.deviceId } : {}),
    ...(item.mime_type ? { mimeType: item.mime_type } : {}),
  };
  if (routeLocalFileClick(item.file_path, workdir, ctx)) return;
  const abs = resolveAttachmentLocalPath(item.file_path, workdir) ?? item.file_path;
  if (isCrossDeviceOrAmbiguousOrigin(abs, ctx)) {
    mediaPreviewStore.openWorkbenchFile(buildMediaPreviewTarget(abs, ctx));
    routerStore.openWorkbenchTab('preview');
    return;
  }
  void hostBridge.openPathSafe(abs);
}

export interface FilesExplorerToolbarProps {
  activeCategory: FileCategoryId;
  searchQuery: string;
  prefs: ExplorerPrefs;
  workdirLabel: string;
  loading: boolean;
  cleaning: boolean;
  selectedCount: number;
  allSelected: boolean;
  hasItems: boolean;
  confirmClearOpen: boolean;
  addOpen: boolean;
  filePathInput: string;
  canPickFile: boolean;
  onNavigateCategory: (cat: FileCategoryId) => void;
  onRefresh: () => void;
  onSearchChange: (q: string) => void;
  onUpdatePrefs: (patch: Partial<ExplorerPrefs>) => void;
  onToggleAddOpen: () => void;
  onInputPath: (val: string) => void;
  onPickFile: () => void;
  onSubmitAdd: (ev: SubmitEvent) => void;
  onToggleSelectAll: () => void;
  onDeleteSelected: () => void;
  onRequestCleanupCache: () => void;
  onConfirmCleanupCache: () => void;
  onCancelCleanupCache: () => void;
}

export interface FilesExplorerViewProps {
  projId?: number;
  items: readonly AttachItem[];
  folders: readonly FolderSummary[];
  showFolders: boolean;
  viewMode: ExplorerViewMode;
  sortKey: ExplorerSortKey;
  sortDir: ExplorerSortDir;
  selectedIds: ReadonlySet<number>;
  workdir: string | null;
  loading: boolean;
  resolveOwnerName?: (item: AttachItem) => string;
  onOpenFolder: (cat: FileCategoryId) => void;
  onSelectFile: (item: AttachItem, ev?: MouseEvent) => void;
  onToggleCheck?: (item: AttachItem) => void;
  onMarqueeSelect?: (ids: number[], additive: boolean) => void;
  onOpenFile: (item: AttachItem) => void;
  onDeleteSelected?: () => void;
  onPreviewToken: (item: AttachItem) => void;
  onHeaderSort: (key: ExplorerSortKey) => void;
}

export interface MarqueeBox {
  left: number;
  top: number;
  width: number;
  height: number;
}

export function startMarqueeDrag(
  container: HTMLElement,
  startEv: PointerEvent,
  onBox: (box: MarqueeBox | null) => void,
  onSelectIds: (ids: number[], additive: boolean) => void,
): void {
  if (startEv.button !== 0) return;
  const target = startEv.target as HTMLElement | null;
  if (target?.closest('button, input, [data-file-id]')) return;
  startEv.preventDefault();
  window.getSelection?.()?.removeAllRanges();
  const additive = Boolean(startEv.ctrlKey || startEv.metaKey || startEv.shiftKey);
  const startX = startEv.clientX;
  const startY = startEv.clientY;
  let moved = false;

  const computeHitIds = (x1: number, y1: number, x2: number, y2: number): number[] => {
    const [left, right] = [Math.min(x1, x2), Math.max(x1, x2)];
    const [top, bottom] = [Math.min(y1, y2), Math.max(y1, y2)];
    const hits: number[] = [];
    for (const node of container.querySelectorAll<HTMLElement>('[data-file-id]')) {
      const r = node.getBoundingClientRect();
      if (r.right >= left && r.left <= right && r.bottom >= top && r.top <= bottom) {
        const id = Number.parseInt(node.dataset.fileId ?? '', 10);
        if (Number.isFinite(id)) hits.push(id);
      }
    }
    return hits;
  };

  const onMove = (ev: PointerEvent): void => {
    if (!moved && Math.hypot(ev.clientX - startX, ev.clientY - startY) < 5) return;
    moved = true;
    const cRect = container.getBoundingClientRect();
    const [x1, y1] = [Math.min(startX, ev.clientX), Math.min(startY, ev.clientY)];
    const [x2, y2] = [Math.max(startX, ev.clientX), Math.max(startY, ev.clientY)];
    onBox({
      left: x1 - cRect.left + container.scrollLeft,
      top: y1 - cRect.top + container.scrollTop,
      width: x2 - x1,
      height: y2 - y1,
    });
    onSelectIds(computeHitIds(startX, startY, ev.clientX, ev.clientY), additive);
  };

  const onUp = (): void => {
    window.removeEventListener('pointermove', onMove);
    window.removeEventListener('pointerup', onUp);
    window.removeEventListener('pointercancel', onUp);
    onBox(null);
    if (!moved && !additive) onSelectIds([], false);
  };

  window.addEventListener('pointermove', onMove);
  window.addEventListener('pointerup', onUp);
  window.addEventListener('pointercancel', onUp);
}

export function isSelectAllShortcut(ev: KeyboardEvent): boolean {
  const tag = (ev.target as HTMLElement | null)?.tagName;
  return (
    (ev.ctrlKey || ev.metaKey) &&
    ev.key.toLowerCase() === 'a' &&
    tag !== 'INPUT' &&
    tag !== 'TEXTAREA'
  );
}

export function computeNextSelection(
  visibleIds: readonly number[],
  current: readonly number[],
  anchorId: number | null,
  clickedId: number,
  opts: { multi?: boolean; range?: boolean } = {},
): { ids: number[]; anchorId: number } {
  if (opts.range && anchorId !== null) {
    const startIdx = visibleIds.indexOf(anchorId);
    const endIdx = visibleIds.indexOf(clickedId);
    if (startIdx >= 0 && endIdx >= 0) {
      const [lo, hi] = startIdx <= endIdx ? [startIdx, endIdx] : [endIdx, startIdx];
      const rangeSlice = visibleIds.slice(lo, hi + 1);
      const merged = opts.multi ? Array.from(new Set([...current, ...rangeSlice])) : rangeSlice;
      return { ids: merged, anchorId };
    }
  }
  if (opts.multi) {
    const exists = current.includes(clickedId);
    const next = exists ? current.filter((id) => id !== clickedId) : [...current, clickedId];
    return { ids: next, anchorId: clickedId };
  }
  return { ids: [clickedId], anchorId: clickedId };
}

export function summarizeSelectedItems(
  visibleItems: readonly AttachItem[],
  selectedIds: readonly number[],
): { ids: number[]; count: number; totalBytes: number } {
  if (selectedIds.length === 0) return { ids: [], count: 0, totalBytes: 0 };
  const set = new Set(selectedIds);
  const ids: number[] = [];
  let totalBytes = 0;
  for (const it of visibleItems) {
    if (set.has(it.id)) {
      ids.push(it.id);
      totalBytes += it.size_bytes || 0;
    }
  }
  return { ids, count: ids.length, totalBytes };
}

export function formatCleanupFeedback(
  removed: number,
  freed: number,
  isClearAll: boolean,
  fmtBytes: (n: number) => string,
): string {
  if (removed === 0) {
    return isClearAll ? '当前没有可清理的附件缓存' : '未找到可清理的资料记录';
  }
  return freed > 0
    ? `已清理 ${removed} 项缓存附件，释放 ${fmtBytes(freed)}`
    : `已从资料空间移除 ${removed} 项记录（项目原文件未删除）`;
}

export async function listAttachItems(
  projId: number,
  dedupe: (items: readonly AttachItem[]) => AttachItem[],
): Promise<AttachItem[]> {
  try {
    const res = await callFilesRpc<{ items?: Record<string, unknown>[] }>(
      'tool.file.attach.list',
      projId > 0 ? { proj_id: projId } : {},
    );
    if (!Array.isArray(res?.items)) return [];
    const normalized: AttachItem[] = res.items.map((raw, idx) => {
      const sha = typeof raw.sha256 === 'string' && raw.sha256.trim() ? raw.sha256.trim() : undefined;
      const devRaw = raw.device_id ?? raw.origin_device_id ?? raw.deviceId;
      const deviceId = typeof devRaw === 'string' && devRaw.trim() ? devRaw.trim() : undefined;
      return {
        id: Number(raw.id ?? idx + 1),
        proj_id: Number(raw.proj_id ?? raw.projId ?? projId),
        bot_id: raw.bot_id !== undefined ? Number(raw.bot_id) : raw.botId !== undefined ? Number(raw.botId) : undefined,
        conv_id: raw.conv_id !== undefined ? Number(raw.conv_id) : undefined,
        file_path: String(raw.file_path ?? raw.name ?? ''),
        mime_type: String(raw.mime_type ?? raw.mime ?? 'application/octet-stream'),
        size_bytes: Number(raw.size_bytes ?? raw.sizeBytes ?? 0),
        created_ms: Number(raw.created_ms ?? raw.createdAtMs ?? 0),
        ...(sha ? { sha256: sha } : {}),
        ...(deviceId ? { deviceId } : {}),
      };
    });
    return dedupe(normalized.filter((x) => Boolean(x.file_path)));
  } catch {
    return [];
  }
}

export async function addAttachItem(
  projId: number,
  filePath: string,
  mimeType: string,
  workDir?: string,
): Promise<void> {
  await callFilesRpc('tool.file.attach.add', {
    proj_id: projId,
    work_dir: workDir ?? '',
    file_path: filePath,
    mime_type: mimeType,
    size_bytes: 0,
  });
}

export async function executeAttachCleanup(
  params: Record<string, unknown>,
  workdir: string | undefined,
  isClearAll: boolean,
  fmtBytes: (n: number) => string,
): Promise<string> {
  const res = await callFilesRpc<{ removed_count?: number; removed?: number; freed_bytes?: number }>(
    'tool.attachment.cleanup',
    workdir ? { ...params, workspace_dir: workdir } : params,
  );
  return formatCleanupFeedback(
    res?.removed_count ?? res?.removed ?? 0,
    res?.freed_bytes ?? 0,
    isClearAll,
    fmtBytes,
  );
}

import { fetchBotLibraryListRpc } from '../../../bindings/actions/chat_rpc_actions';
import { callFilesRpc } from '../../../bindings/actions/files_rpc_actions';
import { mediaPreviewStore } from '../../../bindings/media_preview.svelte';
import { routerStore } from '../../../bindings/router.svelte';
import { workspaceStore } from '../../../bindings/workspace.svelte';
import { fileToBase64 } from '../../chat';
import {
  buildMediaPreviewTarget, isCrossDeviceOrAmbiguousOrigin, resolveAttachmentLocalPath, routeLocalFileClick,
  toCoreImageOriginalUrl, toCoreImageThumbUrl, toSafeLocalMediaPreviewUrl, type MediaPreviewContext,
} from '../../common';
import * as fh from '../files/file_attach_helpers';

export interface LibraryAttachItem extends fh.AttachItem {
  previewUrl?: string; thumbUrl?: string; isLocal?: boolean; canInlinePreview?: boolean;
}
export interface LibraryArtifact {
  id: string; raw: LibraryAttachItem; title: string; mime: string; kind: 'media' | 'file';
  previewKind: fh.PreviewKind; bucket: 'week' | 'earlier'; timeLabel: string; ext: string;
  previewUrl?: string; thumbUrl?: string; isLocal?: boolean; canInlinePreview?: boolean;
}
export const LIBRARY_FILTER_PILLS: ReadonlyArray<{ key: 'all' | 'media' | 'file'; label: string }> = [
  { key: 'all', label: '全部' }, { key: 'media', label: '媒体' }, { key: 'file', label: '文件' },
];
export const resolveLibraryWorkdir = (item: LibraryArtifact | null, activeWorkdir?: string, fallbackWorkdir?: string): string | undefined =>
  activeWorkdir || (item?.raw.proj_id ? workspaceStore.getProject(item.raw.proj_id)?.workspacePath : undefined) || fallbackWorkdir;
export const resolveLibraryAbsPath = (item: LibraryArtifact | null, workdir?: string): string | null =>
  item ? resolveAttachmentLocalPath(item.raw.file_path, workdir) : null;
const buildCtx = (item: LibraryArtifact): MediaPreviewContext => ({
  ...(item.raw.proj_id > 0 ? { projId: item.raw.proj_id } : {}),
  ...(item.raw.conv_id && item.raw.conv_id > 0 ? { convId: item.raw.conv_id } : {}),
  ...(item.raw.bot_id && item.raw.bot_id > 0 ? { botId: item.raw.bot_id } : {}),
  ...(item.raw.id > 0 ? { attachId: item.raw.id } : {}),
  ...(item.raw.sha256 ? { sha256: item.raw.sha256 } : {}), ...(item.raw.deviceId ? { deviceId: item.raw.deviceId } : {}),
  ...(item.mime ? { mimeType: item.mime } : {}),
});
export function openLibraryLightbox(item: LibraryArtifact | null, previewUrl: string | null, absPath: string | null): void {
  if (!item || !previewUrl || item.previewKind !== 'image') return;
  mediaPreviewStore.openLightbox({
    path: absPath ?? item.raw.file_path, name: item.title, kind: 'image',
    url: toCoreImageThumbUrl(previewUrl, 640), originalUrl: toCoreImageOriginalUrl(previewUrl), ...buildCtx(item),
  });
}
export function triggerLibraryPreviewClick(opts: {
  item: LibraryArtifact; activeItem: LibraryArtifact | null; activePreviewUrl: string | null;
  activeAbsPath: string | null; workdir: string | undefined; onRequestToken: () => void;
}): void {
  if (opts.item.previewKind === 'image' && opts.activePreviewUrl && opts.activeItem?.id === opts.item.id) {
    openLibraryLightbox(opts.activeItem, opts.activePreviewUrl, opts.activeAbsPath);
    return;
  }
  const p = opts.activeItem?.id === opts.item.id ? (opts.activeAbsPath ?? opts.item.raw.file_path) : opts.item.raw.file_path;
  const ctx = buildCtx(opts.item);
  if (routeLocalFileClick(p, opts.workdir, ctx)) return;
  if (isCrossDeviceOrAmbiguousOrigin(p, ctx)) {
    mediaPreviewStore.openWorkbenchFile(buildMediaPreviewTarget(p, ctx));
    routerStore.openWorkbenchTab('preview');
    return;
  }
  opts.onRequestToken();
}
export function resolveLibraryPreviewUrl(
  item: LibraryArtifact | null, previews: Record<string, fh.PreviewTokenInfo>, httpBase: string,
  absPath: string | null, previewErr: string | null,
): string | null {
  if (!item) return null;
  const direct = previews[item.id]?.url || item.previewUrl || item.raw.previewUrl;
  if (direct) return fh.resolvePreviewUrl(httpBase, direct);
  return item.previewKind === 'image' && absPath && previewErr ? toSafeLocalMediaPreviewUrl(absPath) : null;
}
export const filterLibraryItemsByBot = (rawItems: readonly LibraryAttachItem[], botId?: number | null): LibraryAttachItem[] =>
  typeof botId === 'number' && botId > 0 ? rawItems.filter((i) => !(typeof i.bot_id === 'number' && i.bot_id > 0) || i.bot_id === botId) : [...rawItems];
export const resolveLibraryOwnerLabel = (item: LibraryArtifact | null, bots: ReadonlyArray<{ id: number; name: string }>): string =>
  item ? fh.resolveAttachOwnerName(item.raw, bots) || '项目共享' : '项目共享';

function mapRawItem(r: Record<string, unknown>, idx: number, wireProj: number): LibraryAttachItem {
  const str = (v: unknown) => (typeof v === 'string' && v.trim() ? v.trim() : undefined);
  const sha = str(r?.sha256);
  const deviceId = str(r?.source_device_id ?? r?.device_id ?? r?.origin_device_id ?? r?.deviceId);
  const previewUrl = str(r?.preview_url);
  const thumbUrl = str(r?.thumb_url);
  return {
    id: Number(r?.attach_id ?? r?.id ?? idx + 1) || 0, proj_id: Number(r?.proj_id ?? r?.projId ?? wireProj) || 0,
    bot_id: r?.bot_id !== undefined ? Number(r.bot_id) : r?.botId !== undefined ? Number(r.botId) : undefined,
    conv_id: r?.conv_id !== undefined ? Number(r.conv_id) : undefined,
    file_path: String(r?.file_path ?? r?.filePath ?? r?.name ?? ''), mime_type: String(r?.mime_type ?? r?.mime ?? 'application/octet-stream'),
    size_bytes: Number(r?.size_bytes ?? r?.sizeBytes ?? 0) || 0, created_ms: Number(r?.created_ms ?? r?.createdAtMs ?? 0) || 0,
    ...(sha ? { sha256: sha } : {}), ...(deviceId ? { deviceId } : {}),
    ...(previewUrl ? { previewUrl } : {}), ...(thumbUrl ? { thumbUrl } : {}),
    ...(typeof r?.is_local === 'boolean' ? { isLocal: r.is_local } : {}),
    ...(typeof r?.can_inline_preview === 'boolean' ? { canInlinePreview: r.can_inline_preview } : {}),
  };
}
/** Consumes 5941 `bot.library.list` first (BF-ARCH-19 facade); falls back to `tool.file.attach.list` for legacy mocks. */
export async function fetchLibraryItems(projId: number | null, botId?: number | null): Promise<LibraryAttachItem[]> {
  const [wireProj, wireBot] = [typeof projId === 'number' && projId > 0 ? projId : 0, typeof botId === 'number' && botId > 0 ? botId : 0];
  const params = { ...(wireProj > 0 ? { proj_id: wireProj } : {}), ...(wireBot > 0 ? { bot_id: wireBot } : {}) };
  const libRes = await fetchBotLibraryListRpc({ ...params, category: 'all' }).catch(() => null);
  const rawArr = Array.isArray(libRes?.items) ? libRes.items : ((await callFilesRpc<{ items?: Record<string, unknown>[] }>('tool.file.attach.list', params))?.items ?? []);
  return filterLibraryItemsByBot(rawArr.map((r, i) => mapRawItem(r, i, wireProj)).filter((item) => Boolean(item.file_path)), botId);
}
export function buildPreviewTokenParams(item: LibraryArtifact, projId: number, workdir: string | undefined): Record<string, unknown> {
  const resolvedPath = resolveAttachmentLocalPath(item.raw.file_path, workdir);
  if (!resolvedPath && !item.raw.sha256) throw new Error('附件路径无效或越界，已拒绝预览');
  return {
    ...(item.raw.id > 0 ? { attach_id: item.raw.id } : {}), ...(item.raw.proj_id || projId ? { proj_id: item.raw.proj_id || projId } : {}),
    ...(item.raw.conv_id && item.raw.conv_id > 0 ? { conv_id: item.raw.conv_id } : {}), ...(item.raw.bot_id && item.raw.bot_id > 0 ? { bot_id: item.raw.bot_id } : {}),
    ...(item.raw.sha256 ? { sha256: item.raw.sha256 } : {}), ...(item.raw.deviceId ? { device_id: item.raw.deviceId } : {}),
    ...(resolvedPath ? { file_path: resolvedPath } : {}), mime_type: item.mime, max_uses: 6, ttl_ms: 120000,
  };
}
export async function issueLibraryPreviewToken(item: LibraryArtifact, projId: number | null, workdir: string | undefined): Promise<fh.PreviewTokenInfo | null> {
  const res = await callFilesRpc<{ token?: string; url?: string; max_uses?: number }>('tool.file.preview_token', buildPreviewTokenParams(item, projId ?? 0, workdir));
  const url = res?.url || (res?.token ? `/file/${encodeURIComponent(res.token)}` : '');
  return url ? { token: res?.token ?? '', url, max_uses: res?.max_uses ?? 6 } : null;
}
export async function importLibraryFile(projId: number | null, file: File, botId?: number | null): Promise<void> {
  const [wireProj, wireBot] = [typeof projId === 'number' && projId > 0 ? projId : 0, typeof botId === 'number' && botId > 0 ? botId : 0];
  const workDir = wireProj > 0 ? (workspaceStore.getProject(wireProj)?.workspacePath ?? '') : '';
  const mime = file.type || fh.resolveEffectiveMime(undefined, file.name);
  const saved = await callFilesRpc<{ path?: string }>('tool.attachment.save', {
    proj_id: wireProj, conv_id: 0, work_dir: workDir, file_name: file.name, mime_type: mime, size_bytes: file.size, content_b64: await fileToBase64(file),
  });
  if (wireProj > 0) {
    const savedPath = saved.path ?? file.name;
    await callFilesRpc('tool.file.attach.add', {
      proj_id: wireProj, ...(wireBot > 0 ? { bot_id: wireBot } : {}),
      work_dir: fh.resolvePreviewRootDir(savedPath, workDir) || workDir, file_path: savedPath, mime_type: mime, size_bytes: file.size,
    });
  }
}
export const groupLibrarySections = (filtered: readonly LibraryArtifact[]) => [
  { heading: '本周', list: filtered.filter((i) => i.bucket === 'week') }, { heading: '更早', list: filtered.filter((i) => i.bucket === 'earlier') },
];

const RAW_LIB_CODE_RE = /\b(?:DM|BF)_[A-Z0-9_]+\b|\b(?:ENOENT|EACCES|EPERM)\b/g;
const NOT_FOUND_LIB_RE = /\b(?:DM_NOT_FOUND|ENOENT|NOT_FOUND|FILE_NOT_FOUND)\b|not\s+found|no\s+such\s+file/i;
const PERM_LIB_RE = /\b(?:DM_PERM|EACCES|EPERM)\b|permission\s+denied/i;
const TIMEOUT_LIB_RE = /\b(?:RPC_TIMEOUT|ETIMEDOUT)\b|timeout|超时/i;

export function isNotFoundLibraryError(err: unknown): boolean {
  const code = typeof err === 'object' && err !== null && 'code' in err ? Number((err as { code?: unknown }).code) : 0;
  if (code === -100003 || code === -5 || code === -404 || code === 404) return true;
  const name = typeof err === 'object' && err !== null && 'errorName' in err ? String((err as { errorName?: unknown }).errorName ?? '') : '';
  const msg = err instanceof Error ? err.message : String(err ?? '');
  return NOT_FOUND_LIB_RE.test(`${name} ${msg}`);
}

export function formatLibraryError(err: unknown, fallback: string, en = false): string {
  if (isNotFoundLibraryError(err)) return en ? 'File not found on host (it may have been moved or deleted).' : '文件不存在或已被移动，暂无法预览';
  const raw = err instanceof Error ? err.message : String(err ?? '');
  if (PERM_LIB_RE.test(raw)) return en ? 'Permission denied to access this file.' : '无权访问该文件';
  if (TIMEOUT_LIB_RE.test(raw)) return en ? 'Request timed out, please retry.' : '请求超时，请稍后重试';
  const cleaned = raw.replace(RAW_LIB_CODE_RE, '').replace(/^[:\s-]+|[:\s-]+$/g, '').trim();
  return cleaned || fallback;
}
export function buildLibraryArtifacts(rawItems: readonly LibraryAttachItem[]): LibraryArtifact[] {
  const byPath = new Map<string, LibraryAttachItem>();
  for (const raw of rawItems) {
    const key = raw.file_path.replace(/\\/g, '/').replace(/\/+/g, '/').trim().toLowerCase() || String(raw.id);
    const prev = byPath.get(key);
    if (!prev || raw.created_ms > prev.created_ms || (raw.created_ms === prev.created_ms && raw.id > prev.id)) byPath.set(key, raw);
  }
  return Array.from(byPath.values()).sort((a, b) => b.created_ms - a.created_ms || b.id - a.id).map((raw) => ({
    id: String(raw.id), raw, title: fh.basename(raw.file_path), mime: fh.resolveEffectiveMime(raw.mime_type, raw.file_path),
    kind: fh.classifyAttachKind(raw.mime_type, raw.file_path), previewKind: fh.classifyPreviewKind(raw.mime_type, raw.file_path),
    bucket: fh.classifyTimeBucket(raw.created_ms), timeLabel: fh.formatAttachTime(raw.created_ms), ext: fh.fileExt(raw.file_path),
    ...(raw.previewUrl ? { previewUrl: raw.previewUrl } : {}), ...(raw.thumbUrl ? { thumbUrl: raw.thumbUrl } : {}),
    ...(raw.isLocal !== undefined ? { isLocal: raw.isLocal } : {}), ...(raw.canInlinePreview !== undefined ? { canInlinePreview: raw.canInlinePreview } : {}),
  }));
}

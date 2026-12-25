import { rpcClient } from '../../rpc/client';
import { mediaPreviewStore } from '../../stores/media_preview.svelte';
import { routerStore } from '../../stores/router.svelte';
import { workspaceStore } from '../../stores/workspace.svelte';
import { fileToBase64 } from '../chat/attachment-uploader';
import {
  buildMediaPreviewTarget,
  isCrossDeviceOrAmbiguousOrigin,
  resolveAttachmentLocalPath,
  routeLocalFileClick,
  toCoreImageOriginalUrl,
  toCoreImageThumbUrl,
  toSafeLocalMediaPreviewUrl,
  type MediaPreviewContext,
} from '../common/local-media';
import {
  basename,
  classifyAttachKind,
  classifyPreviewKind,
  classifyTimeBucket,
  fileExt,
  formatAttachTime,
  resolveAttachOwnerName,
  resolveEffectiveMime,
  resolvePreviewRootDir,
  resolvePreviewUrl,
  type AttachItem,
  type PreviewKind,
  type PreviewTokenInfo,
} from '../files/file-attach-helpers';

export interface LibraryArtifact {
  id: string;
  raw: AttachItem;
  title: string;
  mime: string;
  kind: 'media' | 'file';
  previewKind: PreviewKind;
  bucket: 'week' | 'earlier';
  timeLabel: string;
  ext: string;
}

export const LIBRARY_FILTER_PILLS: ReadonlyArray<{
  key: 'all' | 'media' | 'file';
  label: string;
}> = [
  { key: 'all', label: '全部' },
  { key: 'media', label: '媒体' },
  { key: 'file', label: '文件' },
];

export function resolveLibraryWorkdir(
  item: LibraryArtifact | null,
  activeWorkdir: string | undefined,
  fallbackWorkdir: string | undefined,
): string | undefined {
  return (
    activeWorkdir ||
    (item?.raw.proj_id ? workspaceStore.getProject(item.raw.proj_id)?.workspacePath : undefined) ||
    fallbackWorkdir
  );
}

export function resolveLibraryAbsPath(
  item: LibraryArtifact | null,
  workdir: string | undefined,
): string | null {
  return item ? resolveAttachmentLocalPath(item.raw.file_path, workdir) : null;
}

function buildLibraryPreviewContext(item: LibraryArtifact): MediaPreviewContext {
  return {
    ...(item.raw.proj_id > 0 ? { projId: item.raw.proj_id } : {}),
    ...(item.raw.conv_id && item.raw.conv_id > 0 ? { convId: item.raw.conv_id } : {}),
    ...(item.raw.bot_id && item.raw.bot_id > 0 ? { botId: item.raw.bot_id } : {}),
    ...(item.raw.id > 0 ? { attachId: item.raw.id } : {}),
    ...(item.raw.sha256 ? { sha256: item.raw.sha256 } : {}),
    ...(item.raw.deviceId ? { deviceId: item.raw.deviceId } : {}),
    ...(item.mime ? { mimeType: item.mime } : {}),
  };
}

export function openLibraryLightbox(
  item: LibraryArtifact | null,
  previewUrl: string | null,
  absPath: string | null,
): void {
  if (!item || !previewUrl || item.previewKind !== 'image') return;
  mediaPreviewStore.openLightbox({
    path: absPath ?? item.raw.file_path,
    name: item.title,
    kind: 'image',
    url: toCoreImageThumbUrl(previewUrl, 640),
    originalUrl: toCoreImageOriginalUrl(previewUrl),
    ...buildLibraryPreviewContext(item),
  });
}

export function triggerLibraryPreviewClick(opts: {
  item: LibraryArtifact;
  activeItem: LibraryArtifact | null;
  activePreviewUrl: string | null;
  activeAbsPath: string | null;
  workdir: string | undefined;
  onRequestToken: () => void;
}): void {
  if (
    opts.item.previewKind === 'image' &&
    opts.activePreviewUrl &&
    opts.activeItem?.id === opts.item.id
  ) {
    openLibraryLightbox(opts.activeItem, opts.activePreviewUrl, opts.activeAbsPath);
    return;
  }
  const p =
    opts.activeItem?.id === opts.item.id
      ? (opts.activeAbsPath ?? opts.item.raw.file_path)
      : opts.item.raw.file_path;
  const ctx = buildLibraryPreviewContext(opts.item);
  if (routeLocalFileClick(p, opts.workdir, ctx)) return;
  if (isCrossDeviceOrAmbiguousOrigin(p, ctx)) {
    mediaPreviewStore.openWorkbenchFile(buildMediaPreviewTarget(p, ctx));
    routerStore.openWorkbenchTab('preview');
    return;
  }
  opts.onRequestToken();
}

export function resolveLibraryPreviewUrl(
  item: LibraryArtifact | null,
  previews: Record<string, PreviewTokenInfo>,
  httpBase: string,
  absPath: string | null,
  previewErr: string | null,
): string | null {
  if (!item) return null;
  if (previews[item.id]?.url) return resolvePreviewUrl(httpBase, previews[item.id]!.url);
  if (item.previewKind === 'image' && absPath && previewErr) return toSafeLocalMediaPreviewUrl(absPath);
  return null;
}

export function filterLibraryItemsByBot(
  rawItems: readonly AttachItem[],
  botId?: number | null,
): AttachItem[] {
  const wireBotId = typeof botId === 'number' && botId > 0 ? botId : 0;
  if (wireBotId <= 0) return [...rawItems];
  return rawItems.filter((item) => {
    const ownerId =
      typeof item.bot_id === 'number' && Number.isFinite(item.bot_id) ? item.bot_id : 0;
    return ownerId <= 0 || ownerId === wireBotId;
  });
}

export function resolveLibraryOwnerLabel(
  item: LibraryArtifact | null,
  bots: ReadonlyArray<{ id: number; name: string }>,
): string {
  if (!item) return '项目共享';
  return resolveAttachOwnerName(item.raw, bots) || '项目共享';
}

export async function fetchLibraryItems(
  projId: number | null,
  botId?: number | null,
): Promise<AttachItem[]> {
  const wireProj = typeof projId === 'number' && projId > 0 ? projId : 0;
  const wireBot = typeof botId === 'number' && botId > 0 ? botId : 0;
  const params: Record<string, unknown> = {
    ...(wireProj > 0 ? { proj_id: wireProj } : {}),
    ...(wireBot > 0 ? { bot_id: wireBot } : {}),
  };
  const res = await rpcClient.call<{ items?: Record<string, unknown>[] }>('tool.file.attach.list', params);
  const rawList: AttachItem[] = (Array.isArray(res?.items) ? res.items : [])
    .map((r, idx) => {
      const sha = typeof r?.sha256 === 'string' && r.sha256.trim() ? r.sha256.trim() : undefined;
      const devRaw = r?.device_id ?? r?.origin_device_id ?? r?.deviceId;
      const deviceId = typeof devRaw === 'string' && devRaw.trim() ? devRaw.trim() : undefined;
      return {
        id: Number(r?.id ?? idx + 1) || 0,
        proj_id: Number(r?.proj_id ?? r?.projId ?? wireProj) || 0,
        bot_id:
          r?.bot_id !== undefined
            ? Number(r.bot_id)
            : r?.botId !== undefined
              ? Number(r.botId)
              : undefined,
        conv_id: r?.conv_id !== undefined ? Number(r.conv_id) : undefined,
        file_path: String(r?.file_path ?? r?.filePath ?? r?.name ?? ''),
        mime_type: String(r?.mime_type ?? r?.mime ?? 'application/octet-stream'),
        size_bytes: Number(r?.size_bytes ?? r?.sizeBytes ?? 0) || 0,
        created_ms: Number(r?.created_ms ?? r?.createdAtMs ?? 0) || 0,
        ...(sha ? { sha256: sha } : {}),
        ...(deviceId ? { deviceId } : {}),
      };
    })
    .filter((item) => Boolean(item.file_path));
  return filterLibraryItemsByBot(rawList, botId);
}

export function buildPreviewTokenParams(
  item: LibraryArtifact,
  projId: number,
  workdir: string | undefined,
): Record<string, unknown> {
  const resolvedPath = resolveAttachmentLocalPath(item.raw.file_path, workdir);
  if (!resolvedPath && !item.raw.sha256) {
    throw new Error('附件路径无效或越界，已拒绝预览');
  }
  return {
    ...(item.raw.id > 0 ? { attach_id: item.raw.id } : {}),
    ...(item.raw.proj_id || projId ? { proj_id: item.raw.proj_id || projId } : {}),
    ...(item.raw.conv_id && item.raw.conv_id > 0 ? { conv_id: item.raw.conv_id } : {}),
    ...(item.raw.bot_id && item.raw.bot_id > 0 ? { bot_id: item.raw.bot_id } : {}),
    ...(item.raw.sha256 ? { sha256: item.raw.sha256 } : {}),
    ...(item.raw.deviceId ? { device_id: item.raw.deviceId } : {}),
    ...(resolvedPath ? { file_path: resolvedPath } : {}),
    mime_type: item.mime,
    max_uses: 6,
    ttl_ms: 120000,
  };
}

export async function issueLibraryPreviewToken(
  item: LibraryArtifact,
  projId: number | null,
  workdir: string | undefined,
): Promise<PreviewTokenInfo | null> {
  const res = await rpcClient.call<{ token?: string; url?: string; max_uses?: number }>(
    'tool.file.preview_token',
    buildPreviewTokenParams(item, projId ?? 0, workdir),
  );
  const url = res?.url || (res?.token ? `/file/${encodeURIComponent(res.token)}` : '');
  if (!url) return null;
  return {
    token: res?.token ?? '',
    url,
    max_uses: res?.max_uses ?? 6,
  };
}

export async function importLibraryFile(
  projId: number | null,
  file: File,
  botId?: number | null,
): Promise<void> {
  const wireProj = typeof projId === 'number' && projId > 0 ? projId : 0;
  const wireBot = typeof botId === 'number' && botId > 0 ? botId : 0;
  const workDir = wireProj > 0 ? (workspaceStore.getProject(wireProj)?.workspacePath ?? '') : '';
  const dataBase64 = await fileToBase64(file);
  const mime = file.type || resolveEffectiveMime(undefined, file.name);
  const saved = await rpcClient.call<{ path?: string }>('tool.attachment.save', {
    proj_id: wireProj,
    conv_id: 0,
    work_dir: workDir,
    file_name: file.name,
    mime_type: mime,
    size_bytes: file.size,
    content_b64: dataBase64,
  });
  if (wireProj > 0) {
    const savedPath = saved.path ?? file.name;
    const effectiveWorkDir = resolvePreviewRootDir(savedPath, workDir) || workDir;
    await rpcClient.call('tool.file.attach.add', {
      proj_id: wireProj,
      ...(wireBot > 0 ? { bot_id: wireBot } : {}),
      work_dir: effectiveWorkDir,
      file_path: savedPath,
      mime_type: mime,
      size_bytes: file.size,
    });
  }
}

export function groupLibrarySections(filtered: readonly LibraryArtifact[]): Array<{
  heading: string;
  list: LibraryArtifact[];
}> {
  return [
    { heading: '本周', list: filtered.filter((i) => i.bucket === 'week') },
    { heading: '更早', list: filtered.filter((i) => i.bucket === 'earlier') },
  ];
}

export function buildLibraryArtifacts(rawItems: readonly AttachItem[]): LibraryArtifact[] {
  const byPath = new Map<string, AttachItem>();
  for (const raw of rawItems) {
    const key =
      raw.file_path.replace(/\\/g, '/').replace(/\/+/g, '/').trim().toLowerCase() || String(raw.id);
    const prev = byPath.get(key);
    if (
      !prev ||
      raw.created_ms > prev.created_ms ||
      (raw.created_ms === prev.created_ms && raw.id > prev.id)
    ) {
      byPath.set(key, raw);
    }
  }
  return Array.from(byPath.values())
    .sort((a, b) => b.created_ms - a.created_ms || b.id - a.id)
    .map((raw) => ({
      id: String(raw.id),
      raw,
      title: basename(raw.file_path),
      mime: resolveEffectiveMime(raw.mime_type, raw.file_path),
      kind: classifyAttachKind(raw.mime_type, raw.file_path),
      previewKind: classifyPreviewKind(raw.mime_type, raw.file_path),
      bucket: classifyTimeBucket(raw.created_ms),
      timeLabel: formatAttachTime(raw.created_ms),
      ext: fileExt(raw.file_path),
    }));
}

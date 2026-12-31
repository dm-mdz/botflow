import {
  classifyAttachmentKind,
  inferMimeFromPath,
  resolveEffectiveMimeType,
} from '../../../lib/file_types';
import { callFilesRpc } from '../../../bindings/actions/files_rpc_actions';
import { hostBridge } from '../../../app/host_platform_adapter';
import { resolveAttachmentLocalPath } from '../../common';

export interface AttachItem {
  id: number;
  proj_id: number;
  bot_id?: number;
  conv_id?: number;
  file_path: string;
  mime_type: string;
  size_bytes: number;
  created_ms: number;
  sha256?: string;
  deviceId?: string;
}

export function resolveAttachOwnerName(
  item: Pick<AttachItem, 'bot_id'>,
  bots: ReadonlyArray<{ id: number; name: string }>,
): string {
  const bid = typeof item.bot_id === 'number' && Number.isFinite(item.bot_id) ? item.bot_id : 0;
  if (bid <= 0) return '';
  return bots.find((b) => b.id === bid)?.name ?? `Bot #${bid}`;
}

export interface PreviewTokenInfo {
  token: string;
  url: string;
  max_uses: number;
}

export type PreviewKind = 'image' | 'video' | 'audio' | 'other';

const WEEK_MS = 7 * 86_400_000;

export function basename(filePath: string): string {
  return filePath.split(/[\\/]/).pop() || filePath;
}

export function normalizeAttachPathKey(filePath: string): string {
  return filePath.replace(/\\/g, '/').replace(/\/+/g, '/').trim().toLowerCase();
}

export function deduplicateAttachItems(rawItems: readonly AttachItem[]): AttachItem[] {
  const byPath = new Map<string, AttachItem>();
  for (const raw of rawItems) {
    const key = normalizeAttachPathKey(raw.file_path) || String(raw.id);
    const prev = byPath.get(key);
    if (
      !prev ||
      raw.created_ms > prev.created_ms ||
      (raw.created_ms === prev.created_ms && raw.id > prev.id)
    ) {
      byPath.set(key, raw);
    }
  }
  return Array.from(byPath.values()).sort((a, b) => b.created_ms - a.created_ms || b.id - a.id);
}

export function parentDir(filePath: string): string {
  const trimmed = filePath.replace(/[\\/]+$/, '');
  const idx = Math.max(trimmed.lastIndexOf('/'), trimmed.lastIndexOf('\\'));
  if (idx < 0) return '.';
  if (idx === 0) return '/';
  const dir = trimmed.slice(0, idx);
  return /^[a-zA-Z]:$/.test(dir) ? `${dir}\\` : dir;
}

export function resolvePreviewRootDir(filePath: string, projectWorkdir?: string | null): string {
  const resolved = resolveAttachmentLocalPath(filePath, projectWorkdir) ?? filePath;
  const wd = (projectWorkdir ?? '').trim();
  if (wd) {
    const normWd = wd.replace(/\\/g, '/').replace(/\/+$/, '').toLowerCase();
    const normFile = resolved.replace(/\\/g, '/').toLowerCase();
    if (normFile.startsWith(`${normWd}/`)) {
      return wd;
    }
  }
  return parentDir(resolved);
}

export function fileExt(filePath: string): string {
  const name = basename(filePath);
  const dot = name.lastIndexOf('.');
  if (dot <= 0 || dot === name.length - 1) return 'FILE';
  return name.slice(dot + 1).toUpperCase();
}

export function inferMime(filePath: string): string {
  return inferMimeFromPath(filePath);
}

export function resolveEffectiveMime(mimeType: string | undefined, filePath: string): string {
  return resolveEffectiveMimeType(mimeType, filePath);
}

export function classifyPreviewKind(mimeType: string | undefined, filePath: string): PreviewKind {
  const kind = classifyAttachmentKind(mimeType, filePath);
  return kind === 'file' ? 'other' : kind;
}

export function classifyAttachKind(
  mimeType: string | undefined,
  filePath: string,
): 'media' | 'file' {
  return classifyPreviewKind(mimeType, filePath) === 'other' ? 'file' : 'media';
}

export function classifyTimeBucket(createdMs: number, nowMs = Date.now()): 'week' | 'earlier' {
  if (!Number.isFinite(createdMs) || createdMs <= 0) return 'earlier';
  return nowMs - createdMs <= WEEK_MS ? 'week' : 'earlier';
}

export function formatAttachTime(createdMs: number, nowMs = Date.now()): string {
  if (!Number.isFinite(createdMs) || createdMs <= 0) return '未知时间';
  const d = new Date(createdMs);
  const diff = Math.max(0, nowMs - createdMs);
  const hh = d.getHours().toString().padStart(2, '0');
  const mm = d.getMinutes().toString().padStart(2, '0');
  if (diff < 60_000) return '刚刚';
  const nowDate = new Date(nowMs);
  const isSameDay =
    d.getFullYear() === nowDate.getFullYear() &&
    d.getMonth() === nowDate.getMonth() &&
    d.getDate() === nowDate.getDate();
  if (isSameDay) return `今天 ${hh}:${mm}`;
  const days = Math.floor(diff / 86_400_000);
  if (days <= 1) return `昨天 ${hh}:${mm}`;
  if (days < 7) return `${days} 天前`;
  const mon = (d.getMonth() + 1).toString().padStart(2, '0');
  const day = d.getDate().toString().padStart(2, '0');
  return `${mon}-${day}`;
}

export function resolvePreviewUrl(httpBase: string, relUrl: string): string {
  if (/^https?:\/\//i.test(relUrl)) return relUrl;
  const base = httpBase.trim().replace(/\/+$/, '');
  const path = relUrl.startsWith('/') ? relUrl : `/${relUrl}`;
  return base ? `${base}${path}` : path;
}

export async function openPreviewLink(fullUrl: string): Promise<void> {
  try {
    const res = await hostBridge.openPathSafe(fullUrl);
    if (res.ok) return;
  } catch (err) {
    // Fallback to browser window.open when HostBridge is unavailable.
    void err;
  }
  if (typeof window !== 'undefined' && typeof window.open === 'function') {
    window.open(fullUrl, '_blank', 'noopener,noreferrer');
  }
}

export function canPickNativeAttachFile(customPicker?: () => Promise<string | null>): boolean {
  if (customPicker) return true;
  return typeof window !== 'undefined' && typeof window.bfHost?.openFileDialog === 'function';
}

export async function pickAttachFilePath(
  customPicker?: () => Promise<string | null>,
): Promise<string | null> {
  if (customPicker) return customPicker();
  const paths = await hostBridge.openFileDialog({ multiple: false });
  return paths[0] ?? null;
}

export async function issueAttachPreviewToken(
  item: AttachItem,
  fallbackProjId: number,
  workdir?: string | null,
): Promise<PreviewTokenInfo | null> {
  const resolvedPath = resolveAttachmentLocalPath(item.file_path, workdir) ?? item.file_path;
  const res = await callFilesRpc<{ token?: string; url?: string; max_uses?: number }>(
    'tool.file.preview_token',
    {
      ...(item.id > 0 ? { attach_id: item.id } : {}),
      ...(item.proj_id || fallbackProjId ? { proj_id: item.proj_id || fallbackProjId } : {}),
      ...(item.conv_id && item.conv_id > 0 ? { conv_id: item.conv_id } : {}),
      ...(item.bot_id && item.bot_id > 0 ? { bot_id: item.bot_id } : {}),
      ...(item.sha256 ? { sha256: item.sha256 } : {}),
      ...(item.deviceId ? { device_id: item.deviceId } : {}),
      ...(resolvedPath ? { file_path: resolvedPath } : {}),
      mime_type: resolveEffectiveMime(item.mime_type, resolvedPath),
      ttl_ms: 120000,
      max_uses: 6,
    },
  );
  const url = res?.url || (res?.token ? `/file/${encodeURIComponent(res.token)}` : '');
  if (!url) return null;
  return {
    token: res?.token ?? '',
    url,
    max_uses: res?.max_uses ?? 6,
  };
}

import { rpcClient } from '../rpc/client';
import { getCoreEndpoints } from '../rpc/host_bridge';
import {
  isCoreFilePreviewUrl,
  toCoreImageOriginalUrl,
  toCoreImageThumbUrl,
} from '@botflow/core/state/files';

export { isCoreFilePreviewUrl, toCoreImageOriginalUrl, toCoreImageThumbUrl };

export interface FileAttachmentItem {
  id: number;
  projId: number;
  botId?: number;
  filePath?: string;
  name: string;
  category: 'image' | 'audio' | 'doc' | 'code' | 'other';
  mime: string;
  sizeBytes: number;
  sha256: string;
  createdAtMs: number;
}

function inferCategory(mime: string, name: string): FileAttachmentItem['category'] {
  if (mime.startsWith('image/')) return 'image';
  if (mime.startsWith('audio/')) return 'audio';
  if (/\.(ts|tsx|js|jsx|svelte|c|h|cpp|py|go|rs|json|sh|sql)$/i.test(name)) return 'code';
  if (/\.(md|txt|pdf|doc|docx|csv|html)$/i.test(name) || mime.startsWith('text/')) return 'doc';
  return 'other';
}

function basenameOfPath(filePath: string): string {
  const parts = filePath.replace(/\\/g, '/').split('/').filter(Boolean);
  return parts[parts.length - 1] ?? filePath;
}

export function normalizeAttachment(raw: Record<string, unknown>, fallbackProjId = 0): FileAttachmentItem {
  const filePath = String(raw.file_path ?? raw.filePath ?? '').trim();
  const explicitName = String(raw.name ?? '').trim();
  const name = explicitName || (filePath ? basenameOfPath(filePath) : '');
  const mime = String(raw.mime_type ?? raw.mime ?? 'application/octet-stream').trim() || 'application/octet-stream';
  const botRaw = raw.bot_id ?? raw.botId;
  const botNum = botRaw !== undefined && botRaw !== null ? Number(botRaw) : Number.NaN;
  const rawCat = typeof raw.category === 'string' ? raw.category.trim() : '';
  const category: FileAttachmentItem['category'] =
    rawCat === 'image' || rawCat === 'audio' || rawCat === 'doc' || rawCat === 'code' || rawCat === 'other'
      ? rawCat
      : inferCategory(mime, name || filePath);
  const rawProjId = Number(raw.proj_id ?? raw.projId ?? 0);
  const projId = Number.isFinite(rawProjId) && rawProjId > 0 ? rawProjId : Number(fallbackProjId) || 0;
  return {
    id: Number(raw.id ?? 0) || 0, projId,
    ...(Number.isFinite(botNum) && botNum > 0 ? { botId: botNum } : {}),
    ...(filePath ? { filePath } : {}),
    name, category, mime,
    sizeBytes: Number(raw.size_bytes ?? raw.sizeBytes ?? 0) || 0,
    sha256: String(raw.sha256 ?? ''),
    createdAtMs: Number(raw.created_ms ?? raw.createdAtMs ?? 0) || 0,
  };
}

function resolveCorePreviewHref(rawUrlOrToken: { url?: string; token?: string }): string {
  const rawUrl = typeof rawUrlOrToken.url === 'string' ? rawUrlOrToken.url.trim() : '';
  const token = typeof rawUrlOrToken.token === 'string' ? rawUrlOrToken.token.trim() : '';
  const rel = rawUrl || (token ? `/file/${encodeURIComponent(token)}` : '');
  if (!rel) return '';
  if (/^https?:\/\//i.test(rel)) return rel;
  const base = getCoreEndpoints().apiBaseUrl.trim().replace(/\/+$/, '');
  const normPath = rel.startsWith('/') ? rel : `/${rel}`;
  return base ? `${base}${normPath}` : normPath;
}

class FilesStore {
  items = $state<FileAttachmentItem[]>([]);
  retentionDays = $state<number>(30);
  selectedIds = $state<number[]>([]);
  private previewTokens = new Map<number, string>();
  private refreshSeq = 0;

  get categoryCounts(): Record<string, number> {
    const counts: Record<string, number> = { all: this.items.length, image: 0, audio: 0, doc: 0, code: 0, other: 0 };
    for (const item of this.items) {
      counts[item.category] = (counts[item.category] ?? 0) + 1;
    }
    return counts;
  }

  forProject(projId: number, botId?: number): FileAttachmentItem[] {
    return this.items.filter((i) => i.projId === projId && (botId === undefined || i.botId === botId));
  }

  toggleSelect(id: number): void {
    if (this.selectedIds.includes(id)) {
      this.selectedIds = this.selectedIds.filter((x) => x !== id);
    } else {
      this.selectedIds = [...this.selectedIds, id];
    }
  }

  selectAll(ids: number[]): void {
    this.selectedIds = [...ids];
  }

  clearSelection(): void {
    this.selectedIds = [];
  }

  async refresh(projId: number): Promise<void> {
    if (!Number.isFinite(projId) || projId <= 0) return;
    const seq = ++this.refreshSeq;
    const [listRes, polRes] = await Promise.all([
      rpcClient.call<{ items?: Record<string, unknown>[] }>('tool.file.attach.list', { proj_id: projId }),
      rpcClient
        .call<{ retention_days?: number; days?: number }>('tool.attachment.policy_get', { proj_id: projId })
        .catch(() => null),
    ]);
    if (seq !== this.refreshSeq) return;
    const rawItems = Array.isArray(listRes?.items) ? listRes.items : [];
    const nextItems = rawItems.map((entry) => normalizeAttachment(entry ?? {}, projId));
    const nextIds = new Set(nextItems.map((item) => item.id));
    const otherProjectItems = this.items.filter(
      (item) => item.projId !== projId && !nextIds.has(item.id),
    );
    this.items = [...nextItems, ...otherProjectItems];
    if (this.selectedIds.length > 0) {
      const liveIds = new Set(this.items.map((item) => item.id));
      this.selectedIds = this.selectedIds.filter((id) => liveIds.has(id));
    }
    const daysVal = polRes?.retention_days ?? polRes?.days;
    if (typeof daysVal === 'number' && Number.isFinite(daysVal)) {
      this.retentionDays = Math.min(3650, Math.max(0, Math.round(daysVal)));
    }
  }

  async addAttachment(input: { projId: number; botId?: number; workDir?: string; filePath: string; name: string; mime: string; sizeBytes: number }): Promise<FileAttachmentItem> {
    const res = await rpcClient.call<{ id?: number }>('tool.file.attach.add', {
      proj_id: input.projId, bot_id: input.botId ?? 0, conv_id: 0, work_dir: input.workDir ?? '',
      file_path: input.filePath, mime_type: input.mime || 'application/octet-stream', storage_mode: 'ref',
    });
    const item: FileAttachmentItem = {
      id: Number(res.id ?? Date.now()), projId: input.projId, botId: input.botId, filePath: input.filePath,
      name: input.name, category: inferCategory(input.mime, input.name), mime: input.mime || 'application/octet-stream',
      sizeBytes: input.sizeBytes, sha256: '', createdAtMs: Date.now(),
    };
    this.items = [item, ...this.items];
    return item;
  }

  async setRetentionDays(projId: number, days: number): Promise<number> {
    const clamped = Math.min(3650, Math.max(0, Math.round(days)));
    await rpcClient.call('tool.attachment.policy_set', { proj_id: projId, retention_days: clamped, days: clamped });
    this.retentionDays = clamped;
    return clamped;
  }

  async cleanupCache(projId: number, ids?: number[]): Promise<number> {
    const res = await rpcClient.call<{ removed_count?: number; removed?: number }>('tool.attachment.cleanup', {
      proj_id: projId, ids, retention_days: this.retentionDays, days: this.retentionDays,
    });
    if (ids && ids.length > 0) {
      const idSet = new Set(ids);
      this.items = this.items.filter((i) => !idSet.has(i.id));
      this.selectedIds = this.selectedIds.filter((id) => !idSet.has(id));
    } else await this.refresh(projId);
    return res.removed_count ?? res.removed ?? 0;
  }

  async getPreviewUrl(attachId: number, forceRenew = false): Promise<string> {
    let cachedUrl = forceRenew ? undefined : this.previewTokens.get(attachId);
    if (!cachedUrl) {
      const meta = this.items.find((i) => i.id === attachId);
      const res = await rpcClient.call<{ token?: string; url?: string }>('tool.file.preview_token', {
        attach_id: attachId, ...(meta?.projId ? { proj_id: meta.projId } : {}), ...(meta?.filePath ? { file_path: meta.filePath } : {}),
      });
      cachedUrl = resolveCorePreviewHref(res ?? {});
      if (cachedUrl) this.previewTokens.set(attachId, cachedUrl);
    }
    return cachedUrl;
  }

  async getThumbnailUrl(attachId: number, maxEdge = 640): Promise<string> {
    const meta = this.items.find((i) => i.id === attachId);
    if (meta && meta.category !== 'image') return '';
    const url = await this.getPreviewUrl(attachId);
    return url ? toCoreImageThumbUrl(url, maxEdge) : '';
  }

  async handlePreviewHttpError(attachId: number, status: number): Promise<string | null> {
    return status === 404 || status === 410 ? this.getPreviewUrl(attachId, true) : null;
  }

  reset(): void {
    this.refreshSeq += 1;
    this.items = [];
    this.selectedIds = [];
    this.retentionDays = 30;
    this.previewTokens.clear();
  }
}

export const filesStore = new FilesStore();

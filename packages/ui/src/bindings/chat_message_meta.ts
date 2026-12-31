import type {
  ChatFedMsgRange,
  ChatMessageAttachment,
  ChatMessageCardMeta,
} from './chat_types';

const IMG_EXTS = new Set(['png', 'jpg', 'jpeg', 'gif', 'webp', 'bmp', 'svg', 'ico', 'avif', 'tif', 'tiff', 'heic']);
const VID_EXTS = new Set(['mp4', 'mov', 'mkv', 'webm', 'avi', 'm4v', 'wmv', 'flv', '3gp']);
const AUD_EXTS = new Set(['mp3', 'wav', 'ogg', 'flac', 'm4a', 'aac', 'opus', 'wma', 'amr']);
const PRESERVED_CARD_KINDS = new Set<string>([
  'approval',
  'decision',
  'task_decision',
  'takeover',
  'breaker',
  'error',
  'auth_required',
  'app_stream', 'subbot_reply',
]);

function inferNormAttachmentKind(mime: string, nameOrPath: string): ChatMessageAttachment['kind'] {
  const low = mime.toLowerCase();
  if (low.startsWith('image/')) return 'image';
  if (low.startsWith('video/')) return 'video';
  if (low.startsWith('audio/')) return 'audio';
  const base = nameOrPath.split(/[\\/]/).pop() ?? '';
  const dot = base.lastIndexOf('.');
  const ext = dot > 0 ? base.slice(dot + 1).toLowerCase() : '';
  if (IMG_EXTS.has(ext)) return 'image';
  if (VID_EXTS.has(ext)) return 'video';
  if (AUD_EXTS.has(ext)) return 'audio';
  return 'file';
}

function parseJsonObject(raw: unknown): Record<string, unknown> | null {
  if (raw && typeof raw === 'object' && !Array.isArray(raw)) {
    return raw as Record<string, unknown>;
  }
  if (typeof raw === 'string' && raw.trim().startsWith('{')) {
    try {
      const parsed = JSON.parse(raw);
      if (parsed && typeof parsed === 'object' && !Array.isArray(parsed)) {
        return parsed as Record<string, unknown>;
      }
    } catch {
      return null;
    }
  }
  return null;
}

export function normalizeMessageAttachments(
  rawAttachments: unknown,
  rawAttachmentsJson?: unknown,
): ChatMessageAttachment[] | undefined {
  let list: unknown[] | null = null;
  if (Array.isArray(rawAttachments) && rawAttachments.length > 0) {
    list = rawAttachments;
  } else if (typeof rawAttachmentsJson === 'string' && rawAttachmentsJson.trim()) {
    try {
      const parsed = JSON.parse(rawAttachmentsJson);
      if (Array.isArray(parsed)) list = parsed;
    } catch {
      list = null;
    }
  } else if (Array.isArray(rawAttachmentsJson) && rawAttachmentsJson.length > 0) {
    list = rawAttachmentsJson;
  }
  if (!list || list.length === 0) return undefined;

  const out: ChatMessageAttachment[] = [];
  for (let i = 0; i < list.length; i++) {
    const item = list[i];
    if (!item || typeof item !== 'object') continue;
    const rec = item as Record<string, unknown>;
    const rawPath = rec.path ?? rec.file_path ?? rec.filePath;
    const path = typeof rawPath === 'string' && rawPath.trim() ? rawPath.trim() : undefined;
    const rawName = rec.name ?? rec.file_name ?? (path ? path.split(/[\\/]/).pop() : '');
    const name = String(rawName || `attachment-${i + 1}`);
    const mime = String(rec.mime_type ?? rec.mime ?? 'application/octet-stream');
    const rawId = rec.attachment_id ?? rec.id ?? rec.attach_id ?? `${i + 1}-${name}`;
    const id = String(rawId);
    const size = Number(rec.size_bytes ?? rec.size ?? 0);
    const kind =
      rec.kind === 'image' || rec.kind === 'video' || rec.kind === 'audio' || rec.kind === 'file'
        ? rec.kind
        : inferNormAttachmentKind(mime, path || name);
    const sha256 = typeof rec.sha256 === 'string' && rec.sha256.trim() ? rec.sha256.trim() : undefined;
    const rawPrev = rec.previewUrl ?? rec.preview_url;
    const previewUrl =
      typeof rawPrev === 'string' && rawPrev.trim() ? rawPrev.trim() : undefined;
    const rawThumb = rec.thumb_url ?? rec.thumbUrl;
    const thumbUrl = typeof rawThumb === 'string' && rawThumb.trim() ? rawThumb.trim() : undefined;
    const rawMode = rec.delivery_mode ?? rec.deliveryMode;
    const deliveryMode: 'inline' | 'path_ref' | undefined =
      rawMode === 'inline' || rawMode === 'path_ref'
        ? rawMode
        : size > 20 * 1024 * 1024 || (path && kind !== 'image')
          ? 'path_ref'
          : undefined;
    out.push({
      id,
      name,
      ...(path ? { path } : {}),
      ...(sha256 ? { sha256 } : {}),
      mime,
      size: Number.isFinite(size) && size > 0 ? size : 0,
      kind,
      ...(deliveryMode ? { deliveryMode } : {}),
      ...(previewUrl ? { previewUrl } : {}),
      ...(thumbUrl ? { thumbUrl } : {}),
    });
  }
  return out.length > 0 ? out : undefined;
}

export function parseCardMetaFromJson(
  rawCardJson: unknown,
  msgKind?: string,
): ChatMessageCardMeta | undefined {
  const obj = parseJsonObject(rawCardJson);
  if (!obj) {
    return msgKind === 'session_handoff' ? { kind: 'handoff' } : undefined;
  }
  const kind = String(obj.kind ?? '').trim().toLowerCase();
  if (kind === 'handoff' || msgKind === 'session_handoff') {
    return {
      kind: 'handoff',
      summary: typeof obj.summary === 'string' ? obj.summary : undefined,
      oldSess:
        typeof (obj.old_sess ?? obj.oldSess) === 'string'
          ? String(obj.old_sess ?? obj.oldSess)
          : undefined,
      newSess:
        typeof (obj.new_sess ?? obj.newSess) === 'string'
          ? String(obj.new_sess ?? obj.newSess)
          : undefined,
      reason: typeof obj.reason === 'string' ? obj.reason : undefined,
    };
  }
  if (PRESERVED_CARD_KINDS.has(kind)) {
    return {
      ...(obj as unknown as ChatMessageCardMeta),
      kind: kind as ChatMessageCardMeta['kind'],
      ...(typeof obj.reason === 'string' && obj.reason.trim()
        ? { reason: obj.reason.trim() }
        : {}),
    };
  }
  if (typeof obj.reason === 'string' && obj.reason.trim().length > 0) {
    return { kind: 'system_notice', reason: obj.reason.trim() };
  }
  return undefined;
}

export function parseFedMsgIds(
  rawIds: unknown,
  rawCardJson?: unknown,
): number[] | undefined {
  let list: unknown[] | null = Array.isArray(rawIds) ? rawIds : null;
  if (!list && rawCardJson) {
    const obj = parseJsonObject(rawCardJson);
    const candidate = obj?.fed_msg_ids ?? obj?.fedMsgIds;
    if (Array.isArray(candidate)) list = candidate;
  }
  if (!list || list.length === 0) return undefined;
  const seen = new Set<number>();
  const out: number[] = [];
  for (const v of list) {
    const n = Number(v);
    if (Number.isInteger(n) && n > 0 && !seen.has(n)) {
      seen.add(n);
      out.push(n);
    }
  }
  return out.length > 0 ? out : undefined;
}

export function parseTurnTraceMeta(
  msgKind: string | undefined,
  rawCardJson: unknown,
): { isTurnTrace: boolean; traceStepCount?: number; traceThinkingMs?: number } {
  const obj = parseJsonObject(rawCardJson);
  const isTrace = msgKind === 'turn_trace' || obj?.trace === true;
  if (!isTrace) return { isTurnTrace: false };
  const rawSteps = Number(obj?.step_count ?? obj?.stepCount ?? 0);
  const rawThinkMs = Number(obj?.thinking_ms ?? obj?.thinkingMs ?? 0);
  return {
    isTurnTrace: true,
    ...(Number.isFinite(rawSteps) && rawSteps > 0 ? { traceStepCount: Math.floor(rawSteps) } : {}),
    ...(Number.isFinite(rawThinkMs) && rawThinkMs > 0 ? { traceThinkingMs: Math.floor(rawThinkMs) } : {}),
  };
}

export function parseFedMsgRange(
  rawRange: unknown,
  rawCardJson?: unknown,
): ChatFedMsgRange | undefined {
  let obj: Record<string, unknown> | null = null;
  if (rawRange && typeof rawRange === 'object') {
    obj = rawRange as Record<string, unknown>;
  } else if (typeof rawCardJson === 'string' && rawCardJson.includes('fed_msg_range')) {
    const parsed = parseJsonObject(rawCardJson);
    if (parsed?.fed_msg_range && typeof parsed.fed_msg_range === 'object') {
      obj = parsed.fed_msg_range as Record<string, unknown>;
    }
  }
  if (!obj) return undefined;
  const firstId = Number(obj.first_id ?? obj.firstId ?? 0);
  const lastId = Number(obj.last_id ?? obj.lastId ?? 0);
  const count = Number(obj.count ?? 0);
  if (count <= 0) return undefined;
  return { firstId, lastId, count };
}

export function parseMessageSteeredFlag(rawSteered: unknown, rawCardJson?: unknown): boolean {
  if (rawSteered === true) return true;
  const obj = parseJsonObject(rawCardJson);
  return obj?.steered === true;
}

export function parseMessageSegmentFlag(rawSegment: unknown, rawCardJson?: unknown): boolean {
  if (rawSegment === true) return true;
  const obj = parseJsonObject(rawCardJson);
  return obj?.segment === true || obj?.is_segment === true;
}

export function isSegmentAssistantPush(
  payload: Record<string, unknown>,
  rawMsg: Record<string, unknown>,
): boolean {
  if (
    payload.segment === true ||
    payload.is_segment === true ||
    rawMsg.segment === true ||
    rawMsg.is_segment === true
  ) {
    return true;
  }
  return parseMessageSegmentFlag(false, rawMsg.card_json ?? rawMsg.cardJson);
}

export function hasMessagePayloadBody(raw: Record<string, unknown>): boolean {
  return (
    raw.content !== undefined ||
    raw.body_text !== undefined ||
    raw.text !== undefined ||
    raw.snippet !== undefined ||
    raw.thinking !== undefined ||
    raw.thinking_text !== undefined ||
    raw.attachments !== undefined ||
    raw.attachments_json !== undefined ||
    raw.attachmentsJson !== undefined ||
    raw.compactionSummary !== undefined ||
    raw.compaction_summary !== undefined ||
    raw.cardMeta !== undefined ||
    raw.card_meta !== undefined ||
    raw.msg_kind === 'session_handoff' ||
    raw.msgKind === 'session_handoff' ||
    raw.msg_kind === 'turn_trace' ||
    raw.msgKind === 'turn_trace'
  );
}

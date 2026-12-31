import type { InteractionRequest } from '../../../lib/interaction_registry';

export const MAX_CHECKLIST_ITEMS = 64;

export interface ReviewChecklistSection { id: string; title: string; }
export interface ReviewChecklistItem {
  id: string; sectionId?: string; title: string; detail?: string; badge?: string;
  checked: boolean; required: boolean; allowNote: boolean; note: string; notePlaceholder?: string;
}
export interface ReviewChecklistPayload {
  valid: boolean; summary: string; allowPartial: boolean; submitLabel: string;
  globalNotePlaceholder: string; sections: ReviewChecklistSection[]; items: ReviewChecklistItem[];
}
export interface ReviewChecklistDraftState {
  checkedById: Record<string, boolean>; notesById: Record<string, string>; globalNote: string;
}
export interface ReviewChecklistReceiptPayload {
  kind: 'review_checklist'; decision: 'approved' | 'changes_requested';
  checked_ids: string[]; unchecked_ids: string[];
  items: Array<{ id: string; checked: boolean; note: string }>;
  global_note: string; checked_count: number; total_count: number;
}

const draftCache = new Map<string, ReviewChecklistDraftState>();
const submittedCache = new Map<string, ReviewChecklistReceiptPayload>();

function asRecord(raw: unknown): Record<string, unknown> | null {
  if (raw && typeof raw === 'object' && !Array.isArray(raw)) return raw as Record<string, unknown>;
  if (typeof raw !== 'string' || !raw.trim()) return null;
  try {
    const parsed: unknown = JSON.parse(raw.trim());
    return parsed && typeof parsed === 'object' && !Array.isArray(parsed)
      ? (parsed as Record<string, unknown>) : null;
  } catch { return null; }
}

function unwrapPayloadObject(request: InteractionRequest): Record<string, unknown> | null {
  const tp = asRecord(request.todo?.payloadJson), mo = asRecord(request.meta);
  for (const cand of [tp?.payload_json, tp?.payload, tp, mo?.payload_json, mo?.payload, mo, request.detail]) {
    const obj = asRecord(cand);
    if (obj && Array.isArray(obj.items)) return obj;
  }
  return null;
}

export function parseReviewChecklistPayload(request: InteractionRequest): ReviewChecklistPayload {
  const empty: ReviewChecklistPayload = {
    valid: false, summary: '', allowPartial: true, submitLabel: '',
    globalNotePlaceholder: '', sections: [], items: [],
  };
  const root = unwrapPayloadObject(request);
  if (!root || !Array.isArray(root.items)) return empty;

  const sections: ReviewChecklistSection[] = [];
  if (Array.isArray(root.sections)) {
    for (const rawSec of root.sections) {
      const sec = asRecord(rawSec);
      const id = String(sec?.id ?? '').trim(), title = String(sec?.title ?? '').trim();
      if (id && title) sections.push({ id, title });
    }
  }

  const seenIds = new Set<string>();
  const items: ReviewChecklistItem[] = [];
  for (const rawItem of root.items) {
    if (items.length >= MAX_CHECKLIST_ITEMS) break;
    const item = asRecord(rawItem);
    const id = String(item?.id ?? '').trim(), title = String(item?.title ?? '').trim();
    if (!item || !id || !title || seenIds.has(id)) continue;
    seenIds.add(id);
    const sectionId = String(item.section_id ?? item.sectionId ?? '').trim() || undefined;
    const detail = String(item.detail ?? '').trim() || undefined;
    const badge = String(item.badge ?? '').trim() || undefined;
    const notePlaceholder = String(item.note_placeholder ?? item.notePlaceholder ?? '').trim() || undefined;
    items.push({
      id, title, checked: Boolean(item.checked), required: Boolean(item.required),
      allowNote: item.allow_note !== false && item.allowNote !== false,
      note: typeof item.note === 'string' ? item.note : '',
      ...(sectionId ? { sectionId } : {}), ...(detail ? { detail } : {}),
      ...(badge ? { badge } : {}), ...(notePlaceholder ? { notePlaceholder } : {}),
    });
  }
  if (items.length === 0) return empty;
  return {
    valid: true, summary: String(root.summary ?? '').trim(),
    allowPartial: root.allow_partial !== false && root.allowPartial !== false,
    submitLabel: String(root.submit_label ?? root.submitLabel ?? '').trim(),
    globalNotePlaceholder: String(root.global_note_placeholder ?? root.globalNotePlaceholder ?? '').trim(),
    sections, items,
  };
}

export function getOrInitChecklistDraft(
  requestId: string,
  payload: ReviewChecklistPayload,
): ReviewChecklistDraftState {
  const existing = draftCache.get(requestId);
  if (existing) {
    return { checkedById: { ...existing.checkedById }, notesById: { ...existing.notesById }, globalNote: existing.globalNote };
  }
  const checkedById: Record<string, boolean> = {}, notesById: Record<string, string> = {};
  for (const item of payload.items) { checkedById[item.id] = item.checked; notesById[item.id] = item.note; }
  draftCache.set(requestId, { checkedById: { ...checkedById }, notesById: { ...notesById }, globalNote: '' });
  return { checkedById, notesById, globalNote: '' };
}

export function saveChecklistDraft(requestId: string, draft: ReviewChecklistDraftState): void {
  draftCache.set(requestId, { checkedById: { ...draft.checkedById }, notesById: { ...draft.notesById }, globalNote: draft.globalNote });
}
export function getSubmittedChecklistReceipt(requestId: string): ReviewChecklistReceiptPayload | null {
  return submittedCache.get(requestId) ?? null;
}
export function markChecklistSubmitted(requestId: string, receipt: ReviewChecklistReceiptPayload): void {
  submittedCache.set(requestId, receipt);
  draftCache.delete(requestId);
}
export function resetChecklistStateCaches(): void { draftCache.clear(); submittedCache.clear(); }

export function computeChecklistStats(payload: ReviewChecklistPayload, draft: ReviewChecklistDraftState) {
  const totalCount = payload.items.length;
  let checkedCount = 0;
  const missingRequiredIds: string[] = [];
  for (const item of payload.items) {
    if (draft.checkedById[item.id]) checkedCount += 1;
    else if (item.required) missingRequiredIds.push(item.id);
  }
  const allChecked = totalCount > 0 && checkedCount === totalCount;
  const canSubmit = payload.valid && totalCount > 0 && missingRequiredIds.length === 0 && (payload.allowPartial || checkedCount > 0);
  return { checkedCount, totalCount, allChecked, missingRequiredIds, canSubmit };
}

export function buildChecklistReceipt(
  payload: ReviewChecklistPayload,
  draft: ReviewChecklistDraftState,
  forceChangesRequested = false,
): ReviewChecklistReceiptPayload {
  const checked_ids: string[] = [], unchecked_ids: string[] = [];
  const items = payload.items.map((item) => {
    const checked = Boolean(draft.checkedById[item.id]);
    (checked ? checked_ids : unchecked_ids).push(item.id);
    return { id: item.id, checked, note: (draft.notesById[item.id] ?? '').trim() };
  });
  return {
    kind: 'review_checklist',
    decision: !forceChangesRequested && unchecked_ids.length === 0 ? 'approved' : 'changes_requested',
    checked_ids, unchecked_ids, items,
    global_note: draft.globalNote.trim(), checked_count: checked_ids.length, total_count: payload.items.length,
  };
}

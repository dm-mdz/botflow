export interface DraftAttachment {
  id: string;
  name: string;
  mime: string;
  sizeBytes: number;
  localPath?: string;
  dataBase64?: string;
  deliveryMode?: 'inline' | 'path_ref';
  thumbUrl?: string;
}

export interface DraftReplyTo {
  msgId: number;
  sender: string;
  snippet: string;
  isPartial?: boolean;
}

export interface ConvDraft {
  text: string;
  attachments: DraftAttachment[];
  replyTo?: DraftReplyTo | null;
  quotes?: DraftReplyTo[];
  updatedAt: number;
}

const DRAFT_STORAGE_PREFIX = 'bf.draft.v3.';
const MAX_DRAFT_QUOTES = 10;

function normalizeReplyTo(raw: unknown): DraftReplyTo | null {
  if (!raw || typeof raw !== 'object') return null;
  const obj = raw as Record<string, unknown>;
  const msgId = Number(obj.msgId ?? 0);
  const sender = typeof obj.sender === 'string' ? obj.sender.trim() : '';
  const snippet = typeof obj.snippet === 'string' ? obj.snippet.trim() : '';
  const isPartial = obj.isPartial === true;
  if (!Number.isSafeInteger(msgId) || msgId === 0 || (!sender && !snippet)) return null;
  return { msgId, sender, snippet, ...(isPartial ? { isPartial: true } : {}) };
}

function normalizeQuotes(rawQuotes: unknown, rawReplyTo: unknown): DraftReplyTo[] {
  const list: DraftReplyTo[] = [];
  if (Array.isArray(rawQuotes)) {
    for (const entry of rawQuotes) {
      const norm = normalizeReplyTo(entry);
      if (norm) list.push(norm);
      if (list.length >= MAX_DRAFT_QUOTES) break;
    }
  }
  if (list.length === 0) {
    const single = normalizeReplyTo(rawReplyTo);
    if (single) list.push(single);
  }
  return list;
}

function isEmptyDraft(draft: ConvDraft): boolean {
  return (
    !draft.text &&
    draft.attachments.length === 0 &&
    !draft.replyTo &&
    (!draft.quotes || draft.quotes.length === 0)
  );
}

function readDraftStorage(id: number): ConvDraft | null {
  try {
    if (typeof localStorage === 'undefined') return null;
    const raw = localStorage.getItem(`bf.draft.v3.${id}`);
    if (!raw) return null;
    const parsed = JSON.parse(raw) as Partial<ConvDraft>;
    const quotes = normalizeQuotes(parsed.quotes, parsed.replyTo);
    const replyTo = quotes[0] ?? null;
    return {
      text: typeof parsed.text === 'string' ? parsed.text : '',
      attachments: Array.isArray(parsed.attachments) ? parsed.attachments : [],
      ...(replyTo ? { replyTo } : {}),
      ...(quotes.length > 0 ? { quotes } : {}),
      updatedAt: typeof parsed.updatedAt === 'number' ? parsed.updatedAt : Date.now(),
    };
  } catch {
    return null;
  }
}

function listStoredDraftIds(): number[] {
  try {
    if (typeof localStorage === 'undefined') return [];
    const ids: number[] = [];
    for (let i = 0; i < localStorage.length; i++) {
      const key = localStorage.key(i);
      if (!key || !key.startsWith(DRAFT_STORAGE_PREFIX)) continue;
      const num = Number(key.slice(DRAFT_STORAGE_PREFIX.length));
      if (Number.isSafeInteger(num) && num > 0) ids.push(num);
    }
    return ids;
  } catch {
    return [];
  }
}

function writeDraftStorage(id: number, draft: ConvDraft): void {
  try {
    if (typeof localStorage === 'undefined') return;
    localStorage.setItem(`bf.draft.v3.${id}`, JSON.stringify(draft));
  } catch {
    // Ignore storage errors
  }
}

function deleteDraftStorage(id: number): void {
  try {
    if (typeof localStorage === 'undefined') return;
    localStorage.removeItem(`bf.draft.v3.${id}`);
  } catch {
    // Ignore
  }
}

class DraftsStore {
  private cache = $state<Record<number, ConvDraft>>({});
  private revision = $state(0);
  private storageReadCache = new Map<number, ConvDraft | null>();

  /**
   * Pure read-only lookup safe inside Svelte 5 `$derived` and template expressions.
   * Never mutates reactive `$state` during read (BF-340).
   */
  get(convId: number): ConvDraft {
    void this.revision;
    const cached = this.cache[convId];
    if (cached) return cached;
    if (this.storageReadCache.has(convId)) {
      const hit = this.storageReadCache.get(convId);
      if (hit) return hit;
      return { text: '', attachments: [], updatedAt: 0 };
    }
    const stored = readDraftStorage(convId);
    this.storageReadCache.set(convId, stored);
    if (stored) return stored;
    return {
      text: '',
      attachments: [],
      updatedAt: 0,
    };
  }

  private commit(convId: number, next: ConvDraft): void {
    this.cache[convId] = next;
    if (isEmptyDraft(next)) {
      this.storageReadCache.set(convId, null);
      deleteDraftStorage(convId);
    } else {
      this.storageReadCache.set(convId, next);
      writeDraftStorage(convId, next);
    }
    this.revision += 1;
  }

  setText(convId: number, text: string): void {
    const prev = this.get(convId);
    const prevQuotes = normalizeQuotes(prev.quotes, prev.replyTo);
    this.commit(convId, {
      text,
      attachments: prev.attachments,
      ...(prevQuotes[0] ? { replyTo: prevQuotes[0], quotes: prevQuotes } : {}),
      updatedAt: Date.now(),
    });
  }

  setReplyTo(convId: number, replyTo: DraftReplyTo | null): void {
    const prev = this.get(convId);
    const normalized = normalizeReplyTo(replyTo);
    this.commit(convId, {
      text: prev.text,
      attachments: prev.attachments,
      ...(normalized ? { replyTo: normalized, quotes: [normalized] } : {}),
      updatedAt: Date.now(),
    });
  }

  addQuote(convId: number, quote: DraftReplyTo): void {
    const normalized = normalizeReplyTo(quote);
    if (!normalized) return;
    const prev = this.get(convId);
    const existing = normalizeQuotes(prev.quotes, prev.replyTo);
    const dup = existing.some(
      (q) => q.msgId === normalized.msgId && q.snippet === normalized.snippet,
    );
    const nextQuotes = dup
      ? existing
      : [...existing, normalized].slice(-MAX_DRAFT_QUOTES);
    this.commit(convId, {
      text: prev.text,
      attachments: prev.attachments,
      ...(nextQuotes[0] ? { replyTo: nextQuotes[0], quotes: nextQuotes } : {}),
      updatedAt: Date.now(),
    });
  }

  removeQuote(convId: number, index: number): void {
    const prev = this.get(convId);
    const existing = normalizeQuotes(prev.quotes, prev.replyTo);
    if (index < 0 || index >= existing.length) return;
    const nextQuotes = existing.filter((_, i) => i !== index);
    this.commit(convId, {
      text: prev.text,
      attachments: prev.attachments,
      ...(nextQuotes[0] ? { replyTo: nextQuotes[0], quotes: nextQuotes } : {}),
      updatedAt: Date.now(),
    });
  }

  clearQuotes(convId: number): void {
    this.setReplyTo(convId, null);
  }

  clearReplyTo(convId: number): void {
    this.setReplyTo(convId, null);
  }

  addAttachment(convId: number, att: DraftAttachment): void {
    const prev = this.get(convId);
    const prevQuotes = normalizeQuotes(prev.quotes, prev.replyTo);
    this.commit(convId, {
      text: prev.text,
      attachments: [...prev.attachments, att],
      ...(prevQuotes[0] ? { replyTo: prevQuotes[0], quotes: prevQuotes } : {}),
      updatedAt: Date.now(),
    });
  }

  removeAttachment(convId: number, attId: string): void {
    const prev = this.get(convId);
    const prevQuotes = normalizeQuotes(prev.quotes, prev.replyTo);
    this.commit(convId, {
      text: prev.text,
      attachments: prev.attachments.filter((a) => a.id !== attId),
      ...(prevQuotes[0] ? { replyTo: prevQuotes[0], quotes: prevQuotes } : {}),
      updatedAt: Date.now(),
    });
  }

  prependWithdrawnText(convId: number, withdrawnText: string): void {
    const prev = this.get(convId);
    const merged = prev.text ? `${withdrawnText}\n${prev.text}` : withdrawnText;
    this.setText(convId, merged);
  }

  clear(convId: number): void {
    delete this.cache[convId];
    this.storageReadCache.set(convId, null);
    deleteDraftStorage(convId);
    this.revision += 1;
  }

  restoreMigratedDraft(newConvId: number, draft: ConvDraft | null | undefined): void {
    if (!draft || newConvId <= 0 || isEmptyDraft(draft)) return;
    const rawQuotes = normalizeQuotes(draft.quotes, draft.replyTo);
    const migratedQuotes: DraftReplyTo[] = rawQuotes.map((q) => ({
      msgId: q.msgId > 0 ? -1 : q.msgId,
      sender: q.sender,
      snippet: q.snippet,
      isPartial: true,
    }));
    this.commit(newConvId, {
      text: draft.text,
      attachments: [...draft.attachments],
      ...(migratedQuotes[0] ? { replyTo: migratedQuotes[0], quotes: migratedQuotes } : {}),
      updatedAt: Date.now(),
    });
  }

  entries(): Array<{ convId: number; draft: ConvDraft }> {
    void this.revision;
    const merged = new Map<number, ConvDraft>();
    for (const id of listStoredDraftIds()) {
      const stored = readDraftStorage(id);
      if (stored) merged.set(id, stored);
    }
    for (const [k, draft] of Object.entries(this.cache)) {
      merged.set(Number(k), draft);
    }
    return Array.from(merged.entries())
      .map(([convId, draft]) => ({ convId, draft }))
      .filter((e) => !isEmptyDraft(e.draft));
  }

  clearAll(): number {
    const idSet = new Set<number>([
      ...Object.keys(this.cache).map(Number),
      ...listStoredDraftIds(),
    ]);
    for (const id of idSet) {
      deleteDraftStorage(id);
    }
    this.cache = {};
    this.storageReadCache.clear();
    this.revision += 1;
    return idSet.size;
  }
}

export const draftsStore = new DraftsStore();

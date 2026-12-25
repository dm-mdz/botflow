import { isTouchTabletHost } from '../../rpc/host_bridge';

export { isTouchTabletHost };

const INTERACTIVE_SELECTOR =
  'button, a, input, select, textarea, [role="menu"], [role="dialog"], [role="listbox"], .bf-cp-att-bar, .bf-cp-slash';

const OVERLAY_SURFACE_SELECTOR =
  '[role="dialog"], [aria-modal="true"], [data-overlay-surface="true"], [data-testid="notification-drawer"]';

const ASCII_WORD_RE = /[A-Za-z0-9]/;

function isVisibleOverlayElement(el: Element): boolean {
  if (el.hasAttribute('hidden') || el.getAttribute('aria-hidden') === 'true') return false;
  if (el instanceof HTMLElement) {
    if (el.hidden || el.style.display === 'none' || el.style.visibility === 'hidden') return false;
  }
  if (el.classList.contains('bf-cp-tel-tip') && !el.classList.contains('is-open')) {
    return false;
  }
  return true;
}

export function hasOpenOverlaySurface(): boolean {
  if (typeof document === 'undefined') return false;
  const nodes = document.querySelectorAll(OVERLAY_SURFACE_SELECTOR);
  for (const el of nodes) {
    if (isVisibleOverlayElement(el)) return true;
  }
  return false;
}

export function isEditableElement(el: Element | null | undefined): boolean {
  if (!el) return false;
  const tag = el.tagName;
  if (tag === 'INPUT' || tag === 'TEXTAREA' || tag === 'SELECT') return true;
  if (el instanceof HTMLElement && el.isContentEditable) return true;
  const ce = el.getAttribute?.('contenteditable');
  return ce === '' || ce === 'true';
}

export function isInteractiveComposerTarget(target: EventTarget | null): boolean {
  if (!(target instanceof Element)) return false;
  return Boolean(target.closest(INTERACTIVE_SELECTOR));
}

export function focusComposerTextarea(
  el: HTMLTextAreaElement | undefined,
  opts?: { moveToEnd?: boolean },
): boolean {
  if (!el || el.disabled || !el.isConnected) return false;
  try {
    el.focus({ preventScroll: true });
  } catch {
    try {
      el.focus();
    } catch {
      return false;
    }
  }
  if (opts?.moveToEnd) {
    const len = el.value.length;
    try {
      el.setSelectionRange(len, len);
    } catch {
      // Ignore if selection API is unavailable
    }
  }
  return true;
}

export function dismissTouchComposerFocus(el: HTMLTextAreaElement | undefined): boolean {
  if (!isTouchTabletHost() || !el || typeof document === 'undefined') return false;
  if (document.activeElement === el) {
    try {
      el.blur();
      return true;
    } catch {
      return false;
    }
  }
  return false;
}

export function handleComposerBoxClick(
  ev: MouseEvent,
  textareaEl: HTMLTextAreaElement | undefined,
  disabled: boolean,
): void {
  if (disabled || !textareaEl) return;
  if (isInteractiveComposerTarget(ev.target)) return;
  if (typeof window !== 'undefined') {
    const sel = window.getSelection?.();
    if (sel && sel.type === 'Range' && sel.toString().length > 0) return;
  }
  focusComposerTextarea(textareaEl, { moveToEnd: document.activeElement !== textareaEl });
}

export interface GlobalTypeToFocusOptions {
  getTextarea: () => HTMLTextAreaElement | undefined;
  isActive: () => boolean;
  isDisabled: () => boolean;
  isOverlayOpen: () => boolean;
  onInsertFirstChar: (ch: string) => void;
}

export function installGlobalTypeToFocus(opts: GlobalTypeToFocusOptions): () => void {
  if (typeof window === 'undefined') return () => undefined;
  const onKeyDown = (ev: KeyboardEvent): void => {
    if (!opts.isActive() || opts.isDisabled() || opts.isOverlayOpen() || hasOpenOverlaySurface()) {
      return;
    }
    if (ev.isComposing || ev.keyCode === 229 || ev.key === 'Process') return;
    if (ev.ctrlKey || ev.metaKey || ev.altKey) return;
    if (!ev.key || ev.key.length !== 1) return;
    const activeEl = typeof document !== 'undefined' ? document.activeElement : null;
    if (isEditableElement(activeEl)) return;
    const textarea = opts.getTextarea();
    if (!textarea || textarea.disabled || !textarea.isConnected) return;
    ev.preventDefault();
    focusComposerTextarea(textarea, { moveToEnd: true });
    opts.onInsertFirstChar(ev.key);
  };
  window.addEventListener('keydown', onKeyDown);
  return () => {
    window.removeEventListener('keydown', onKeyDown);
  };
}

export interface WindowFocusAutoFocusOptions {
  getTextarea: () => HTMLTextAreaElement | undefined;
  isActive: () => boolean;
  isDisabled: () => boolean;
  isOverlayOpen: () => boolean;
}

export function installWindowFocusAutoFocus(opts: WindowFocusAutoFocusOptions): () => void {
  if (typeof window === 'undefined') return () => undefined;
  const onFocus = (): void => {
    if (isTouchTabletHost()) return;
    if (!opts.isActive() || opts.isDisabled() || opts.isOverlayOpen() || hasOpenOverlaySurface()) {
      return;
    }
    const activeEl = typeof document !== 'undefined' ? document.activeElement : null;
    if (isEditableElement(activeEl)) return;
    focusComposerTextarea(opts.getTextarea());
  };
  window.addEventListener('focus', onFocus);
  return () => {
    window.removeEventListener('focus', onFocus);
  };
}

/**
 * BF-536: Smart CJK / English spacing when stitching voice transcript chunks.
 * - Between two ASCII word characters -> inserts a single space.
 * - Between CJK characters -> concatenates directly without extra spaces/newlines.
 */
export function spliceTranscriptText(
  existing: string,
  incoming: string,
  start?: number,
  end?: number,
): { next: string; caretPos: number } {
  const clean = incoming.trim();
  if (!clean) {
    const pos = typeof start === 'number' ? start : existing.length;
    return { next: existing, caretPos: pos };
  }
  const s =
    typeof start === 'number' && start >= 0 && start <= existing.length
      ? start
      : existing.length;
  const e =
    typeof end === 'number' && end >= s && end <= existing.length
      ? end
      : s;
  const before = existing.slice(0, s);
  const after = existing.slice(e);
  const lastBefore = before.length > 0 ? before[before.length - 1]! : '';
  const firstClean = clean[0]!;
  const lastClean = clean[clean.length - 1]!;
  const firstAfter = after.length > 0 ? after[0]! : '';

  const needLeadSpace =
    lastBefore.length > 0 && ASCII_WORD_RE.test(lastBefore) && ASCII_WORD_RE.test(firstClean);
  const needTrailSpace =
    firstAfter.length > 0 && ASCII_WORD_RE.test(lastClean) && ASCII_WORD_RE.test(firstAfter);

  const prefix = needLeadSpace ? ' ' : '';
  const suffix = needTrailSpace ? ' ' : '';
  const next = `${before}${prefix}${clean}${suffix}${after}`;
  const caretPos = before.length + prefix.length + clean.length;
  return { next, caretPos };
}

export interface MentionMatch {
  query: string;
  start: number;
  end: number;
}

const MENTION_QUERY_RE = /(^|\s)@([^\s@]*)$/;

export function extractMentionQuery(text: string, caretPos: number): MentionMatch | null {
  const pos = Math.max(0, Math.min(text.length, caretPos));
  const before = text.slice(0, pos);
  const m = MENTION_QUERY_RE.exec(before);
  if (!m) return null;
  const query = m[2] ?? '';
  const start = pos - query.length - 1;
  return { query, start, end: pos };
}

export function replaceMentionQuery(
  text: string,
  match: MentionMatch,
  botName: string,
): { next: string; caretPos: number } {
  const inserted = `@${botName} `;
  const next = `${text.slice(0, match.start)}${inserted}${text.slice(match.end)}`;
  return { next, caretPos: match.start + inserted.length };
}

export function restoreConvDraftFocus(opts: {
  shouldFocus: boolean;
  restoredText: string;
  getTextarea: () => HTMLTextAreaElement | undefined;
  isStillCurrent: () => boolean;
  isOverlayOpen: () => boolean;
  afterTick: (fn: () => void) => void;
  onSyncHeight?: () => void;
}): void {
  opts.afterTick(() => {
    const el = opts.getTextarea();
    if (!el || !opts.isStillCurrent()) return;
    const touchTablet = isTouchTabletHost();
    if (opts.shouldFocus && !touchTablet && !opts.isOverlayOpen() && !isEditableElement(document.activeElement)) {
      focusComposerTextarea(el, { moveToEnd: true });
    }
    opts.onSyncHeight?.();
    if (!opts.restoredText) return;
    const scrollToTail = () => {
      const cur = opts.getTextarea();
      if (!cur || !opts.isStillCurrent()) return;
      const len = cur.value.length;
      cur.scrollTop = cur.scrollHeight;
      if (!touchTablet || document.activeElement === cur) {
        try {
          cur.setSelectionRange(len, len);
        } catch {
          // Ignore if selection API is unavailable
        }
      }
    };
    scrollToTail();
    if (typeof requestAnimationFrame === 'function') requestAnimationFrame(scrollToTail);
  });
}

export function applyTranscriptForConv(opts: {
  targetConvId: number;
  currentConvId: number;
  text: string;
  getDraftText: (convId: number) => string;
  setDraftText: (convId: number, text: string) => void;
  getTextarea: () => HTMLTextAreaElement | undefined;
  isOverlayOpen: () => boolean;
  afterTick: (fn: () => void) => void;
  onAfterApply?: (caretPos: number) => void;
}): void {
  const clean = opts.text.trim();
  if (!clean) return;
  const cur = opts.getDraftText(opts.targetConvId);
  if (opts.targetConvId !== opts.currentConvId) {
    const { next } = spliceTranscriptText(cur, clean);
    opts.setDraftText(opts.targetConvId, next);
    return;
  }
  const textareaEl = opts.getTextarea();
  const activeEl = typeof document !== 'undefined' ? document.activeElement : null;
  const otherInputFocused = Boolean(
    activeEl && activeEl !== textareaEl && isEditableElement(activeEl),
  );
  const useCaret = Boolean(textareaEl && !otherInputFocused && !opts.isOverlayOpen());
  const start =
    useCaret && typeof textareaEl?.selectionStart === 'number'
      ? textareaEl.selectionStart
      : cur.length;
  const end =
    useCaret && typeof textareaEl?.selectionEnd === 'number'
      ? textareaEl.selectionEnd
      : start;
  const { next, caretPos } = spliceTranscriptText(cur, clean, start, end);
  opts.setDraftText(opts.targetConvId, next);
  opts.afterTick(() => {
    const el = opts.getTextarea();
    if (useCaret && el && !opts.isOverlayOpen()) {
      const curActive = typeof document !== 'undefined' ? document.activeElement : null;
      if (!isTouchTabletHost()) {
        if (!curActive || curActive === el || !isEditableElement(curActive)) {
          focusComposerTextarea(el);
          try {
            el.setSelectionRange(caretPos, caretPos);
          } catch {
            // Ignore if selection API is unavailable
          }
        }
      } else if (curActive === el) {
        try {
          el.setSelectionRange(caretPos, caretPos);
        } catch {
          // Ignore if selection API is unavailable
        }
      }
    }
    opts.onAfterApply?.(caretPos);
  });
}

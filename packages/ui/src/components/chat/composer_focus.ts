import { isTouchTabletHost } from '../../app/host_platform_adapter';

export { isTouchTabletHost };

const INTERACTIVE_SELECTOR = 'button, a, input, select, textarea, [role="menu"], [role="dialog"], [role="listbox"], .bf-cp-att-bar, .bf-cp-slash';
const OVERLAY_SURFACE_SELECTOR = '[role="dialog"], [aria-modal="true"], [data-overlay-surface="true"], [data-testid="notification-drawer"]';
const ASCII_WORD_RE = /[A-Za-z0-9]/;
const MENTION_QUERY_RE = /(^|\s)@([^\s@]*)$/;

const isVisibleOverlayElement = (el: Element): boolean => {
  if (el.hasAttribute('hidden') || el.getAttribute('aria-hidden') === 'true') return false;
  if (el instanceof HTMLElement && (el.hidden || el.style.display === 'none' || el.style.visibility === 'hidden')) return false;
  return !(el.classList.contains('bf-cp-tel-tip') && !el.classList.contains('is-open'));
};

export const hasOpenOverlaySurface = (): boolean =>
  typeof document !== 'undefined' && Array.from(document.querySelectorAll(OVERLAY_SURFACE_SELECTOR)).some(isVisibleOverlayElement);

export function isEditableElement(el: Element | null | undefined): boolean {
  if (!el) return false;
  if (el.tagName === 'INPUT' || el.tagName === 'TEXTAREA' || el.tagName === 'SELECT') return true;
  if (el instanceof HTMLElement && el.isContentEditable) return true;
  const ce = el.getAttribute?.('contenteditable');
  return ce === '' || ce === 'true';
}

export const isInteractiveComposerTarget = (target: EventTarget | null): boolean =>
  target instanceof Element && Boolean(target.closest(INTERACTIVE_SELECTOR));

const safeSetCaret = (el: HTMLTextAreaElement, pos: number): void => {
  try { el.setSelectionRange(pos, pos); } catch (err) { void err; }
};
export function focusComposerTextarea(el: HTMLTextAreaElement | undefined, opts?: { moveToEnd?: boolean }): boolean {
  if (!el || el.disabled || !el.isConnected) return false;
  try { el.focus({ preventScroll: true }); } catch { try { el.focus(); } catch { return false; } }
  if (opts?.moveToEnd) safeSetCaret(el, el.value.length);
  return true;
}

export function dismissTouchComposerFocus(el: HTMLTextAreaElement | undefined): boolean {
  if (!isTouchTabletHost() || !el || typeof document === 'undefined' || document.activeElement !== el) return false;
  try {
    el.blur();
    return true;
  } catch { return false; }
}

export function handleComposerBoxClick(ev: MouseEvent, textareaEl: HTMLTextAreaElement | undefined, disabled: boolean): void {
  if (disabled || !textareaEl || isInteractiveComposerTarget(ev.target)) return;
  const sel = typeof window !== 'undefined' ? window.getSelection?.() : null;
  if (sel && sel.type === 'Range' && sel.toString().length > 0) return;
  focusComposerTextarea(textareaEl, { moveToEnd: document.activeElement !== textareaEl });
}

export interface GlobalTypeToFocusOptions {
  getTextarea: () => HTMLTextAreaElement | undefined; isActive: () => boolean;
  isDisabled: () => boolean; isOverlayOpen: () => boolean; onInsertFirstChar: (ch: string) => void;
}
export interface WindowFocusAutoFocusOptions {
  getTextarea: () => HTMLTextAreaElement | undefined; isActive: () => boolean;
  isDisabled: () => boolean; isOverlayOpen: () => boolean;
}
export interface MentionMatch { query: string; start: number; end: number; }
export interface CaretRange { start: number; end: number; }

export function captureTextareaCaret(el: HTMLTextAreaElement | undefined): CaretRange | null {
  return el && typeof el.selectionStart === 'number' ? { start: el.selectionStart, end: el.selectionEnd ?? el.selectionStart } : null;
}

export function readTextareaCaretRange(el: HTMLTextAreaElement | undefined, fallback: CaretRange | null): CaretRange | null {
  const isFocused = Boolean(el && typeof document !== 'undefined' && document.activeElement === el);
  return isFocused ? captureTextareaCaret(el) : (fallback ?? captureTextareaCaret(el));
}

export function restoreTextareaCaretAfterTick(
  getEl: () => HTMLTextAreaElement | undefined, pos: number, afterTick: (fn: () => void) => void,
  opts?: { focus?: boolean; onDone?: () => void },
): void {
  afterTick(() => {
    const el = getEl();
    if (el && opts?.focus) focusComposerTextarea(el);
    if (el && (opts?.focus || (typeof document !== 'undefined' && document.activeElement === el))) safeSetCaret(el, pos);
    opts?.onDone?.();
  });
}

export function installGlobalTypeToFocus(opts: GlobalTypeToFocusOptions): () => void {
  if (typeof window === 'undefined') return () => undefined;
  const onKeyDown = (ev: KeyboardEvent): void => {
    if (!opts.isActive() || opts.isDisabled() || opts.isOverlayOpen() || hasOpenOverlaySurface()) return;
    if (ev.isComposing || ev.keyCode === 229 || ev.key === 'Process' || ev.ctrlKey || ev.metaKey || ev.altKey || ev.key?.length !== 1) return;
    if (isEditableElement(typeof document !== 'undefined' ? document.activeElement : null)) return;
    const textarea = opts.getTextarea();
    if (!textarea || textarea.disabled || !textarea.isConnected) return;
    ev.preventDefault();
    focusComposerTextarea(textarea, { moveToEnd: true });
    opts.onInsertFirstChar(ev.key);
  };
  window.addEventListener('keydown', onKeyDown);
  return () => window.removeEventListener('keydown', onKeyDown);
}

export function installWindowFocusAutoFocus(opts: WindowFocusAutoFocusOptions): () => void {
  if (typeof window === 'undefined') return () => undefined;
  const onFocus = (): void => {
    if (isTouchTabletHost() || !opts.isActive() || opts.isDisabled() || opts.isOverlayOpen() || hasOpenOverlaySurface()) return;
    if (isEditableElement(typeof document !== 'undefined' ? document.activeElement : null)) return;
    focusComposerTextarea(opts.getTextarea());
  };
  window.addEventListener('focus', onFocus);
  return () => window.removeEventListener('focus', onFocus);
}

export function spliceTranscriptText(existing: string, incoming: string, start?: number, end?: number): { next: string; caretPos: number } {
  const clean = incoming.trim();
  if (!clean) return { next: existing, caretPos: typeof start === 'number' ? start : existing.length };
  const s = typeof start === 'number' && start >= 0 && start <= existing.length ? start : existing.length;
  const e = typeof end === 'number' && end >= s && end <= existing.length ? end : s;
  const before = existing.slice(0, s);
  const after = existing.slice(e);
  const prefix = before.length > 0 && ASCII_WORD_RE.test(before[before.length - 1]!) && ASCII_WORD_RE.test(clean[0]!) ? ' ' : '';
  const suffix = after.length > 0 && ASCII_WORD_RE.test(clean[clean.length - 1]!) && ASCII_WORD_RE.test(after[0]!) ? ' ' : '';
  return { next: `${before}${prefix}${clean}${suffix}${after}`, caretPos: before.length + prefix.length + clean.length };
}

export function extractMentionQuery(text: string, caretPos: number): MentionMatch | null {
  const pos = Math.max(0, Math.min(text.length, caretPos));
  const m = MENTION_QUERY_RE.exec(text.slice(0, pos));
  if (!m) return null;
  const query = m[2] ?? '';
  return { query, start: pos - query.length - 1, end: pos };
}

export function replaceMentionQuery(text: string, match: MentionMatch, botName: string): { next: string; caretPos: number } {
  const inserted = `@${botName} `;
  return { next: `${text.slice(0, match.start)}${inserted}${text.slice(match.end)}`, caretPos: match.start + inserted.length };
}

export function restoreConvDraftFocus(opts: {
  shouldFocus: boolean; restoredText: string; getTextarea: () => HTMLTextAreaElement | undefined;
  isStillCurrent: () => boolean; isOverlayOpen: () => boolean; afterTick: (fn: () => void) => void; onSyncHeight?: () => void;
}): void {
  opts.afterTick(() => {
    const el = opts.getTextarea();
    if (!el || !opts.isStillCurrent()) return;
    const touchTablet = isTouchTabletHost();
    if (opts.shouldFocus && !touchTablet && !opts.isOverlayOpen() && !isEditableElement(document.activeElement)) focusComposerTextarea(el, { moveToEnd: true });
    opts.onSyncHeight?.();
    if (!opts.restoredText) return;
    const scrollToTail = () => {
      const cur = opts.getTextarea();
      if (!cur || !opts.isStillCurrent()) return;
      cur.scrollTop = cur.scrollHeight;
      if (!touchTablet || document.activeElement === cur) safeSetCaret(cur, cur.value.length);
    };
    scrollToTail();
    if (typeof requestAnimationFrame === 'function') requestAnimationFrame(scrollToTail);
  });
}

export function applyTranscriptForConv(opts: {
  targetConvId: number; currentConvId: number; text: string; getDraftText: (convId: number) => string;
  setDraftText: (convId: number, text: string) => void; getTextarea: () => HTMLTextAreaElement | undefined;
  fallbackCaret?: { start: number; end: number } | null;
  isOverlayOpen: () => boolean; afterTick: (fn: () => void) => void; onAfterApply?: (caretPos: number) => void;
}): void {
  const clean = opts.text.trim();
  if (!clean) return;
  const cur = opts.getDraftText(opts.targetConvId);
  if (opts.targetConvId !== opts.currentConvId) {
    opts.setDraftText(opts.targetConvId, spliceTranscriptText(cur, clean).next);
    return;
  }
  const textareaEl = opts.getTextarea();
  const activeEl = typeof document !== 'undefined' ? document.activeElement : null;
  const useCaret = Boolean(textareaEl && !(activeEl && activeEl !== textareaEl && isEditableElement(activeEl)) && !opts.isOverlayOpen());
  const range = useCaret ? readTextareaCaretRange(textareaEl, opts.fallbackCaret ?? null) : null;
  const { next, caretPos } = spliceTranscriptText(cur, clean, range?.start ?? cur.length, range?.end ?? range?.start ?? cur.length);
  opts.setDraftText(opts.targetConvId, next);
  opts.afterTick(() => {
    const el = opts.getTextarea();
    if (useCaret && el && !opts.isOverlayOpen()) {
      const curActive = typeof document !== 'undefined' ? document.activeElement : null;
      if (!isTouchTabletHost() && (!curActive || curActive === el || !isEditableElement(curActive))) {
        focusComposerTextarea(el);
        safeSetCaret(el, caretPos);
      } else if (curActive === el) safeSetCaret(el, caretPos);
    }
    opts.onAfterApply?.(caretPos);
  });
}

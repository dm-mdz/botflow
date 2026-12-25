export interface ComposerAutosizeOptions {
  minHeightPx?: number;
  maxHeightPx?: number;
  maxViewportRatio?: number;
  minCapPx?: number;
  onFlushPendingVoice?: (chunks: string[]) => void;
}

export interface CaretCoords {
  left: number;
  top: number;
  lineHeight: number;
  visible: boolean;
}

export interface ComposerAutosizeHandle {
  syncHeight(): void;
  ensureCaretVisible(opts?: { source: 'typing' | 'paste' | 'prefix' | 'voice'; caretPos?: number }): void;
  measureCaretCoords(caretPos?: number): CaretCoords | null;
  enqueueOrApplyVoice(text: string, applyNow: (text: string) => void): void;
  resetScrollLock(): void;
  readonly isComposing: boolean;
  readonly userScrolledUp: boolean;
  destroy(): void;
}

const MIRROR_STYLE_PROPS = [
  'fontFamily',
  'fontSize',
  'fontWeight',
  'fontStyle',
  'lineHeight',
  'letterSpacing',
  'paddingTop',
  'paddingRight',
  'paddingBottom',
  'paddingLeft',
  'borderTopWidth',
  'borderRightWidth',
  'borderBottomWidth',
  'borderLeftWidth',
  'boxSizing',
  'wordBreak',
  'overflowWrap',
  'tabSize',
] as const;

export function readKeyboardInsetPx(): number {
  if (typeof document === 'undefined' || !document.documentElement) return 0;
  const raw = document.documentElement.style.getPropertyValue('--bf-kb-inset');
  const parsed = Number.parseFloat(raw);
  return Number.isFinite(parsed) && parsed > 0 ? parsed : 0;
}

export function resolveComposerMaxHeightPx(opts?: ComposerAutosizeOptions): number {
  const maxHeightPx = opts?.maxHeightPx ?? 176;
  const maxViewportRatio = opts?.maxViewportRatio ?? 0.28;
  const minCapPx = opts?.minCapPx ?? 96;
  const rawVh = typeof window !== 'undefined' && window.innerHeight > 0 ? window.innerHeight : 900;
  const vh = Math.max(200, rawVh - readKeyboardInsetPx());
  return Math.min(maxHeightPx, Math.max(minCapPx, Math.floor(vh * maxViewportRatio)));
}

export function syncComposerTextareaHeight(
  el: HTMLTextAreaElement,
  opts?: ComposerAutosizeOptions,
  setScrollTop?: (top: number) => void,
): { height: number; overflowing: boolean } {
  const minHeightPx = opts?.minHeightPx ?? 48;
  const cap = resolveComposerMaxHeightPx(opts);
  const prevTop = el.scrollTop;
  el.style.height = 'auto';
  const sh = el.scrollHeight;
  const nextH = Math.max(minHeightPx, Math.min(cap, sh));
  const overflowing = sh > cap;
  el.style.height = `${nextH}px`;
  el.style.overflowY = overflowing ? 'auto' : 'hidden';
  if (setScrollTop) setScrollTop(prevTop);
  else el.scrollTop = prevTop;
  return { height: nextH, overflowing };
}

export function createComposerAutosize(
  el: HTMLTextAreaElement,
  opts: ComposerAutosizeOptions = {},
): ComposerAutosizeHandle {
  let composing = false;
  let scrolledUp = false;
  let programmaticScroll = false;
  let mirrorEl: HTMLDivElement | null = null;
  let pendingVoiceEntries: Array<{ text: string; applyNow: (text: string) => void }> = [];

  const setScrollTopProgrammatic = (nextTop: number): void => {
    if (composing) return;
    programmaticScroll = true;
    try {
      el.scrollTop = Math.max(0, nextTop);
    } finally {
      programmaticScroll = false;
    }
  };

  const ensureMirror = (): HTMLDivElement | null => {
    if (typeof document === 'undefined' || !document.body) return null;
    if (!mirrorEl) {
      mirrorEl = document.createElement('div');
      mirrorEl.setAttribute('aria-hidden', 'true');
      mirrorEl.setAttribute('data-composer-mirror', 'true');
      Object.assign(mirrorEl.style, {
        position: 'fixed',
        top: '-9999px',
        left: '-9999px',
        visibility: 'hidden',
        pointerEvents: 'none',
        overflow: 'hidden',
        whiteSpace: 'pre-wrap',
      });
      document.body.appendChild(mirrorEl);
    }
    const cs = typeof window !== 'undefined' && typeof window.getComputedStyle === 'function'
      ? window.getComputedStyle(el)
      : null;
    if (cs) {
      for (const prop of MIRROR_STYLE_PROPS) {
        (mirrorEl.style as unknown as Record<string, string>)[prop] =
          (cs as unknown as Record<string, string>)[prop] ?? '';
      }
    }
    mirrorEl.style.whiteSpace = 'pre-wrap';
    mirrorEl.style.width = `${el.clientWidth}px`;
    return mirrorEl;
  };

  const syncHeight = (): void => {
    syncComposerTextareaHeight(el, opts, (prevTop) => {
      programmaticScroll = true;
      try {
        el.scrollTop = prevTop;
      } finally {
        programmaticScroll = false;
      }
    });
  };

  const ensureCaretVisible = (
    followOpts: { source: 'typing' | 'paste' | 'prefix' | 'voice'; caretPos?: number } = { source: 'typing' },
  ): void => {
    if (composing) return;
    const pos = followOpts.caretPos ?? el.selectionEnd ?? el.value.length;
    if (pos >= el.value.length) {
      if (followOpts.source === 'voice' && scrolledUp) return;
      setScrollTopProgrammatic(el.scrollHeight);
      return;
    }
    if (el.scrollHeight <= el.clientHeight) return;
    const mirror = ensureMirror();
    if (!mirror || typeof document === 'undefined') return;
    mirror.textContent = el.value.slice(0, pos);
    const marker = document.createElement('span');
    marker.setAttribute('data-caret', 'true');
    marker.textContent = '\u200b';
    mirror.appendChild(marker);
    const caretTop = marker.offsetTop;
    const caretBottom = caretTop + marker.offsetHeight;
    if (caretBottom > el.scrollTop + el.clientHeight - 8) {
      setScrollTopProgrammatic(caretBottom - el.clientHeight + 12);
    } else if (caretTop < el.scrollTop + 4) {
      setScrollTopProgrammatic(Math.max(0, caretTop - 8));
    }
  };

  const measureCaretCoords = (caretPos?: number): CaretCoords | null => {
    const mirror = ensureMirror();
    if (!mirror || typeof document === 'undefined') return null;
    const rawPos = caretPos ?? el.selectionEnd ?? el.value.length;
    const pos = Math.max(0, Math.min(el.value.length, rawPos));
    mirror.textContent = el.value.slice(0, pos);
    const marker = document.createElement('span');
    marker.setAttribute('data-caret', 'true');
    marker.textContent = '\u200b';
    mirror.appendChild(marker);
    const rawLeft = Number.isFinite(marker.offsetLeft) ? marker.offsetLeft : 0;
    const rawTop = (Number.isFinite(marker.offsetTop) ? marker.offsetTop : 0) - el.scrollTop;
    const lh = marker.offsetHeight > 0 ? marker.offsetHeight : 20;
    if (el.clientHeight > 0 && (rawTop < -4 || rawTop + lh > el.clientHeight + 4)) {
      return { left: 0, top: 0, lineHeight: lh, visible: false };
    }
    const maxLeft = el.clientWidth > 0 ? Math.max(4, el.clientWidth - 36) : Math.max(4, rawLeft + 4);
    const left = Math.max(0, Math.min(rawLeft + 4, maxLeft));
    const top = Math.max(0, rawTop + Math.round((lh - 18) / 2));
    return { left, top, lineHeight: lh, visible: true };
  };

  const onScroll = (): void => {
    if (programmaticScroll) return;
    const distFromBottom = el.scrollHeight - el.clientHeight - el.scrollTop;
    if (distFromBottom > 16) scrolledUp = true;
    else if (distFromBottom <= 8) scrolledUp = false;
  };

  const onCompositionStart = (): void => {
    composing = true;
  };

  const onCompositionEnd = (): void => {
    composing = false;
    if (pendingVoiceEntries.length === 0) return;
    const batch = pendingVoiceEntries;
    pendingVoiceEntries = [];
    queueMicrotask(() => {
      if (opts.onFlushPendingVoice) {
        opts.onFlushPendingVoice(batch.map((b) => b.text));
      } else {
        for (const item of batch) {
          item.applyNow(item.text);
        }
      }
      syncHeight();
      ensureCaretVisible({ source: 'voice' });
    });
  };

  const onResize = (): void => {
    syncHeight();
  };

  el.addEventListener('scroll', onScroll, { passive: true });
  el.addEventListener('compositionstart', onCompositionStart);
  el.addEventListener('compositionend', onCompositionEnd);
  if (typeof window !== 'undefined') {
    window.addEventListener('resize', onResize);
    window.addEventListener('bf-keyboard-inset', onResize);
  }

  return {
    syncHeight,
    ensureCaretVisible,
    measureCaretCoords,
    enqueueOrApplyVoice(text: string, applyNow: (chunk: string) => void): void {
      if (composing) {
        pendingVoiceEntries.push({ text, applyNow });
        return;
      }
      applyNow(text);
    },
    resetScrollLock(): void {
      scrolledUp = false;
    },
    get isComposing(): boolean {
      return composing;
    },
    get userScrolledUp(): boolean {
      return scrolledUp;
    },
    destroy(): void {
      el.removeEventListener('scroll', onScroll);
      el.removeEventListener('compositionstart', onCompositionStart);
      el.removeEventListener('compositionend', onCompositionEnd);
      if (typeof window !== 'undefined') {
        window.removeEventListener('resize', onResize);
        window.removeEventListener('bf-keyboard-inset', onResize);
      }
      mirrorEl?.remove();
      mirrorEl = null;
      pendingVoiceEntries = [];
    },
  };
}

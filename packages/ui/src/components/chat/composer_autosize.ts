export interface ComposerAutosizeOptions {
  minHeightPx?: number; maxHeightPx?: number; maxViewportRatio?: number; minCapPx?: number;
  onFlushPendingVoice?: (chunks: string[]) => void;
}
export interface CaretCoords { left: number; top: number; lineHeight: number; visible: boolean; }
export interface ComposerAutosizeHandle {
  syncHeight(): void;
  ensureCaretVisible(opts?: { source: 'typing' | 'paste' | 'prefix' | 'voice'; caretPos?: number; forceFollow?: boolean }): void;
  measureCaretCoords(caretPos?: number): CaretCoords | null;
  enqueueOrApplyVoice(text: string, applyNow: (text: string) => void): void;
  resetScrollLock(): void;
  readonly isComposing: boolean; readonly userScrolledUp: boolean;
  destroy(): void;
}

const MIRROR_STYLE_PROPS = [
  'fontFamily', 'fontSize', 'fontWeight', 'fontStyle', 'lineHeight', 'letterSpacing',
  'paddingTop', 'paddingRight', 'paddingBottom', 'paddingLeft',
  'borderTopWidth', 'borderRightWidth', 'borderBottomWidth', 'borderLeftWidth',
  'boxSizing', 'wordBreak', 'overflowWrap', 'tabSize', 'textIndent',
] as const;

function copyMirrorStyles(cs: CSSStyleDeclaration | null, target: CSSStyleDeclaration): void {
  if (!cs) return;
  const dst = target as unknown as Record<string, string>, src = cs as unknown as Record<string, string>;
  for (const prop of MIRROR_STYLE_PROPS) dst[prop] = src[prop] ?? '';
}

function createOffscreenHeightProbe(): HTMLTextAreaElement | null {
  if (typeof document === 'undefined' || !document.body) return null;
  const probe = document.createElement('textarea');
  probe.setAttribute('aria-hidden', 'true');
  probe.setAttribute('tabindex', '-1');
  probe.setAttribute('data-composer-height-probe', 'true');
  probe.readOnly = true;
  probe.style.cssText = 'position:fixed;top:-9999px;left:-9999px;height:0;min-height:0;max-height:none;margin:0;overflow:hidden;visibility:hidden;pointer-events:none;resize:none;';
  document.body.appendChild(probe);
  return probe;
}

export function measureTextareaScrollHeight(
  el: HTMLTextAreaElement, cs?: CSSStyleDeclaration | null, reusableProbe?: HTMLTextAreaElement | null,
): number {
  const rectW = typeof el.getBoundingClientRect === 'function' ? el.getBoundingClientRect().width : 0;
  const widthPx = rectW > 0 ? rectW : el.clientWidth;
  if (!(widthPx > 0) || typeof document === 'undefined' || !document.body) return el.scrollHeight;
  const probe = reusableProbe ?? createOffscreenHeightProbe();
  if (!probe) return el.scrollHeight;
  const style = cs ?? (typeof window !== 'undefined' && typeof window.getComputedStyle === 'function' ? window.getComputedStyle(el) : null);
  try {
    copyMirrorStyles(style, probe.style);
    if (rectW > 0) probe.style.boxSizing = 'border-box';
    probe.style.width = `${widthPx}px`;
    probe.style.height = '0px';
    probe.value = el.value;
    const probeSh = probe.scrollHeight;
    if (!(probeSh > 0)) return el.scrollHeight;
    const borderY = (Number.parseFloat(style?.borderTopWidth ?? '0') || 0) + (Number.parseFloat(style?.borderBottomWidth ?? '0') || 0);
    return probe.style.boxSizing === 'border-box' ? probeSh + borderY : probeSh;
  } finally {
    if (!reusableProbe) probe.remove();
  }
}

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

function readCssPx(val: string | undefined): number | null {
  if (!val || val === 'none' || val === 'auto') return null;
  const n = Number.parseFloat(val);
  return Number.isFinite(n) && n > 0 ? n : null;
}

export function syncComposerTextareaHeight(
  el: HTMLTextAreaElement, opts?: ComposerAutosizeOptions, setScrollTop?: (top: number) => void, heightProbe?: HTMLTextAreaElement | null,
): { height: number; overflowing: boolean } {
  const cs = typeof window !== 'undefined' && typeof window.getComputedStyle === 'function' ? window.getComputedStyle(el) : null;
  const cssMin = readCssPx(cs?.minHeight), cssMax = readCssPx(cs?.maxHeight);
  const minHeightPx = opts?.minHeightPx ?? (cssMin !== null && cssMin < 48 ? cssMin : 48);
  const baseCap = resolveComposerMaxHeightPx(opts);
  const cap = opts?.maxHeightPx === undefined && cssMax !== null ? Math.min(baseCap, cssMax) : baseCap;
  const prevTop = el.scrollTop, sh = measureTextareaScrollHeight(el, cs, heightProbe);
  const nextH = Math.max(minHeightPx, Math.min(cap, sh)), overflowing = sh > cap;
  const nextHeightPx = `${nextH}px`, nextOverflowY = overflowing ? 'auto' : 'hidden';
  if (el.style.height !== nextHeightPx) el.style.height = nextHeightPx;
  if (el.style.overflowY !== nextOverflowY) el.style.overflowY = nextOverflowY;
  if (el.scrollTop !== prevTop) setScrollTop ? setScrollTop(prevTop) : (el.scrollTop = prevTop);
  return { height: nextH, overflowing };
}

function syncMirrorElement(el: HTMLTextAreaElement, existing: HTMLDivElement | null): HTMLDivElement | null {
  if (typeof document === 'undefined' || !document.body) return null;
  let mirrorEl = existing;
  if (!mirrorEl) {
    mirrorEl = document.createElement('div');
    mirrorEl.setAttribute('aria-hidden', 'true');
    mirrorEl.setAttribute('data-composer-mirror', 'true');
    mirrorEl.style.cssText = 'position:fixed;top:-9999px;left:-9999px;visibility:hidden;pointer-events:none;overflow:hidden;white-space:pre-wrap;';
    document.body.appendChild(mirrorEl);
  }
  const cs = typeof window !== 'undefined' && typeof window.getComputedStyle === 'function' ? window.getComputedStyle(el) : null;
  copyMirrorStyles(cs, mirrorEl.style);
  mirrorEl.style.whiteSpace = 'pre-wrap';
  mirrorEl.style.width = `${el.clientWidth}px`;
  return mirrorEl;
}

function measureCaretMarker(el: HTMLTextAreaElement, mirror: HTMLDivElement, pos: number): { offsetLeft: number; offsetTop: number; offsetHeight: number } {
  mirror.textContent = el.value.slice(0, pos);
  const marker = document.createElement('span');
  marker.setAttribute('data-caret', 'true');
  marker.textContent = '\u200b';
  mirror.appendChild(marker);
  return { offsetLeft: marker.offsetLeft, offsetTop: marker.offsetTop, offsetHeight: marker.offsetHeight };
}

function scrollMirrorCaretIntoView(el: HTMLTextAreaElement, mirror: HTMLDivElement, pos: number, setScrollTop: (nextTop: number) => void): void {
  const m = measureCaretMarker(el, mirror, pos);
  const caretBottom = m.offsetTop + m.offsetHeight;
  if (caretBottom > el.scrollTop + el.clientHeight - 8) setScrollTop(caretBottom - el.clientHeight + 12);
  else if (m.offsetTop < el.scrollTop + 4) setScrollTop(Math.max(0, m.offsetTop - 8));
}

function computeCaretCoords(el: HTMLTextAreaElement, mirror: HTMLDivElement, caretPos?: number): CaretCoords {
  const rawPos = caretPos ?? el.selectionEnd ?? el.value.length;
  const pos = Math.max(0, Math.min(el.value.length, rawPos));
  const m = measureCaretMarker(el, mirror, pos);
  const rawLeft = Number.isFinite(m.offsetLeft) ? m.offsetLeft : 0;
  const rawTop = (Number.isFinite(m.offsetTop) ? m.offsetTop : 0) - el.scrollTop;
  const lh = m.offsetHeight > 0 ? m.offsetHeight : 20;
  if (el.clientHeight > 0 && (rawTop < -4 || rawTop + lh > el.clientHeight + 4)) {
    return { left: 0, top: 0, lineHeight: lh, visible: false };
  }
  const maxLeft = el.clientWidth > 0 ? Math.max(4, el.clientWidth - 36) : Math.max(4, rawLeft + 4);
  const left = Math.max(0, Math.min(rawLeft + 4, maxLeft));
  const top = Math.max(0, rawTop + Math.round((lh - 18) / 2));
  return { left, top, lineHeight: lh, visible: true };
}

export function createComposerAutosize(el: HTMLTextAreaElement, opts: ComposerAutosizeOptions = {}): ComposerAutosizeHandle {
  let [composing, scrolledUp, programmaticScroll] = [false, false, false];
  let mirrorEl: HTMLDivElement | null = null;
  let heightProbeEl: HTMLTextAreaElement | null = null;
  let pendingVoiceEntries: Array<{ text: string; applyNow: (text: string) => void }> = [];

  const runProgrammaticScroll = (nextTop: number): void => {
    programmaticScroll = true;
    try { el.scrollTop = nextTop; } finally { programmaticScroll = false; }
  };
  const setScrollTopProgrammatic = (nextTop: number): void => { if (!composing) runProgrammaticScroll(Math.max(0, nextTop)); };
  const ensureMirror = (): HTMLDivElement | null => (mirrorEl = syncMirrorElement(el, mirrorEl));
  const ensureHeightProbe = (): HTMLTextAreaElement | null => (!heightProbeEl?.isConnected ? (heightProbeEl = createOffscreenHeightProbe()) : heightProbeEl);
  const syncHeight = (): void => { syncComposerTextareaHeight(el, opts, runProgrammaticScroll, ensureHeightProbe()); };
  const ensureCaretVisible = (
    followOpts: { source: 'typing' | 'paste' | 'prefix' | 'voice'; caretPos?: number; forceFollow?: boolean } = { source: 'typing' },
  ): void => {
    if (composing) return;
    const pos = followOpts.caretPos ?? el.selectionEnd ?? el.value.length;
    if (pos >= Math.max(0, el.value.length - 1)) {
      if (followOpts.source === 'voice' && scrolledUp && !followOpts.forceFollow) return;
      if (followOpts.forceFollow) scrolledUp = false;
      setScrollTopProgrammatic(el.scrollHeight);
      return;
    }
    if (el.scrollHeight <= el.clientHeight) return;
    const mirror = ensureMirror();
    if (mirror && typeof document !== 'undefined') scrollMirrorCaretIntoView(el, mirror, pos, setScrollTopProgrammatic);
  };
  const measureCaretCoords = (caretPos?: number): CaretCoords | null => {
    const mirror = ensureMirror();
    return mirror && typeof document !== 'undefined' ? computeCaretCoords(el, mirror, caretPos) : null;
  };
  const onScroll = (): void => {
    if (programmaticScroll) return;
    const distFromBottom = el.scrollHeight - el.clientHeight - el.scrollTop;
    if (distFromBottom > 16) scrolledUp = true;
    else if (distFromBottom <= 8) scrolledUp = false;
  };
  const onCompositionStart = (): void => { composing = true; };
  const onCompositionEnd = (): void => {
    composing = false;
    if (pendingVoiceEntries.length === 0) return;
    const batch = pendingVoiceEntries;
    pendingVoiceEntries = [];
    queueMicrotask(() => {
      if (opts.onFlushPendingVoice) opts.onFlushPendingVoice(batch.map((b) => b.text));
      else for (const item of batch) item.applyNow(item.text);
      syncHeight();
      ensureCaretVisible({ source: 'voice' });
    });
  };
  const onResize = (): void => { syncHeight(); };

  el.addEventListener('scroll', onScroll, { passive: true });
  el.addEventListener('compositionstart', onCompositionStart);
  el.addEventListener('compositionend', onCompositionEnd);
  if (typeof window !== 'undefined') {
    window.addEventListener('resize', onResize);
    window.addEventListener('bf-keyboard-inset', onResize);
  }

  return {
    syncHeight, ensureCaretVisible, measureCaretCoords,
    enqueueOrApplyVoice(text: string, applyNow: (chunk: string) => void): void {
      if (composing) pendingVoiceEntries.push({ text, applyNow });
      else applyNow(text);
    },
    resetScrollLock(): void { scrolledUp = false; },
    get isComposing(): boolean { return composing; },
    get userScrolledUp(): boolean { return scrolledUp; },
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
      heightProbeEl?.remove();
      heightProbeEl = null;
      pendingVoiceEntries = [];
    },
  };
}

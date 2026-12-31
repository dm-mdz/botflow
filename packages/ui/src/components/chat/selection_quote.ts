import { isTouchTabletHost } from '../../app/host_platform_adapter';

export interface SelectionRectLike {
  top: number;
  bottom: number;
  left: number;
  right: number;
  width: number;
  height: number;
}

export interface SelectionQuoteTarget {
  selectedText: string;
  msgId: number;
  senderName: string;
  x: number;
  y: number;
  placement: 'above' | 'below';
  rect: SelectionRectLike;
}

export interface ClampPillTouchOptions {
  isTouch?: boolean;
  kbInset?: number;
  safeTop?: number;
  avoidRect?: SelectionRectLike | null;
}

const DEFAULT_PILL_WIDTH = 184;
const CONSERVATIVE_PILL_WIDTH = 224;
const DEFAULT_PILL_HEIGHT = 34;
const TOUCH_PILL_HEIGHT = 42;
const VIEWPORT_EDGE_PAD = 8;
const TOP_VIEWPORT_MIN_PAD_PX = 10;
const AVOID_RECT_PAD_PX = 4;
const PILL_GAP_PX = 8;
const TOUCH_BELOW_GAP_PX = 26;
const TOUCH_ABOVE_GAP_PX = 64;
const TOUCH_COMPOSER_SAFE_PX = 88;
const DESKTOP_SELECTION_DEBOUNCE_MS = 35;
const TOUCH_SELECTION_DEBOUNCE_MS = 140;
const FOOTER_AVOID_SELECTOR = '.bf-bubble-footer, .bf-bubble-actions, .bf-msg-foot';
const EXCLUDED_SELECTION_SELECTOR =
  'textarea, input, select, [contenteditable="true"], [data-testid="composer-bar"], [data-testid="selection-quote-pill"]';

export function isMacPlatform(
  nav?: Pick<Navigator, 'platform' | 'userAgent'> | null,
): boolean {
  if (
    typeof window !== 'undefined' &&
    (window as { bfHost?: { windowChromeStyle?: string } }).bfHost?.windowChromeStyle === 'mac'
  ) {
    return true;
  }
  const source = nav ?? (typeof navigator !== 'undefined' ? navigator : null);
  if (!source) return false;
  const probe = `${source.platform ?? ''} ${source.userAgent ?? ''}`;
  return /Mac|iPhone|iPad|iPod/i.test(probe);
}

export function getSelectionQuoteShortcutHint(macOverride?: boolean): string {
  const isMac = macOverride !== undefined ? macOverride : isMacPlatform();
  return isMac ? '⌘L' : 'Ctrl+L';
}

export function formatPartialQuoteSnippet(text: string, maxLen = 240): string {
  const compact = (text || '').replace(/\s+/g, ' ').trim();
  if (!compact) return '';
  return compact.length > maxLen ? `${compact.slice(0, maxLen)}…` : compact;
}

function readCssPxVar(name: string): number {
  if (typeof document === 'undefined' || typeof getComputedStyle !== 'function') return 0;
  try {
    const raw = getComputedStyle(document.documentElement).getPropertyValue(name).trim();
    const parsed = Number.parseFloat(raw);
    return Number.isFinite(parsed) && parsed > 0 ? parsed : 0;
  } catch {
    return 0;
  }
}

function pillOverlapsAvoidRect(
  x: number,
  y: number,
  pillW: number,
  pillH: number,
  avoidRect: SelectionRectLike | null | undefined,
): boolean {
  if (!avoidRect || avoidRect.width <= 0 || avoidRect.height <= 0) return false;
  const effW = Math.max(pillW, CONSERVATIVE_PILL_WIDTH);
  const pLeft = x - AVOID_RECT_PAD_PX;
  const pRight = x + effW + AVOID_RECT_PAD_PX;
  const pTop = y - AVOID_RECT_PAD_PX;
  const pBottom = y + pillH + AVOID_RECT_PAD_PX;
  return (
    pLeft < avoidRect.right &&
    pRight > avoidRect.left &&
    pTop < avoidRect.bottom &&
    pBottom > avoidRect.top
  );
}

export function clampPillPosition(
  rect: SelectionRectLike,
  viewport?: { width: number; height: number },
  pillSize?: { width: number; height: number },
  touchOpts?: ClampPillTouchOptions,
): { x: number; y: number; placement: 'above' | 'below' } {
  const vw =
    viewport?.width ?? (typeof window !== 'undefined' && window.innerWidth > 0 ? window.innerWidth : 1280);
  const vh =
    viewport?.height ?? (typeof window !== 'undefined' && window.innerHeight > 0 ? window.innerHeight : 800);
  const isTouch = touchOpts?.isTouch ?? isTouchTabletHost();
  const pillW = pillSize?.width ?? DEFAULT_PILL_WIDTH;
  const pillH = pillSize?.height ?? (isTouch ? TOUCH_PILL_HEIGHT : DEFAULT_PILL_HEIGHT);
  const avoidRect = touchOpts?.avoidRect ?? null;

  const centerX = rect.left + rect.width / 2;
  const maxX = Math.max(VIEWPORT_EDGE_PAD, vw - pillW - VIEWPORT_EDGE_PAD);
  const x = Math.round(Math.min(maxX, Math.max(VIEWPORT_EDGE_PAD, centerX - pillW / 2)));

  if (isTouch) {
    const kbInset = touchOpts?.kbInset ?? readCssPxVar('--bf-kb-inset');
    const safeTop = touchOpts?.safeTop ?? 0;
    const minTop = Math.max(safeTop + TOP_VIEWPORT_MIN_PAD_PX, VIEWPORT_EDGE_PAD);
    const bottomLimit = Math.max(minTop + pillH, vh - kbInset - TOUCH_COMPOSER_SAFE_PX);
    const belowY = Math.round(Math.max(minTop, rect.bottom + TOUCH_BELOW_GAP_PX));
    if (
      belowY + pillH <= bottomLimit &&
      !pillOverlapsAvoidRect(x, belowY, pillW, pillH, avoidRect)
    ) {
      return {
        x,
        y: belowY,
        placement: 'below',
      };
    }
    const aboveY = rect.top - TOUCH_ABOVE_GAP_PX - pillH;
    return {
      x,
      y: Math.round(Math.max(minTop, Math.min(bottomLimit - pillH, aboveY))),
      placement: 'above',
    };
  }

  const minTop = TOP_VIEWPORT_MIN_PAD_PX;
  const belowY = Math.round(Math.max(minTop, rect.bottom + PILL_GAP_PX));
  if (
    belowY + pillH <= vh - VIEWPORT_EDGE_PAD &&
    !pillOverlapsAvoidRect(x, belowY, pillW, pillH, avoidRect)
  ) {
    return {
      x,
      y: belowY,
      placement: 'below',
    };
  }
  const aboveY = rect.top - PILL_GAP_PX - pillH;
  return {
    x,
    y: Math.round(Math.max(minTop, Math.min(vh - pillH - VIEWPORT_EDGE_PAD, aboveY))),
    placement: 'above',
  };
}

function toElement(node: Node | null | undefined): HTMLElement | null {
  if (!node) return null;
  return node.nodeType === 1 ? (node as HTMLElement) : node.parentElement;
}

function isExcludedElement(el: HTMLElement | null): boolean {
  if (!el) return false;
  return Boolean(el.closest(EXCLUDED_SELECTION_SELECTOR));
}

function toPlainRect(raw: DOMRect | SelectionRectLike): SelectionRectLike {
  return {
    top: Number.isFinite(raw.top) ? raw.top : 0,
    bottom: Number.isFinite(raw.bottom) ? raw.bottom : 0,
    left: Number.isFinite(raw.left) ? raw.left : 0,
    right: Number.isFinite(raw.right) ? raw.right : 0,
    width: Number.isFinite(raw.width) ? raw.width : 0,
    height: Number.isFinite(raw.height) ? raw.height : 0,
  };
}

export function extractBubbleSelection(
  container: HTMLElement | null | undefined,
  selOverride?: Selection | null,
): SelectionQuoteTarget | null {
  if (!container) return null;
  const sel =
    selOverride !== undefined
      ? selOverride
      : typeof window !== 'undefined'
        ? (window.getSelection?.() ?? null)
        : null;
  if (!sel || sel.isCollapsed || sel.rangeCount === 0) return null;

  const selectedText = sel.toString().trim();
  if (!selectedText) return null;

  let range: Range;
  try {
    range = sel.getRangeAt(0);
  } catch {
    return null;
  }

  const startEl = toElement(range.startContainer);
  const endEl = toElement(range.endContainer);
  const anchorEl = toElement(sel.anchorNode);
  const focusEl = toElement(sel.focusNode);

  if (
    isExcludedElement(startEl) ||
    isExcludedElement(endEl) ||
    isExcludedElement(anchorEl) ||
    isExcludedElement(focusEl)
  ) {
    return null;
  }

  const startBody = startEl?.closest<HTMLElement>('.bf-bubble-body') ?? null;
  const endBody = endEl?.closest<HTMLElement>('.bf-bubble-body') ?? null;
  const bodyEl = startBody ?? endBody;
  if (!bodyEl || !container.contains(bodyEl)) return null;

  const msgEl =
    bodyEl.closest<HTMLElement>('[data-msg-id]') ??
    startEl?.closest<HTMLElement>('[data-msg-id]') ??
    null;
  const rawId = Number(msgEl?.dataset.msgId ?? '');
  const msgId = Number.isSafeInteger(rawId) && rawId > 0 ? rawId : -1;
  const senderName =
    msgEl?.dataset.senderName?.trim() ||
    msgEl?.querySelector<HTMLElement>('.bf-bubble-sender, .bf-sender')?.textContent?.trim() ||
    '';

  let rawRect: SelectionRectLike =
    typeof range.getBoundingClientRect === 'function'
      ? toPlainRect(range.getBoundingClientRect())
      : toPlainRect(bodyEl.getBoundingClientRect());
  if (rawRect.width === 0 && rawRect.height === 0 && typeof range.getClientRects === 'function') {
    const rects = range.getClientRects();
    if (rects && rects.length > 0 && rects[0]) {
      rawRect = toPlainRect(rects[0]);
    }
  }
  if (rawRect.width === 0 && rawRect.height === 0) {
    rawRect = toPlainRect(bodyEl.getBoundingClientRect());
  }

  let avoidRect: SelectionRectLike | null = null;
  const footerEl = msgEl?.querySelector<HTMLElement>(FOOTER_AVOID_SELECTOR) ?? null;
  if (footerEl && typeof footerEl.getBoundingClientRect === 'function') {
    const footerRect = toPlainRect(footerEl.getBoundingClientRect());
    if (footerRect.width > 0 && footerRect.height > 0) {
      avoidRect = footerRect;
    }
  }

  const pos = clampPillPosition(
    rawRect,
    undefined,
    undefined,
    avoidRect ? { avoidRect } : undefined,
  );
  return {
    selectedText,
    msgId,
    senderName,
    x: pos.x,
    y: pos.y,
    placement: pos.placement,
    rect: rawRect,
  };
}

export interface SelectionQuoteControllerOptions {
  containerEl: HTMLElement;
  isActive: () => boolean;
  getCurrentTarget: () => SelectionQuoteTarget | null;
  onChange: (next: SelectionQuoteTarget | null) => void;
  onTriggerShortcut: (target: SelectionQuoteTarget) => void;
  onDismiss: () => void;
}

export function attachSelectionQuoteController(
  opts: SelectionQuoteControllerOptions,
): () => void {
  const { containerEl } = opts;
  let debounceTimer: ReturnType<typeof setTimeout> | null = null;

  const clearDebounce = (): void => {
    if (debounceTimer !== null) {
      clearTimeout(debounceTimer);
      debounceTimer = null;
    }
  };

  const syncNow = (): void => {
    clearDebounce();
    if (!opts.isActive()) {
      opts.onChange(null);
      return;
    }
    opts.onChange(extractBubbleSelection(containerEl));
  };

  const onSelectionChange = (): void => {
    if (!opts.isActive()) {
      clearDebounce();
      opts.onChange(null);
      return;
    }
    const sel = typeof window !== 'undefined' ? window.getSelection?.() : null;
    if (!sel || sel.isCollapsed || !sel.toString().trim()) {
      clearDebounce();
      opts.onChange(null);
      return;
    }
    clearDebounce();
    const delayMs = isTouchTabletHost()
      ? TOUCH_SELECTION_DEBOUNCE_MS
      : DESKTOP_SELECTION_DEBOUNCE_MS;
    debounceTimer = setTimeout(() => {
      debounceTimer = null;
      syncNow();
    }, delayMs);
  };

  const onScroll = (): void => {
    clearDebounce();
    if (opts.getCurrentTarget() !== null) {
      opts.onDismiss();
    }
  };

  const onOutsidePress = (ev: Event): void => {
    const target = toElement(ev.target as Node | null);
    if (target?.closest('[data-testid="selection-quote-pill"]')) return;
    clearDebounce();
    if (opts.getCurrentTarget() !== null) {
      opts.onDismiss();
    }
  };

  const onSettleTouch = (ev: Event): void => {
    const target = toElement(ev.target as Node | null);
    if (target?.closest('[data-testid="selection-quote-pill"]')) return;
    syncNow();
  };

  const onWindowKeyDown = (ev: KeyboardEvent): void => {
    if (ev.isComposing || !opts.isActive()) return;
    if (ev.key === 'Escape' && opts.getCurrentTarget() !== null) {
      ev.preventDefault();
      clearDebounce();
      opts.onDismiss();
      return;
    }
    if (
      (ev.ctrlKey || ev.metaKey) &&
      !ev.altKey &&
      !ev.shiftKey &&
      ev.key.toLowerCase() === 'l'
    ) {
      const hit = opts.getCurrentTarget() ?? extractBubbleSelection(containerEl);
      if (hit) {
        ev.preventDefault();
        clearDebounce();
        opts.onTriggerShortcut(hit);
      }
    }
  };

  containerEl.addEventListener('mouseup', syncNow);
  containerEl.addEventListener('keyup', syncNow);
  containerEl.addEventListener('scroll', onScroll, { capture: true, passive: true });
  document.addEventListener('selectionchange', onSelectionChange);
  document.addEventListener('mousedown', onOutsidePress);
  document.addEventListener('pointerdown', onOutsidePress);
  document.addEventListener('touchend', onSettleTouch, { passive: true });
  document.addEventListener('pointerup', onSettleTouch, { passive: true });
  window.addEventListener('keydown', onWindowKeyDown, true);
  window.addEventListener('resize', onScroll);

  return () => {
    clearDebounce();
    containerEl.removeEventListener('mouseup', syncNow);
    containerEl.removeEventListener('keyup', syncNow);
    containerEl.removeEventListener('scroll', onScroll, { capture: true });
    document.removeEventListener('selectionchange', onSelectionChange);
    document.removeEventListener('mousedown', onOutsidePress);
    document.removeEventListener('pointerdown', onOutsidePress);
    document.removeEventListener('touchend', onSettleTouch);
    document.removeEventListener('pointerup', onSettleTouch);
    window.removeEventListener('keydown', onWindowKeyDown, true);
    window.removeEventListener('resize', onScroll);
  };
}

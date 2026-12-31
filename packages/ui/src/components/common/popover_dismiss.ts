export interface PopoverDismissOptions {
  /** Unique identifier for sibling mutual exclusion. */
  id: string;
  /** Returns DOM nodes considered "inside" (the popover element and its trigger button). */
  getInsideElements: () => ReadonlyArray<Node | null | undefined>;
  /** Called when an outside pointer/click or Escape should dismiss this popover. */
  onClose: () => void;
  /** Optional guard; returning true suppresses dismissal (e.g. while a child menu or drag is active). */
  shouldIgnore?: (ev: Event) => boolean;
}

const activeDismissers = new Map<string, () => void>();

/**
 * Closes all currently open registered popovers except `exceptId` (if provided).
 */
export function dismissAllPopovers(exceptId?: string): void {
  for (const [id, close] of Array.from(activeDismissers.entries())) {
    if (id !== exceptId) {
      close();
    }
  }
}

/**
 * Attaches capture-phase document outside-click/pointerdown and window Escape listeners
 * for a floating popover, and automatically closes any other open sibling popovers.
 *
 * Returns a cleanup function suitable for returning from a Svelte `$effect`.
 */
export function attachPopoverDismiss(opts: PopoverDismissOptions): () => void {
  dismissAllPopovers(opts.id);
  activeDismissers.set(opts.id, opts.onClose);

  if (typeof document === 'undefined' || typeof window === 'undefined') {
    return () => {
      if (activeDismissers.get(opts.id) === opts.onClose) {
        activeDismissers.delete(opts.id);
      }
    };
  }

  let closed = false;
  const triggerClose = (): void => {
    if (closed) return;
    closed = true;
    opts.onClose();
  };

  const isInside = (target: EventTarget | null): boolean => {
    if (!(target instanceof Node)) return false;
    const els = opts.getInsideElements();
    for (const el of els) {
      if (el && el.contains(target)) return true;
    }
    return false;
  };

  const handleOutsideEvent = (ev: Event): void => {
    if (closed) return;
    if (opts.shouldIgnore?.(ev)) return;
    if (!isInside(ev.target)) {
      triggerClose();
    }
  };

  const handleKeyDown = (ev: KeyboardEvent): void => {
    if (closed || ev.key !== 'Escape') return;
    if (opts.shouldIgnore?.(ev)) return;
    ev.preventDefault();
    triggerClose();
  };

  document.addEventListener('pointerdown', handleOutsideEvent, true);
  document.addEventListener('mousedown', handleOutsideEvent, true);
  document.addEventListener('click', handleOutsideEvent, true);
  window.addEventListener('keydown', handleKeyDown);

  return () => {
    closed = true;
    document.removeEventListener('pointerdown', handleOutsideEvent, true);
    document.removeEventListener('mousedown', handleOutsideEvent, true);
    document.removeEventListener('click', handleOutsideEvent, true);
    window.removeEventListener('keydown', handleKeyDown);
    if (activeDismissers.get(opts.id) === opts.onClose) {
      activeDismissers.delete(opts.id);
    }
  };
}

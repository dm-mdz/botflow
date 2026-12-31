type VisibilityCallback = (visible: boolean) => void;

const callbacks = new WeakMap<Element, VisibilityCallback>();
let sharedObserver: IntersectionObserver | null = null;
let observedCount = 0;

function ensureObserver(): IntersectionObserver | null {
  if (typeof IntersectionObserver === 'undefined') return null;
  if (!sharedObserver) {
    sharedObserver = new IntersectionObserver(
      (entries) => {
        for (const entry of entries) {
          const cb = callbacks.get(entry.target);
          if (cb) cb(entry.isIntersecting);
        }
      },
      { rootMargin: '0px', threshold: 0 },
    );
  }
  return sharedObserver;
}

/**
 * BF-713: Single shared IntersectionObserver for pausing off-viewport active BotAvatar animations.
 * - 0 timers / 0 rAF; only observes `busy` / `thinking` avatars.
 * - Auto-disconnects when the observed count drops to 0.
 * - Gracefully treats elements as visible when IntersectionObserver is unavailable (e.g. jsdom).
 */
export function observeAvatarVisibility(el: Element, onVisible: VisibilityCallback): () => void {
  const observer = ensureObserver();
  if (!observer) {
    onVisible(true);
    return () => undefined;
  }
  let active = true;
  callbacks.set(el, onVisible);
  observer.observe(el);
  observedCount += 1;

  return () => {
    if (!active) return;
    active = false;
    callbacks.delete(el);
    if (sharedObserver) {
      sharedObserver.unobserve(el);
      observedCount = Math.max(0, observedCount - 1);
      if (observedCount === 0) {
        sharedObserver.disconnect();
        sharedObserver = null;
      }
    }
  };
}

export function getObservedAvatarCountForDiag(): number {
  return observedCount;
}

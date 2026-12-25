const SPLASH_ID = 'bf-boot-splash';
const CLEANUP_FALLBACK_MS = 220;

/**
 * BF-356: Dismiss the zero-delay first-frame boot splash immediately after Svelte hydration.
 * Never introduces any artificial pre-dismiss delay.
 */
export function dismissBootSplash(doc: Document | null = typeof document !== 'undefined' ? document : null): boolean {
  if (!doc) return false;
  const splash = doc.getElementById(SPLASH_ID);
  if (!splash) return false;
  if (splash.classList.contains('is-hidden')) return true;

  splash.classList.add('is-hidden');
  let removed = false;
  const removeNode = (): void => {
    if (removed) return;
    removed = true;
    splash.remove();
  };
  splash.addEventListener('transitionend', removeNode, { once: true });
  setTimeout(removeNode, CLEANUP_FALLBACK_MS);
  return true;
}

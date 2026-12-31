const SPLASH_ID = 'bf-boot-splash';
const CLEANUP_FALLBACK_MS = 220;
export const BOOT_SPLASH_EXIT_MS = 240;
export const BOOT_SPLASH_FALLBACK_MS = 2500;

export interface BootSplashReadinessInput {
  readonly mounted: boolean;
  readonly controlOnly: boolean;
  readonly hasAuthToken: boolean;
  readonly pairGuideOpen: boolean;
  readonly hasWorkspaceData: boolean;
  readonly coreState: string;
  readonly fallbackElapsed: boolean;
}

interface BootSplashWindow extends Window {
  __bfBootSplashExit?: (() => void) | null;
}

let activeReadinessGates = 0;
let activeExitHook: (() => void) | null = null;

/** Registers optional portal-splash exit collapse hook; returns idempotent unregister fn. */
export function registerBootSplashExitHook(hook: (() => void) | null): () => void {
  activeExitHook = hook;
  return () => {
    if (activeExitHook === hook) activeExitHook = null;
  };
}

/** Pure BF-819 startup readiness predicate (ZERO artificial fixed sleep). */
export function evaluateBootSplashReadiness(input: BootSplashReadinessInput): boolean {
  if (input.fallbackElapsed) return true;
  if (!input.mounted) return false;
  if (input.controlOnly && !input.hasAuthToken) return input.pairGuideOpen;
  if (input.hasWorkspaceData) return true;
  return input.coreState === 'stopped' || input.coreState === 'tripped';
}

/** Defers main.ts auto-dismiss while App.svelte waits for real readiness (BF-356/BF-819). */
export function claimBootSplashReadinessGate(): () => void {
  activeReadinessGates += 1;
  let released = false;
  return () => {
    if (released) return;
    released = true;
    activeReadinessGates = Math.max(0, activeReadinessGates - 1);
  };
}

/** Dismisses boot splash immediately (0ms delay), triggering <=240ms elastic portal collapse. */
export function dismissBootSplash(doc?: Document | null): boolean {
  const isAutoBootstrapCall = doc === undefined;
  if (isAutoBootstrapCall && activeReadinessGates > 0) return false;
  const targetDoc = doc === undefined ? (typeof document !== 'undefined' ? document : null) : doc;
  if (!targetDoc) return false;
  const splash = targetDoc.getElementById(SPLASH_ID);
  if (!splash) return false;
  if (splash.classList.contains('is-hidden')) return true;

  splash.classList.add('is-hidden');
  let removed = false;
  const removeNode = (): void => {
    if (removed) return;
    removed = true;
    splash.remove();
  };

  const win = (targetDoc.defaultView ?? (typeof window !== 'undefined' ? window : null)) as BootSplashWindow | null;
  const exitHook = activeExitHook ?? (win?.__bfBootSplashExit ?? null);
  if (exitHook && typeof document !== 'undefined' && targetDoc === document) {
    try {
      exitHook();
    } catch (err) {
      void err;
    }
    setTimeout(removeNode, BOOT_SPLASH_EXIT_MS);
    return true;
  }

  splash.addEventListener('transitionend', removeNode, { once: true });
  setTimeout(removeNode, CLEANUP_FALLBACK_MS);
  return true;
}

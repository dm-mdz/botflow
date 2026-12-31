/**
 * BF-768 / BF-793: iPad / WebKit single-source keyboard avoidance helper.
 * - Listens to `bf-keyboard-inset` CustomEvent (native keyboardWillChangeFrame /
 *   keyboardDidChangeFrame final frames, e.g. iPad landscape Dictation docking) in
 *   addition to MutationObserver, visualViewport, resize, and orientationchange.
 * - When `document.documentElement.dataset.bfNativeKbOwner === '1'`, native
 *   `--bf-kb-inset` (falling back to `--bf-kb-height`) is the SOLE source of truth:
 *   `fallbackKbPx` is strictly `0` even when native inset is `0` (zero double-lift
 *   or visualViewport occlusion race).
 * - On non-native hosts, falls back to `window.visualViewport` when CSS inset is `0`.
 */

export interface KeyboardAvoidanceState {
  readonly cssKbPx: number;
  readonly fallbackKbPx: number;
  readonly effectiveKbPx: number;
}

const VISUAL_VIEWPORT_MIN_KB_PX = 40;

export function parseCssPx(raw: string | null | undefined): number {
  if (!raw) return 0;
  const n = Number.parseFloat(raw.trim());
  return Number.isFinite(n) && n > 0 ? Math.round(n) : 0;
}

export function isNativeKeyboardOwner(): boolean {
  if (typeof document === 'undefined') return false;
  return document.documentElement?.dataset?.bfNativeKbOwner === '1';
}

function readCssVarPx(el: HTMLElement | null | undefined, varName: string): number {
  if (!el || typeof window === 'undefined') return 0;
  const inlineOwn = parseCssPx(el.style?.getPropertyValue(varName));
  if (inlineOwn > 0) return inlineOwn;
  const appHost = el.closest<HTMLElement>('.bf-app');
  const hostVal = appHost ? parseCssPx(appHost.style?.getPropertyValue(varName)) : 0;
  if (hostVal > 0) return hostVal;
  const rootRaw = document.documentElement.style.getPropertyValue(varName).trim();
  if (rootRaw) return parseCssPx(rootRaw);
  return typeof window.getComputedStyle === 'function' ? parseCssPx(window.getComputedStyle(el).getPropertyValue(varName)) : 0;
}

export function readCssKeyboardHeightPx(el: HTMLElement | null | undefined): number {
  const nativeInset = readCssVarPx(el, '--bf-kb-inset');
  if (nativeInset > 0) return nativeInset;
  if (isNativeKeyboardOwner()) {
    // When native owns keyboard geometry and --bf-kb-inset is explicitly set to 0px,
    // respect 0px if --bf-kb-height is also 0; otherwise honor legacy --bf-kb-height.
    return readCssVarPx(el, '--bf-kb-height');
  }
  return readCssVarPx(el, '--bf-kb-height');
}

export function readVisualViewportKeyboardInsetPx(): number {
  if (typeof window === 'undefined') return 0;
  const vv = window.visualViewport;
  if (!vv || typeof vv.height !== 'number' || vv.height <= 0) return 0;
  const layoutH = window.innerHeight || document.documentElement?.clientHeight || 0;
  if (layoutH <= 0) return 0;
  const rawInset = Math.round(
    layoutH - vv.height - (typeof vv.offsetTop === 'number' ? vv.offsetTop : 0),
  );
  return rawInset >= VISUAL_VIEWPORT_MIN_KB_PX ? rawInset : 0;
}

function parseNativeEventInsetPx(ev: Event): number | null {
  const detail = (ev as CustomEvent<Record<string, unknown> | number | null>).detail;
  if (typeof detail === 'number' && Number.isFinite(detail)) {
    return detail > 0 ? Math.round(detail) : 0;
  }
  if (!detail || typeof detail !== 'object') return null;
  for (const key of ['insetPx', 'keyboardHeight', 'height', 'kbInset', 'inset']) {
    const val = detail[key];
    if (typeof val === 'number' && Number.isFinite(val)) {
      return val > 0 ? Math.round(val) : 0;
    }
    if (typeof val === 'string') {
      const parsed = Number.parseFloat(val);
      if (Number.isFinite(parsed)) return parsed > 0 ? Math.round(parsed) : 0;
    }
  }
  return null;
}

export function computeKeyboardAvoidanceState(
  el: HTMLElement | null | undefined,
  nativeEventInsetPx?: number | null,
): KeyboardAvoidanceState {
  const nativeOwned = isNativeKeyboardOwner();
  const cssVal = readCssKeyboardHeightPx(el);
  const cssKbPx =
    typeof nativeEventInsetPx === 'number' && nativeEventInsetPx >= 0
      ? cssVal > 0 && nativeEventInsetPx > 0
        ? Math.max(cssVal, nativeEventInsetPx)
        : nativeEventInsetPx
      : cssVal;
  if (nativeOwned) {
    return {
      cssKbPx,
      fallbackKbPx: 0,
      effectiveKbPx: cssKbPx,
    };
  }
  const vvInset = readVisualViewportKeyboardInsetPx();
  const fallbackKbPx = cssKbPx > 0 ? 0 : vvInset;
  return {
    cssKbPx,
    fallbackKbPx,
    effectiveKbPx: Math.max(cssKbPx, fallbackKbPx),
  };
}

export function attachKeyboardAvoidance(
  el: HTMLElement,
  onUpdate: (state: KeyboardAvoidanceState, grew: boolean) => void,
): () => void {
  if (typeof window === 'undefined') return () => undefined;

  let prevEffective = -1;
  let prevFallback = -1;
  let prevNativeOwned = false;

  const commit = (next: KeyboardAvoidanceState): void => {
    const curNativeOwned = isNativeKeyboardOwner();
    if (
      next.effectiveKbPx === prevEffective &&
      next.fallbackKbPx === prevFallback &&
      curNativeOwned === prevNativeOwned
    ) {
      return;
    }
    const grew = prevEffective >= 0 && next.effectiveKbPx > prevEffective;
    prevEffective = next.effectiveKbPx;
    prevFallback = next.fallbackKbPx;
    prevNativeOwned = curNativeOwned;
    onUpdate(next, grew);
  };

  const sync = (): void => {
    commit(computeKeyboardAvoidanceState(el));
  };

  const handleNativeInsetEvent = (ev: Event): void => {
    const detailPx = parseNativeEventInsetPx(ev);
    commit(computeKeyboardAvoidanceState(el, detailPx));
  };

  const handleOrientationChange = (): void => {
    commit(computeKeyboardAvoidanceState(el));
  };

  sync();

  const vv = window.visualViewport;
  vv?.addEventListener('resize', sync);
  vv?.addEventListener('scroll', sync);
  window.addEventListener('resize', sync);
  window.addEventListener('orientationchange', handleOrientationChange);
  window.addEventListener('bf-keyboard-inset', handleNativeInsetEvent);
  document.addEventListener('bf-keyboard-inset', handleNativeInsetEvent);

  let mo: MutationObserver | null = null;
  if (typeof MutationObserver !== 'undefined') {
    mo = new MutationObserver(sync);
    const observeOpts: MutationObserverInit = {
      attributes: true,
      attributeFilter: ['style', 'data-bf-native-kb-owner', 'data-kb-open'],
    };
    mo.observe(el, observeOpts);
    const appHost = el.closest<HTMLElement>('.bf-app');
    if (appHost && appHost !== el) mo.observe(appHost, observeOpts);
    if (document.documentElement !== el && document.documentElement !== appHost) {
      mo.observe(document.documentElement, observeOpts);
    }
  }

  return () => {
    vv?.removeEventListener('resize', sync);
    vv?.removeEventListener('scroll', sync);
    window.removeEventListener('resize', sync);
    window.removeEventListener('orientationchange', handleOrientationChange);
    window.removeEventListener('bf-keyboard-inset', handleNativeInsetEvent);
    document.removeEventListener('bf-keyboard-inset', handleNativeInsetEvent);
    mo?.disconnect();
  };
}

/**
 * BF-768 / BF-793 shared post-transition settle re-pin helper (180ms + 320ms).
 * Strictly gated by `isPinned()` so reading mode is NEVER yanked to bottom.
 */
export function scheduleKeyboardSettleRepin(
  isPinned: () => boolean,
  repin: () => void,
): () => void {
  const timers: Array<ReturnType<typeof setTimeout>> = [];
  for (const delayMs of [180, 320]) {
    const id = setTimeout(() => {
      if (isPinned()) repin();
    }, delayMs);
    timers.push(id);
  }
  return () => {
    for (const id of timers) clearTimeout(id);
    timers.length = 0;
  };
}

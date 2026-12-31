/**
 * Browser DOM viewport, visualViewport & native keyboard-inset adapter for App assembly layer.
 * Isolates window/document viewport reads outside packages/core viewmodels (v3.0 §1.1 & BF-793 §3.3).
 * Dependency boundary: browser DOM globals + pure @botflow/core/viewmodels only; zero reverse imports.
 */
import {
  deriveResponsiveShellMode,
  resolveResponsivePaneState,
  type ResponsiveShellMode,
  type ThreePaneState,
} from '@botflow/core/viewmodels';

export interface ViewportDimensions {
  readonly width: number;
  readonly height: number;
  readonly visualHeight: number;
  readonly keyboardInsetPx: number;
  readonly nativeKbOwned?: boolean;
}

export interface ViewportDomSnapshot extends ViewportDimensions {
  readonly nativeKbOwned: boolean;
  readonly orientation: 'portrait' | 'landscape';
  readonly sizeClass: 'compact' | 'regular';
  readonly folded: boolean;
  readonly formFactor: 'phone' | 'tablet' | 'desktop';
  readonly safeAreaTop: number;
  readonly safeAreaBottom: number;
  readonly safeAreaLeft: number;
  readonly safeAreaRight: number;
  readonly hasSafeAreaPatch: boolean;
  readonly shellMode: ResponsiveShellMode;
}

interface ViewportMetricsPatch {
  width?: number;
  height?: number;
  orientation?: 'portrait' | 'landscape';
  sizeClass?: 'compact' | 'regular';
  folded?: boolean;
  formFactor?: 'phone' | 'tablet' | 'desktop';
  safeAreaTop?: number;
  safeAreaBottom?: number;
  safeAreaLeft?: number;
  safeAreaRight?: number;
  keyboardInsetPx?: number;
}

function parseFiniteNonNegativePx(raw: unknown): number | null {
  if (typeof raw === 'number' && Number.isFinite(raw)) {
    return Math.max(0, Math.round(raw));
  }
  if (typeof raw === 'string') {
    const trimmed = raw.trim();
    if (!trimmed) return null;
    const parsed = Number.parseFloat(trimmed);
    if (Number.isFinite(parsed)) {
      return Math.max(0, Math.round(parsed));
    }
  }
  return null;
}

export function readNativeKeyboardOwner(): boolean {
  if (typeof document === 'undefined') return false;
  return document.documentElement?.dataset?.bfNativeKbOwner === '1';
}

export function readNativeKeyboardInsetPx(): number {
  if (typeof document === 'undefined' || !document.documentElement) return 0;
  const inlineInset = parseFiniteNonNegativePx(
    document.documentElement.style.getPropertyValue('--bf-kb-inset'),
  );
  if (inlineInset !== null) return inlineInset;
  const inlineHeight = parseFiniteNonNegativePx(
    document.documentElement.style.getPropertyValue('--bf-kb-height'),
  );
  if (inlineHeight !== null) return inlineHeight;
  if (typeof window !== 'undefined' && typeof window.getComputedStyle === 'function') {
    const cs = window.getComputedStyle(document.documentElement);
    const compInset = parseFiniteNonNegativePx(cs.getPropertyValue('--bf-kb-inset'));
    if (compInset !== null) return compInset;
    const compHeight = parseFiniteNonNegativePx(cs.getPropertyValue('--bf-kb-height'));
    if (compHeight !== null) return compHeight;
  }
  return 0;
}

export function readDomViewportWidth(fallback = 1280): number {
  if (typeof window === 'undefined') return fallback;
  const w = window.innerWidth;
  return Number.isFinite(w) && w > 0 ? w : fallback;
}

export function readDomViewportHeight(fallback = 800): number {
  if (typeof window === 'undefined') return fallback;
  const h = window.innerHeight;
  return Number.isFinite(h) && h > 0 ? h : fallback;
}

export function readDomViewportDimensions(nativeInsetOverridePx?: number): ViewportDimensions {
  const width = readDomViewportWidth();
  const height = readDomViewportHeight();
  const nativeKbOwned = readNativeKeyboardOwner();
  if (nativeKbOwned) {
    // BF-793 sole-source invariant: when native shell owns keyboard inset, NEVER fall back
    // to visualViewport delta — even when native inset is explicitly 0px.
    const keyboardInsetPx =
      nativeInsetOverridePx !== undefined
        ? Math.max(0, Math.round(nativeInsetOverridePx))
        : readNativeKeyboardInsetPx();
    const visualHeight = Math.max(0, height - keyboardInsetPx);
    return { width, height, visualHeight, keyboardInsetPx, nativeKbOwned: true };
  }
  const vv = typeof window !== 'undefined' ? window.visualViewport : null;
  const visualHeight =
    vv && Number.isFinite(vv.height) && vv.height > 0 ? Math.round(vv.height) : height;
  const keyboardInsetPx = Math.max(0, height - visualHeight);
  return { width, height, visualHeight, keyboardInsetPx, nativeKbOwned: false };
}

function parseKeyboardInsetEventDetail(detail: unknown): number | null {
  const direct = parseFiniteNonNegativePx(detail);
  if (direct !== null) return direct;
  if (!detail || typeof detail !== 'object') return null;
  const rec = detail as Record<string, unknown>;
  return (
    parseFiniteNonNegativePx(rec.insetPx) ??
    parseFiniteNonNegativePx(rec.keyboardInsetPx) ??
    parseFiniteNonNegativePx(rec.keyboardHeight) ??
    parseFiniteNonNegativePx(rec.height)
  );
}

function parseViewportMetricsEventDetail(detail: unknown): ViewportMetricsPatch | null {
  if (!detail || typeof detail !== 'object') return null;
  const rec = detail as Record<string, unknown>;
  const patch: ViewportMetricsPatch = {};
  const w = parseFiniteNonNegativePx(rec.width);
  const h = parseFiniteNonNegativePx(rec.height);
  if (w !== null && w > 0) patch.width = w;
  if (h !== null && h > 0) patch.height = h;
  if (rec.orientation === 'portrait' || rec.orientation === 'landscape') {
    patch.orientation = rec.orientation;
  }
  if (rec.sizeClass === 'compact' || rec.sizeClass === 'regular') {
    patch.sizeClass = rec.sizeClass;
  }
  if (typeof rec.folded === 'boolean') patch.folded = rec.folded;
  if (rec.formFactor === 'phone' || rec.formFactor === 'tablet' || rec.formFactor === 'desktop') {
    patch.formFactor = rec.formFactor;
  }
  const st = parseFiniteNonNegativePx(rec.safeAreaTop);
  const sb = parseFiniteNonNegativePx(rec.safeAreaBottom);
  const sl = parseFiniteNonNegativePx(rec.safeAreaLeft);
  const sr = parseFiniteNonNegativePx(rec.safeAreaRight);
  if (st !== null) patch.safeAreaTop = st;
  if (sb !== null) patch.safeAreaBottom = sb;
  if (sl !== null) patch.safeAreaLeft = sl;
  if (sr !== null) patch.safeAreaRight = sr;
  const kb =
    parseFiniteNonNegativePx(rec.keyboardInsetPx) ?? parseFiniteNonNegativePx(rec.keyboardHeight);
  if (kb !== null) patch.keyboardInsetPx = kb;
  return patch;
}

export function buildViewportDomSnapshot(opts: {
  isControlOnly?: boolean;
  patch?: ViewportMetricsPatch | null;
  nativeInsetOverridePx?: number;
}): ViewportDomSnapshot {
  const isControlOnly = Boolean(opts.isControlOnly);
  const patch = opts.patch ?? null;
  const dims = readDomViewportDimensions(opts.nativeInsetOverridePx);
  const width = patch?.width ?? dims.width;
  const height = patch?.height ?? dims.height;
  const nativeKbOwned = Boolean(dims.nativeKbOwned);
  const keyboardInsetPx = nativeKbOwned
    ? (opts.nativeInsetOverridePx ?? patch?.keyboardInsetPx ?? dims.keyboardInsetPx)
    : (patch?.keyboardInsetPx ?? dims.keyboardInsetPx);
  const visualHeight = Math.max(0, height - keyboardInsetPx);
  const orientation = patch?.orientation ?? (height > width ? 'portrait' : 'landscape');
  const sizeClass = patch?.sizeClass ?? (Math.min(width, height) < 600 ? 'compact' : 'regular');
  const folded = patch?.folded ?? false;
  const formFactor = patch?.formFactor ?? (isControlOnly ? 'phone' : 'desktop');
  const shellMode = deriveResponsiveShellMode(
    { width, height, orientation, sizeClass, folded, formFactor },
    isControlOnly,
  );
  const hasSafeAreaPatch =
    patch?.safeAreaTop !== undefined ||
    patch?.safeAreaBottom !== undefined ||
    patch?.safeAreaLeft !== undefined ||
    patch?.safeAreaRight !== undefined;
  return {
    width,
    height,
    visualHeight,
    keyboardInsetPx,
    nativeKbOwned,
    orientation,
    sizeClass,
    folded,
    formFactor,
    safeAreaTop: patch?.safeAreaTop ?? 0,
    safeAreaBottom: patch?.safeAreaBottom ?? 0,
    safeAreaLeft: patch?.safeAreaLeft ?? 0,
    safeAreaRight: patch?.safeAreaRight ?? 0,
    hasSafeAreaPatch,
    shellMode,
  };
}

export function computeWidePaneLayoutForSnapshot(
  snapshot: Pick<ViewportDomSnapshot, 'width'>,
  state: ThreePaneState,
): ThreePaneState {
  return resolveResponsivePaneState(snapshot.width, state);
}

export function subscribeViewportDomAdapter(opts: {
  isControlOnly?: boolean;
  onChange: (snapshot: ViewportDomSnapshot) => void;
}): () => void {
  if (typeof window === 'undefined') return () => {};
  let latestPatch: ViewportMetricsPatch = {};
  let latestNativeKbPx: number | undefined = undefined;

  const emit = (): void => {
    const nativeOwned = readNativeKeyboardOwner();
    const snap = buildViewportDomSnapshot({
      isControlOnly: opts.isControlOnly,
      patch: latestPatch,
      ...(nativeOwned && latestNativeKbPx !== undefined
        ? { nativeInsetOverridePx: latestNativeKbPx }
        : {}),
    });
    opts.onChange(snap);
  };

  const onResize = (): void => {
    const w = readDomViewportWidth();
    const h = readDomViewportHeight();
    latestPatch = {
      ...latestPatch,
      width: w,
      height: h,
      orientation: h > w ? 'portrait' : 'landscape',
      sizeClass: Math.min(w, h) < 600 ? 'compact' : 'regular',
      ...(!readNativeKeyboardOwner() ? { keyboardInsetPx: undefined } : {}),
    };
    emit();
  };

  const onVisualViewportResize = (): void => {
    if (!readNativeKeyboardOwner()) {
      latestPatch = { ...latestPatch, keyboardInsetPx: undefined };
    }
    emit();
  };

  const onViewportMetrics = (ev: Event): void => {
    const detail = (ev as CustomEvent<unknown>).detail;
    const next = parseViewportMetricsEventDetail(detail);
    if (!next) return;
    latestPatch = { ...latestPatch, ...next };
    if (next.keyboardInsetPx !== undefined && readNativeKeyboardOwner()) {
      latestNativeKbPx = next.keyboardInsetPx;
    }
    emit();
  };

  const onKeyboardInset = (ev: Event): void => {
    const detail = (ev as CustomEvent<unknown>).detail;
    const insetPx = parseKeyboardInsetEventDetail(detail);
    if (insetPx !== null) {
      latestPatch = { ...latestPatch, keyboardInsetPx: insetPx };
      if (readNativeKeyboardOwner()) {
        latestNativeKbPx = insetPx;
      }
    } else if (readNativeKeyboardOwner()) {
      latestNativeKbPx = readNativeKeyboardInsetPx();
    }
    emit();
  };

  window.addEventListener('resize', onResize);
  window.addEventListener('orientationchange', onResize);
  window.addEventListener('bf-viewport-metrics', onViewportMetrics);
  window.addEventListener('bf-keyboard-inset', onKeyboardInset);
  const vv = window.visualViewport;
  vv?.addEventListener('resize', onVisualViewportResize);

  return () => {
    window.removeEventListener('resize', onResize);
    window.removeEventListener('orientationchange', onResize);
    window.removeEventListener('bf-viewport-metrics', onViewportMetrics);
    window.removeEventListener('bf-keyboard-inset', onKeyboardInset);
    vv?.removeEventListener('resize', onVisualViewportResize);
  };
}

export function subscribeDomViewportResize(
  onChange: (dims: ViewportDimensions) => void,
): () => void {
  return subscribeViewportDomAdapter({
    onChange: (snap) =>
      onChange({
        width: snap.width,
        height: snap.height,
        visualHeight: snap.visualHeight,
        keyboardInsetPx: snap.keyboardInsetPx,
        nativeKbOwned: snap.nativeKbOwned,
      }),
  });
}

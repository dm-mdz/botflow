export interface OhosBootPayload {
  hostPlatform: string;
  formFactor: string;
  apiBaseUrl?: string;
  wsUrl?: string;
  primaryDeviceName?: string;
  authToken?: string;
}

/**
 * Builds canonical `window.__BF_MOBILE_BOOT__` JSON hydrated from OHOS secure storage
 * (`bf_paired_primary_v1` + `bf_auth_token`), aligned 1:1 with Android `MainActivity.kt`
 * and iOS `TabletWebViewController.swift` (`BF-778 #1`).
 */
export function buildOhosBootPayloadJson(
  rawPairedMeta: string | null,
  rawAuthToken: string | null,
  formFactor: string = 'phone',
  rawVaultV2: string | null = null,
): string {
  const trimmedForm = formFactor.trim();
  const boot: OhosBootPayload = {
    hostPlatform: 'harmonyos',
    formFactor: trimmedForm.length > 0 ? trimmedForm : 'phone',
  };
  let hydratedFromVault = false;
  if (rawVaultV2 !== null && rawVaultV2.trim().length > 0) {
    try {
      const vault = JSON.parse(rawVaultV2) as Record<string, Object>;
      const accounts = vault['accounts'] as Array<Record<string, Object>> | undefined;
      if (Array.isArray(accounts) && accounts.length > 0) {
        const activeId = String(vault['activeAccountId'] ?? '').trim();
        let picked = accounts[0];
        for (let i = 0; i < accounts.length; i += 1) {
          if (activeId.length > 0 && String(accounts[i]['accountId'] ?? '').trim() === activeId) {
            picked = accounts[i];
            break;
          }
        }
        const apiBaseUrl = String(picked['apiBaseUrl'] ?? '').trim();
        const authToken = String(picked['authToken'] ?? '').trim();
        if (apiBaseUrl.length > 0 && authToken.length > 0) {
          boot.apiBaseUrl = apiBaseUrl;
          const wsUrl = String(picked['wsUrl'] ?? '').trim();
          const primaryDeviceName = String(picked['primaryDeviceName'] ?? '').trim();
          if (wsUrl.length > 0) boot.wsUrl = wsUrl;
          if (primaryDeviceName.length > 0) boot.primaryDeviceName = primaryDeviceName;
          boot.authToken = authToken;
          hydratedFromVault = true;
        }
      }
    } catch (_err) {}
  }
  if (!hydratedFromVault) {
    if (rawPairedMeta !== null && rawPairedMeta.trim().length > 0) {
      try {
        const meta = JSON.parse(rawPairedMeta) as Record<string, Object>;
        const apiBaseUrl = String(meta['apiBaseUrl'] ?? '').trim();
        const wsUrl = String(meta['wsUrl'] ?? '').trim();
        const primaryDeviceName = String(meta['primaryDeviceName'] ?? '').trim();
        const v1Tok = String(meta['authToken'] ?? '').trim();
        if (apiBaseUrl.length > 0) boot.apiBaseUrl = apiBaseUrl;
        if (wsUrl.length > 0) boot.wsUrl = wsUrl;
        if (primaryDeviceName.length > 0) boot.primaryDeviceName = primaryDeviceName;
        if (v1Tok.length > 0) boot.authToken = v1Tok;
      } catch (_err) {}
    }
    if (rawAuthToken !== null && rawAuthToken.trim().length > 0) {
      boot.authToken = rawAuthToken.trim();
    }
  }
  return JSON.stringify(boot);
}

export interface OhosViewportMetricsPayload {
  width: number;
  height: number;
  formFactor: 'phone' | 'tablet' | 'foldable';
  sizeClass: 'compact' | 'regular';
  orientation: 'portrait' | 'landscape';
  posture: 'flat' | 'half-opened';
  folded: boolean;
  safeAreaTop: number;
  safeAreaBottom: number;
  safeAreaLeft: number;
  safeAreaRight: number;
  keyboardHeight: number;
}

export function pxToOhosVpCeil(px: number, density: number): number {
  if (!Number.isFinite(px) || px <= 0) {
    return 0;
  }
  const d = Number.isFinite(density) && density > 0 ? density : 1;
  return Math.max(0, Math.ceil(px / d));
}

/**
 * Unions avoid-area edge insets (px) across `TYPE_SYSTEM`, `TYPE_CUTOUT`, and
 * `TYPE_NAVIGATION_INDICATOR` via `Math.max` per edge and rounds UP (`Math.ceil`) to vp.
 */
export function unionOhosAvoidEdgesVp(
  edgesPx: Array<OhosSafeAreaPayload>,
  density: number,
): OhosSafeAreaPayload {
  let maxTop = 0;
  let maxBottom = 0;
  let maxLeft = 0;
  let maxRight = 0;
  for (let i = 0; i < edgesPx.length; i += 1) {
    const e = edgesPx[i];
    if (e.top > maxTop) maxTop = e.top;
    if (e.bottom > maxBottom) maxBottom = e.bottom;
    if (e.left > maxLeft) maxLeft = e.left;
    if (e.right > maxRight) maxRight = e.right;
  }
  return {
    top: pxToOhosVpCeil(maxTop, density),
    bottom: pxToOhosVpCeil(maxBottom, density),
    left: pxToOhosVpCeil(maxLeft, density),
    right: pxToOhosVpCeil(maxRight, density),
  };
}

/**
 * Seeds `window.__bfInitialViewportMetrics` and `--bf-safe-*`/`--bf-kb-*` CSS vars before
 * Svelte mounts so edge-to-edge cold starts never collide with system bars or punch-hole cutouts.
 */
export function buildOhosInitialViewportScript(metrics: OhosViewportMetricsPayload): string {
  const top = Math.max(0, Math.round(metrics.safeAreaTop));
  const bottom = Math.max(0, Math.round(metrics.safeAreaBottom));
  const left = Math.max(0, Math.round(metrics.safeAreaLeft));
  const right = Math.max(0, Math.round(metrics.safeAreaRight));
  const kb = Math.max(0, Math.round(metrics.keyboardHeight));
  return `window.__bfInitialViewportMetrics=${JSON.stringify(metrics)};\n` +
    `(function(){function a(){var r=document&&document.documentElement;` +
    `if(!r)return;var s=r.style;` +
    `s.setProperty('--bf-safe-top','${top}px');` +
    `s.setProperty('--bf-safe-bottom','${bottom}px');` +
    `s.setProperty('--bf-safe-left','${left}px');` +
    `s.setProperty('--bf-safe-right','${right}px');` +
    `s.setProperty('--bf-kb-inset','${kb}px');` +
    `s.setProperty('--bf-kb-height','${kb}px');}` +
    `a();if(typeof document!=='undefined'&&!document.documentElement&&document.addEventListener)` +
    `{document.addEventListener('DOMContentLoaded',a,{once:true});}})();`;
}

export function buildOhosViewportMetricsPayload(
  widthVp: number,
  heightVp: number,
  safe: OhosSafeAreaPayload,
  keyboardHeight: number,
  base: OhosViewportMetricsPayload | null,
): OhosViewportMetricsPayload {
  return {
    width: widthVp,
    height: heightVp,
    formFactor: base ? base.formFactor : (Math.min(widthVp, heightVp) >= 600 ? 'tablet' : 'phone'),
    sizeClass: widthVp < 600 ? 'compact' : 'regular',
    orientation: heightVp >= widthVp ? 'portrait' : 'landscape',
    posture: base ? base.posture : 'flat',
    folded: base ? base.folded : false,
    safeAreaTop: safe.top,
    safeAreaBottom: safe.bottom,
    safeAreaLeft: safe.left,
    safeAreaRight: safe.right,
    keyboardHeight: keyboardHeight,
  };
}

export function buildOhosKeyboardInsetJs(keyboardHeightVp: number): string {
  const kb = Number.isFinite(keyboardHeightVp) && keyboardHeightVp > 0 ? Math.round(keyboardHeightVp) : 0;
  return `(function(){var r=document&&document.documentElement;if(r){r.dataset.bfNativeKbOwner='1';` +
    `r.dataset.kbOpen='${kb > 0 ? 'true' : 'false'}';r.style.setProperty('--bf-kb-inset','${kb}px');` +
    `r.style.setProperty('--bf-kb-height','${kb}px');}` +
    `if(typeof window.__bfTabletSetKeyboardInset==='function'){window.__bfTabletSetKeyboardInset(${kb});}` +
    `else if(typeof window.dispatchEvent==='function'&&typeof CustomEvent==='function'){` +
    `window.dispatchEvent(new CustomEvent('bf-keyboard-inset',{detail:{insetPx:${kb},rawInsetPx:${kb}}}));}})();`;
}

export function buildOhosPushViewportMetricsJs(payload: OhosViewportMetricsPayload): string {
  const safe: OhosSafeAreaPayload = {
    top: payload.safeAreaTop,
    bottom: payload.safeAreaBottom,
    left: payload.safeAreaLeft,
    right: payload.safeAreaRight,
  };
  return `window.__bfHostSetSafeArea && window.__bfHostSetSafeArea(${JSON.stringify(safe)});` +
    `${buildOhosKeyboardInsetJs(payload.keyboardHeight)}` +
    `window.__bfHostViewportMetrics && window.__bfHostViewportMetrics(${JSON.stringify(payload)});`;
}

export function buildOhosDocumentStartScript(
  bootPayloadJson: string,
  rawShimJs: string,
  initialMetrics?: OhosViewportMetricsPayload | null,
): string {
  if (initialMetrics !== undefined && initialMetrics !== null) {
    const initVp = buildOhosInitialViewportScript(initialMetrics);
    return `window.__BF_MOBILE_BOOT__=${bootPayloadJson};\n${initVp}\n${rawShimJs}\n` +
      `window.__bfHostViewportMetrics && window.__bfHostViewportMetrics(window.__bfInitialViewportMetrics);`;
  }
  return `window.__BF_MOBILE_BOOT__=${bootPayloadJson};\n${rawShimJs}`;
}

/**
 * Bounded waiter gate for Z2 Preview ArkWeb `onControllerAttached` (`BF-778 #2`).
 * Prevents `preview.open` from resolving before the preview WebView is attached,
 * while remaining 100% fail-closed on timeout or teardown.
 */
export class OhosPreviewMountGate {
  private waiters: Array<(ok: boolean) => void> = [];

  waitForMount(isMounted: () => boolean, timeoutMs: number = 1500): Promise<boolean> {
    if (isMounted()) {
      return Promise.resolve(true);
    }
    return new Promise<boolean>((resolve) => {
      let settled = false;
      const onDone = (ok: boolean): void => {
        if (settled) {
          return;
        }
        settled = true;
        clearTimeout(timerId);
        resolve(ok);
      };
      const timerId = setTimeout(() => {
        this.removeWaiter(onDone);
        onDone(false);
      }, timeoutMs);
      this.waiters.push(onDone);
    });
  }

  flush(ok: boolean): void {
    const pending = this.waiters.splice(0, this.waiters.length);
    for (let i = 0; i < pending.length; i += 1) {
      pending[i](ok);
    }
  }

  private removeWaiter(cb: (ok: boolean) => void): void {
    const idx = this.waiters.indexOf(cb);
    if (idx >= 0) {
      this.waiters.splice(idx, 1);
    }
  }
}

export interface OhosOkPayload {
  ok: boolean;
  error?: string;
}

export interface OhosSafeAreaPayload {
  top: number;
  bottom: number;
  left: number;
  right: number;
}

export interface OhosPreviewIsolationPayload {
  ok: boolean;
  bfHostUndefined: boolean;
  nonPersistentStore: boolean;
  bridgeAbsent: boolean;
  rejectedScheme?: string;
}

export interface OhosPreviewOpenResult {
  ok: boolean;
  presentation?: string;
  error?: string;
  isolation: OhosPreviewIsolationPayload;
}

export function makeOkPayload(ok: boolean, error?: string): OhosOkPayload {
  return error !== undefined ? { ok: ok, error: error } : { ok: ok };
}

export function normalizePreviewPresentation(raw: string): string {
  const lower = raw.trim().toLowerCase();
  return lower === 'split' || lower === 'modal' ? lower : 'sheet';
}

export class BfArkHostProxy {
  private handler: (rawJson: string) => void;

  constructor(handler: (rawJson: string) => void) {
    this.handler = handler;
  }

  postMessage(rawJson: string): void {
    this.handler(rawJson);
  }
}

export function guessOhosMimeType(path: string): string {
  const lower = path.toLowerCase();
  if (lower.endsWith('.html')) return 'text/html';
  if (lower.endsWith('.js') || lower.endsWith('.mjs')) return 'application/javascript';
  if (lower.endsWith('.css')) return 'text/css';
  if (lower.endsWith('.svg')) return 'image/svg+xml';
  if (lower.endsWith('.png')) return 'image/png';
  if (lower.endsWith('.webp')) return 'image/webp';
  if (lower.endsWith('.jpg') || lower.endsWith('.jpeg')) return 'image/jpeg';
  if (lower.endsWith('.json')) return 'application/json';
  if (lower.endsWith('.woff2')) return 'font/woff2';
  return 'application/octet-stream';
}

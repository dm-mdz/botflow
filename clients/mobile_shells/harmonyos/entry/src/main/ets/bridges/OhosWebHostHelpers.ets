import { ConfigurationConstant } from '@kit.AbilityKit';
import { display, window } from '@kit.ArkUI';
import { webview } from '@kit.ArkWeb';
import {
  OhosShellRuntimeHub,
  OhosViewportMetricsPayload,
  readOhosAvoidEdgePx,
} from '../entryability/BotFlowAbility';
import {
  buildOhosViewportMetricsPayload,
  OhosPreviewIsolationPayload as PreviewIsolationPayload,
  OhosPreviewMountGate,
  OhosSafeAreaPayload as SafeAreaPayload,
  pxToOhosVpCeil,
  unionOhosAvoidEdgesVp,
} from './OhosBootPayload';

export type OhosThemePreference = 'system' | 'light' | 'dark';

export function normalizeOhosThemePref(raw: string): OhosThemePreference {
  const norm = raw.trim().toLowerCase();
  if (norm === 'dark') return 'dark';
  if (norm === 'light') return 'light';
  return 'system';
}

export function resolveOhosWebDarkMode(pref: OhosThemePreference): WebDarkMode {
  if (pref === 'dark') return WebDarkMode.On;
  if (pref === 'light') return WebDarkMode.Off;
  return WebDarkMode.Auto;
}

export function resolveOhosIsDark(pref: OhosThemePreference, colorMode?: ConfigurationConstant.ColorMode): boolean {
  if (pref === 'dark') return true;
  if (pref === 'light') return false;
  return colorMode === ConfigurationConstant.ColorMode.COLOR_MODE_DARK;
}

export function resolveOhosRootBgColor(isDark: boolean): string {
  return isDark ? '#0A0A0B' : '#F8F9FA';
}

export function buildOhosSystemBackJs(): string {
  return "(function(){try{if(typeof window.__bfHandleSystemBack==='function'){var r=window.__bfHandleSystemBack('ohos_back');return r===true||Boolean(r&&r.handled===true);}" +
    "var e=new CustomEvent('bf:phone-back',{cancelable:true,detail:{source:'ohos_back'}});window.dispatchEvent(e);return e.defaultPrevented;}catch(_){return false;}})();";
}

export function computeOhosViewportMetricsSnapshot(
  hub: OhosShellRuntimeHub,
  prev: OhosViewportMetricsPayload | null,
  avoidTypes: Array<window.AvoidAreaType>,
): OhosViewportMetricsPayload {
  const base = prev ?? hub.lastViewportMetrics;
  const win = hub.mainWindow;
  let density = 1;
  try {
    const d = display.getDefaultDisplaySync().densityPixels;
    if (d > 0) density = d;
  } catch (_err) {}
  let widthVp = base ? base.width : 390;
  let heightVp = base ? base.height : 844;
  let safe: SafeAreaPayload = base
    ? { top: base.safeAreaTop, bottom: base.safeAreaBottom, left: base.safeAreaLeft, right: base.safeAreaRight }
    : { top: 0, bottom: 0, left: 0, right: 0 };
  let kbHeight = base ? base.keyboardHeight : 0;
  if (win !== null) {
    try {
      const rect = win.getWindowProperties().windowRect;
      if (rect.width > 0 && rect.height > 0) {
        widthVp = Math.round(rect.width / density);
        heightVp = Math.round(rect.height / density);
      }
    } catch (_err) {}
    const edges: Array<SafeAreaPayload> = [];
    for (let i = 0; i < avoidTypes.length; i += 1) edges.push(readOhosAvoidEdgePx(win, avoidTypes[i]));
    safe = unionOhosAvoidEdgesVp(edges, density);
    kbHeight = pxToOhosVpCeil(readOhosAvoidEdgePx(win, window.AvoidAreaType.TYPE_KEYBOARD).bottom, density);
  }
  return buildOhosViewportMetricsPayload(widthVp, heightVp, safe, kbHeight, base);
}

export async function verifyOhosPreviewIsolation(
  previewOpen: boolean,
  isMountedFn: () => boolean,
  mountGate: OhosPreviewMountGate,
  previewController: webview.WebviewController,
  lastRejectedScheme: string,
): Promise<PreviewIsolationPayload> {
  if (previewOpen && !isMountedFn()) {
    await mountGate.waitForMount(isMountedFn, 1500);
  }
  if (!previewOpen || !isMountedFn()) {
    const unmounted: PreviewIsolationPayload = { ok: false, bfHostUndefined: false, nonPersistentStore: false, bridgeAbsent: false };
    if (lastRejectedScheme.length > 0) unmounted.rejectedScheme = lastRejectedScheme;
    return unmounted;
  }
  let nonPersistentStore = false;
  try { nonPersistentStore = previewController.isIncognitoMode() === true; } catch (_err) {}
  let bfHostUndefined = false;
  let bridgeAbsent = false;
  try {
    const probeScript =
      '(function(){try{return JSON.stringify({bf:typeof window.bfHost==="undefined",' +
      'bridgeAbsent:typeof window.BfArkHost==="undefined"&&typeof window.BfTabletNative==="undefined"' +
      '});}catch(_e){return "";}})()';
    let cleaned = (await previewController.runJavaScript(probeScript)).trim();
    if (cleaned.startsWith('"') && cleaned.endsWith('"')) cleaned = JSON.parse(cleaned) as string;
    if (cleaned.length > 0) {
      const parsed = JSON.parse(cleaned) as Record<string, Object>;
      bfHostUndefined = parsed['bf'] === true;
      bridgeAbsent = parsed['bridgeAbsent'] === true;
    }
  } catch (_err) {}
  const report: PreviewIsolationPayload = {
    ok: bfHostUndefined && nonPersistentStore && bridgeAbsent,
    bfHostUndefined, nonPersistentStore, bridgeAbsent,
  };
  if (lastRejectedScheme.length > 0) report.rejectedScheme = lastRejectedScheme;
  return report;
}

export function buildOhosLifecycleJs(state: 'inactive' | 'paused' | 'resumed'): string {
  if (state === 'inactive') return "window.__bfHostLifecycleState && window.__bfHostLifecycleState('inactive');";
  if (state === 'paused') return "window.__bfHostLifecycleState && window.__bfHostLifecycleState('paused'); window.__bfTabletDidEnterBackground && window.__bfTabletDidEnterBackground();";
  return "window.__bfHostLifecycleState && window.__bfHostLifecycleState('resumed'); window.__bfTabletDidBecomeActive && window.__bfTabletDidBecomeActive();";
}

/**
 * Embedded BrowserView & plugin/window-chrome adapter methods for `packages/ui/src/rpc/host_bridge.ts`.
 * Delegates URL safety validation to `@botflow/core/transport`.
 */
import { validateBrowserNavUrl } from '@botflow/core/transport';
import type {
  BfHostApi,
  BoundsRect,
  BrowserNavAction,
  BrowserNavResult,
  BrowserTabAction,
  BrowserTabsResult,
  BrowserViewEventPayload,
  CuaBorderToastPayload,
  HostOpResult,
  PluginLaunchResult,
  PluginManifestSummary,
} from './host_bridge_types';

const CAPTURE_TIMEOUT_MS = 250;

export function createBrowserAndPluginHostMethods(
  resolveHost: () => Partial<BfHostApi> | undefined,
): Pick<
  BfHostApi,
  | 'browserViewCaptureAndHide'
  | 'browserViewShowAndSyncBounds'
  | 'browserViewNavigate'
  | 'browserViewAction'
  | 'browserViewCdp'
  | 'browserViewDestroy'
  | 'browserViewSetAcl'
  | 'browserViewFocus'
  | 'browserViewTabs'
  | 'onBrowserViewEvent'
  | 'onCuaBorderToast'
  | 'pluginList'
  | 'pluginEnable'
  | 'pluginLaunch'
  | 'windowChromeAction'
  | 'onFullscreenChange'
> {
  return {
    async browserViewCaptureAndHide(projId: number): Promise<string | null> {
      const fn = resolveHost()?.browserViewCaptureAndHide;
      if (!fn) {
        return null;
      }
      try {
        let timerId: ReturnType<typeof setTimeout> | undefined;
        const result = await Promise.race<string | null>([
          fn(projId),
          new Promise<null>((resolve) => {
            timerId = setTimeout(() => resolve(null), CAPTURE_TIMEOUT_MS);
          }),
        ]);
        if (timerId !== undefined) {
          clearTimeout(timerId);
        }
        return result;
      } catch {
        return null;
      }
    },

    async browserViewShowAndSyncBounds(projId: number, rect: BoundsRect): Promise<void> {
      const fn = resolveHost()?.browserViewShowAndSyncBounds;
      if (fn) {
        await fn(projId, rect);
      }
    },

    async browserViewNavigate(projId: number, url: string): Promise<BrowserNavResult> {
      const validated = validateBrowserNavUrl(url);
      if (!validated.ok) {
        return validated;
      }
      const fn = resolveHost()?.browserViewNavigate;
      return fn ? fn(projId, validated.url) : { ok: true, url: validated.url };
    },

    async browserViewAction(
      projId: number,
      action: BrowserNavAction,
      url?: string,
    ): Promise<BrowserNavResult> {
      if (action === 'navigate') {
        const validated = validateBrowserNavUrl(url);
        if (!validated.ok) {
          return validated;
        }
        const actionFn = resolveHost()?.browserViewAction;
        return actionFn
          ? actionFn(projId, action, validated.url)
          : this.browserViewNavigate(projId, validated.url);
      }
      const fn = resolveHost()?.browserViewAction;
      return fn ? fn(projId, action) : { ok: true };
    },

    async browserViewCdp(
      projId: number,
      method: string,
      params?: Record<string, unknown>,
    ): Promise<unknown> {
      const fn = resolveHost()?.browserViewCdp;
      return fn ? fn(projId, method, params ?? {}) : null;
    },

    async browserViewDestroy(projId: number): Promise<void> {
      await resolveHost()?.browserViewDestroy?.(projId);
    },

    async browserViewSetAcl(projId: number, rules: unknown[]): Promise<void> {
      await resolveHost()?.browserViewSetAcl?.(projId, rules);
    },

    async browserViewFocus(projId: number, tabId: string): Promise<void> {
      await resolveHost()?.browserViewFocus?.(projId, tabId);
    },

    async browserViewTabs(
      projId: number,
      op: BrowserTabAction,
      arg?: string,
    ): Promise<BrowserTabsResult> {
      const fn = resolveHost()?.browserViewTabs;
      return fn ? fn(projId, op, arg) : { ok: false, activeTabId: '', tabs: [] };
    },

    onBrowserViewEvent(cb: (ev: BrowserViewEventPayload) => void): () => void {
      return resolveHost()?.onBrowserViewEvent?.(cb) ?? (() => undefined);
    },

    onCuaBorderToast(cb: (ev: CuaBorderToastPayload) => void): () => void {
      const fn = resolveHost()?.onCuaBorderToast;
      return typeof fn === 'function' ? fn(cb) : () => undefined;
    },

    async pluginList(): Promise<PluginManifestSummary[]> {
      return (await resolveHost()?.pluginList?.()) ?? [];
    },

    async pluginEnable(pluginId: string, enabled: boolean): Promise<HostOpResult> {
      const fn = resolveHost()?.pluginEnable;
      return fn ? fn(pluginId, enabled) : { ok: false, error: 'host bridge unavailable' };
    },

    async pluginLaunch(pluginId: string): Promise<PluginLaunchResult> {
      const fn = resolveHost()?.pluginLaunch;
      return fn ? fn(pluginId) : { error: 'host bridge unavailable' };
    },

    async windowChromeAction(action: 'minimize' | 'maximize' | 'close'): Promise<void> {
      await resolveHost()?.windowChromeAction?.(action);
    },

    onFullscreenChange(cb: (fullscreen: boolean) => void): () => void {
      return resolveHost()?.onFullscreenChange?.(cb) ?? (() => undefined);
    },
  };
}

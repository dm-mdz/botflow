import { untrack } from 'svelte';
import { hostBridge, type BoundsRect } from '../rpc/host_bridge';

export interface OverlayGateApi {
  acquire(tokenId: string): () => void;
  release(tokenId: string): void;
  setAutofillLocked(locked: boolean): void;
  setBrowserTabVisible(visible: boolean, projId?: number, rect?: BoundsRect): void;
  updateBrowserBounds(projId: number, rect: BoundsRect): void;
  focusBrowserView(projId?: number, tabId?: string): void;
  resetAll(reason: 'route_change' | 'window_blur_recovery'): void;
  readonly count: number;
  readonly syncGen: number;
  readonly snapshotDataUrl: string | null;
  readonly shouldShowNativeBrowserView: boolean;
}

function sameRect(a: BoundsRect | null, b: BoundsRect): boolean {
  return Boolean(a && a.x === b.x && a.y === b.y && a.width === b.width && a.height === b.height);
}

class OverlayGateStore implements OverlayGateApi {
  private activeOverlayIds = $state<string[]>([]);
  browserTabMountedAndVisible = $state<boolean>(false);
  browserAutofillLocked = $state<boolean>(false);
  snapshotDataUrl = $state<string | null>(null);
  private boundProjId = 0;
  private boundRect: BoundsRect = { x: 0, y: 0, width: 800, height: 600 };
  private lastSyncedRect: BoundsRect | null = null;
  private lastNativeVisible = false;
  private _syncGen = 0;
  private pendingRafId: number | null = null;

  get count(): number {
    return this.activeOverlayIds.length;
  }

  get syncGen(): number {
    return this._syncGen;
  }

  get activeIds(): readonly string[] {
    return this.activeOverlayIds;
  }

  /**
   * Three-factor independent arbitration formula (06 spec §2.5, BF-242):
   * humanTakeover is intentionally decoupled and NEVER sets browserAutofillLocked.
   */
  get shouldShowNativeBrowserView(): boolean {
    return (
      this.browserTabMountedAndVisible &&
      this.activeOverlayIds.length === 0 &&
      !this.browserAutofillLocked
    );
  }

  private cancelPendingRaf(): void {
    if (this.pendingRafId !== null && typeof cancelAnimationFrame === 'function') {
      cancelAnimationFrame(this.pendingRafId);
    }
    this.pendingRafId = null;
  }

  private syncNativeView(): void {
    const nextVisible = this.shouldShowNativeBrowserView;
    if (nextVisible === this.lastNativeVisible) return;
    this.lastNativeVisible = nextVisible;
    this.cancelPendingRaf();
    const gen = ++this._syncGen;
    const targetProjId = this.boundProjId;

    if (!nextVisible) {
      if (typeof window !== 'undefined' && typeof window.focus === 'function') {
        try { window.focus(); } catch (err) { void err; }
      }
      void hostBridge.browserViewCaptureAndHide(targetProjId).then((url) => {
        if (gen !== this._syncGen || this.shouldShowNativeBrowserView) return;
        this.snapshotDataUrl = url;
      });
    } else {
      const showNow = () => {
        this.pendingRafId = null;
        if (gen !== this._syncGen || !this.shouldShowNativeBrowserView) return;
        const rectCopy = { ...this.boundRect };
        this.lastSyncedRect = rectCopy;
        void hostBridge.browserViewShowAndSyncBounds(targetProjId, rectCopy).then(() => {
          if (gen !== this._syncGen || !this.shouldShowNativeBrowserView) return;
          this.snapshotDataUrl = null;
        });
      };
      if (typeof requestAnimationFrame === 'function') {
        this.pendingRafId = requestAnimationFrame(showNow);
      } else {
        showNow();
      }
    }
  }

  acquire(tokenId: string): () => void {
    untrack(() => {
      if (!this.activeOverlayIds.includes(tokenId)) {
        this.activeOverlayIds = [...this.activeOverlayIds, tokenId];
        this.syncNativeView();
      }
    });
    return () => this.release(tokenId);
  }

  release(tokenId: string): void {
    untrack(() => {
      if (!this.activeOverlayIds.includes(tokenId)) return;
      this.activeOverlayIds = this.activeOverlayIds.filter((id) => id !== tokenId);
      this.syncNativeView();
    });
  }

  setAutofillLocked(locked: boolean): void {
    untrack(() => {
      if (this.browserAutofillLocked === locked) return;
      this.browserAutofillLocked = locked;
      this.syncNativeView();
    });
  }

  setBrowserTabVisible(visible: boolean, projId?: number, rect?: BoundsRect): void {
    untrack(() => {
      if (typeof projId === 'number') this.boundProjId = projId;
      if (rect) this.boundRect = { ...rect };
      this.browserTabMountedAndVisible = visible;
      this.syncNativeView();
      if (visible && this.shouldShowNativeBrowserView && rect && !sameRect(this.lastSyncedRect, rect)) {
        this.lastSyncedRect = { ...rect };
        void hostBridge.browserViewShowAndSyncBounds(this.boundProjId, this.boundRect);
      }
    });
  }

  updateBrowserBounds(projId: number, rect: BoundsRect): void {
    untrack(() => {
      const changed = this.boundProjId !== projId || !sameRect(this.lastSyncedRect, rect);
      this.boundProjId = projId;
      this.boundRect = { ...rect };
      if (this.shouldShowNativeBrowserView && changed) {
        this.lastSyncedRect = { ...rect };
        void hostBridge.browserViewShowAndSyncBounds(projId, rect);
      }
    });
  }

  focusBrowserView(projId?: number, tabId?: string): void {
    untrack(() => {
      if (!this.shouldShowNativeBrowserView) return;
      const targetProj = typeof projId === 'number' ? projId : this.boundProjId;
      void hostBridge.browserViewFocus?.(targetProj, tabId);
    });
  }

  resetAll(_reason: 'route_change' | 'window_blur_recovery'): void {
    untrack(() => {
      this.activeOverlayIds = [];
      this.syncNativeView();
    });
  }
}

export const overlayGate = new OverlayGateStore();

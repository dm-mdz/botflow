import { untrack } from 'svelte';
import { hostBridge, type BoundsRect } from '../rpc/host_bridge';

export interface OverlayGateApi {
  acquire(tokenId: string): () => void;
  release(tokenId: string): void;
  setAutofillLocked(locked: boolean): void;
  setBrowserTabVisible(visible: boolean, projId?: number, rect?: BoundsRect): void;
  resetAll(reason: 'route_change' | 'window_blur_recovery'): void;
  readonly count: number;
  readonly snapshotDataUrl: string | null;
  readonly shouldShowNativeBrowserView: boolean;
}

class OverlayGateStore implements OverlayGateApi {
  private activeOverlayIds = $state<string[]>([]);
  browserTabMountedAndVisible = $state<boolean>(false);
  browserAutofillLocked = $state<boolean>(false);
  snapshotDataUrl = $state<string | null>(null);
  private boundProjId = 0;
  private boundRect: BoundsRect = { x: 0, y: 0, width: 800, height: 600 };
  private lastNativeVisible = false;

  get count(): number {
    return this.activeOverlayIds.length;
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

  private syncNativeView(): void {
    const nextVisible = this.shouldShowNativeBrowserView;
    if (nextVisible === this.lastNativeVisible) return;
    this.lastNativeVisible = nextVisible;

    if (!nextVisible) {
      void hostBridge.browserViewCaptureAndHide(this.boundProjId).then((url) => {
        if (!this.shouldShowNativeBrowserView) {
          this.snapshotDataUrl = url;
        }
      });
    } else {
      const showNow = () => {
        if (!this.shouldShowNativeBrowserView) return;
        void hostBridge
          .browserViewShowAndSyncBounds(this.boundProjId, this.boundRect)
          .then(() => {
            if (this.shouldShowNativeBrowserView) {
              this.snapshotDataUrl = null;
            }
          });
      };
      if (typeof requestAnimationFrame === 'function') {
        requestAnimationFrame(showNow);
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
      if (rect) this.boundRect = rect;
      this.browserTabMountedAndVisible = visible;
      this.syncNativeView();
    });
  }

  updateBrowserBounds(projId: number, rect: BoundsRect): void {
    untrack(() => {
      this.boundProjId = projId;
      this.boundRect = rect;
      if (this.shouldShowNativeBrowserView) {
        void hostBridge.browserViewShowAndSyncBounds(projId, rect);
      }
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

import { backgroundTaskManager } from '@kit.BackgroundTasksKit';
import { window } from '@kit.ArkUI';

const DEFAULT_SUSPEND_REASON: string = 'bf_media_kill';
const AUTO_PAUSE_GRACE_MAX_MS: number = 500;

export type LifecycleCallback = (state: 'inactive' | 'paused' | 'resumed') => void;

/**
 * HarmonyOS NEXT WindowStage lifecycle & background-grace bridge
 * (reused directly from `clients/portable/plat/harmony/ohos/LifecyclePrivacyPlugin.ets`,
 * stripped of Flutter MethodChannel/EventChannel dependencies).
 */
export class OhosLifecyclePrivacyBridge {
  private windowStage: window.WindowStage | null = null;
  private activeDelayTimers: Map<number, number> = new Map<number, number>();
  private autoPauseDelayId: number = -1;
  private windowEventCallback: ((event: window.WindowStageEventType) => void) | null = null;
  private listener: LifecycleCallback | null = null;

  setListener(cb: LifecycleCallback | null): void {
    this.listener = cb;
  }

  attachWindowStage(stage: window.WindowStage): void {
    this.detachWindowStage();
    this.windowStage = stage;
    this.windowEventCallback = (event: window.WindowStageEventType) => {
      this.handleWindowStageEvent(event);
    };
    stage.on('windowStageEvent', this.windowEventCallback);
  }

  detachWindowStage(): void {
    if (this.windowStage !== null && this.windowEventCallback !== null) {
      try {
        this.windowStage.off('windowStageEvent', this.windowEventCallback);
      } catch (_err) {}
    }
    this.windowEventCallback = null;
    this.windowStage = null;
    this.cancelAllSuspendDelays();
  }

  private handleWindowStageEvent(event: window.WindowStageEventType): void {
    switch (event) {
      case window.WindowStageEventType.INACTIVE:
        this.listener?.('inactive');
        break;
      case window.WindowStageEventType.HIDDEN:
      case window.WindowStageEventType.PAUSED:
        if (this.autoPauseDelayId < 0) {
          this.autoPauseDelayId = this.requestSuspendDelaySafe(
            DEFAULT_SUSPEND_REASON,
            AUTO_PAUSE_GRACE_MAX_MS,
          );
        }
        this.listener?.('paused');
        break;
      case window.WindowStageEventType.ACTIVE:
      case window.WindowStageEventType.RESUMED:
        if (this.autoPauseDelayId >= 0) {
          this.cancelSuspendDelaySafe(this.autoPauseDelayId);
          this.autoPauseDelayId = -1;
        }
        this.listener?.('resumed');
        break;
      default:
        break;
    }
  }

  private requestSuspendDelaySafe(reason: string, maxMs: number): number {
    try {
      let assignedId: number = -1;
      const delayInfo = backgroundTaskManager.requestSuspendDelay(reason, () => {
        if (assignedId >= 0) {
          this.cancelSuspendDelaySafe(assignedId);
        }
      });
      assignedId = delayInfo.requestId;
      const timerId = setTimeout(() => {
        this.cancelSuspendDelaySafe(assignedId);
      }, maxMs);
      this.activeDelayTimers.set(assignedId, timerId);
      return assignedId;
    } catch (_err) {
      return -1;
    }
  }

  private cancelSuspendDelaySafe(requestId: number): void {
    const timerId = this.activeDelayTimers.get(requestId);
    if (timerId !== undefined) {
      clearTimeout(timerId);
      this.activeDelayTimers.delete(requestId);
    }
    if (requestId === this.autoPauseDelayId) {
      this.autoPauseDelayId = -1;
    }
    try {
      backgroundTaskManager.cancelSuspendDelay(requestId);
    } catch (_err) {}
  }

  private cancelAllSuspendDelays(): void {
    const ids = Array.from(this.activeDelayTimers.keys());
    for (let i = 0; i < ids.length; i += 1) {
      this.cancelSuspendDelaySafe(ids[i]);
    }
    this.autoPauseDelayId = -1;
  }
}

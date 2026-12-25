import {
  EventChannel,
  EventSink,
  FlutterPlugin,
  FlutterPluginBinding,
  MethodCall,
  MethodCallHandler,
  MethodChannel,
  MethodResult,
  StreamHandler,
} from '@ohos/flutter_ohos';
import { backgroundTaskManager } from '@kit.BackgroundTasksKit';
import { window } from '@kit.ArkUI';

const METHOD_CHANNEL_NAME: string = 'botflow.native/lifecycle_privacy';
const EVENT_CHANNEL_NAME: string = 'botflow.native/lifecycle_privacy/events';
const DEFAULT_SUSPEND_REASON: string = 'bf_media_kill';
const DEFAULT_MAX_GRACE_MS: number = 200;
const AUTO_PAUSE_GRACE_MAX_MS: number = 500;
const HARD_MAX_GRACE_MS: number = 2000;

/**
 * HarmonyOS NEXT lifecycle bridge (`botflow.native/lifecycle_privacy`, `BF-667`: privacy mask removed).
 *
 * - `WindowStageEventType.INACTIVE`: emits `'inactive'` to Dart (never drops socket or triggers emergency kill).
 * - `WindowStageEventType.HIDDEN` / `PAUSED`: requests a transient
 *   `backgroundTaskManager.requestSuspendDelay('bf_media_kill', ...)` window, and emits
 *   `'paused'` so Dart completes `<100ms` 0x04 MEDIA_KILL before releasing the grace quota.
 * - `WindowStageEventType.ACTIVE` / `RESUMED`: cancels any remaining suspend-delay token
 *   and emits `'resumed'`.
 */
export default class LifecyclePrivacyPlugin
  implements FlutterPlugin, MethodCallHandler, StreamHandler
{
  private methodChannel: MethodChannel | null = null;
  private eventChannel: EventChannel | null = null;
  private eventSink: EventSink | null = null;
  private windowStage: window.WindowStage | null = null;
  private activeDelayTimers: Map<number, number> = new Map<number, number>();
  private autoPauseDelayId: number = -1;
  private windowEventCallback: ((event: window.WindowStageEventType) => void) | null = null;

  getUniqueClassName(): string {
    return 'LifecyclePrivacyPlugin';
  }

  onAttachedToEngine(binding: FlutterPluginBinding): void {
    const messenger = binding.getBinaryMessenger();
    this.methodChannel = new MethodChannel(messenger, METHOD_CHANNEL_NAME);
    this.methodChannel.setMethodCallHandler(this);

    this.eventChannel = new EventChannel(messenger, EVENT_CHANNEL_NAME);
    this.eventChannel.setStreamHandler(this);
  }

  onDetachedFromEngine(_binding: FlutterPluginBinding): void {
    this.detachWindowStage();
    this.cancelAllSuspendDelays();
    if (this.methodChannel !== null) {
      this.methodChannel.setMethodCallHandler(null);
      this.methodChannel = null;
    }
    if (this.eventChannel !== null) {
      this.eventChannel.setStreamHandler(null);
      this.eventChannel = null;
    }
    this.eventSink = null;
  }

  onListen(_args: Object, events: EventSink): void {
    this.eventSink = events;
  }

  onCancel(_args: Object): void {
    this.eventSink = null;
  }

  /**
   * Called from `EntryAbility.onWindowStageCreate` to bind `windowStageEvent`.
   */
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
      } catch (_err) {
        // Ignore listener teardown errors.
      }
    }
    this.windowEventCallback = null;
    this.windowStage = null;
  }

  onMethodCall(call: MethodCall, result: MethodResult): void {
    switch (call.method) {
      case 'requestBgGrace': {
        const rawReason = call.argument('reason');
        const reason: string =
          typeof rawReason === 'string' && rawReason.trim().length > 0
            ? rawReason.trim()
            : DEFAULT_SUSPEND_REASON;
        const rawMaxMs = Number(call.argument('maxMs') ?? DEFAULT_MAX_GRACE_MS);
        const boundedMs = Math.min(Math.max(rawMaxMs, DEFAULT_MAX_GRACE_MS), HARD_MAX_GRACE_MS);
        const requestId = this.requestSuspendDelaySafe(reason, boundedMs);
        if (requestId < 0) {
          result.success(null);
          return;
        }
        const response: Record<string, number> = {
          'requestId': requestId,
          'taskId': requestId,
        };
        result.success(response);
        break;
      }
      case 'endBgGrace': {
        const reqIdRaw = call.argument('requestId') ?? call.argument('taskId');
        const reqId = Number(reqIdRaw ?? -1);
        if (reqId >= 0) {
          this.cancelSuspendDelaySafe(reqId);
        }
        // Always release any pending auto-pause suspend delay regardless of which requestId Dart passed,
        // immediately returning the transient background quota once <100ms MEDIA_KILL finishes.
        if (this.autoPauseDelayId >= 0) {
          const autoId = this.autoPauseDelayId;
          this.autoPauseDelayId = -1;
          if (autoId !== reqId) {
            this.cancelSuspendDelaySafe(autoId);
          }
        }
        result.success(null);
        break;
      }
      default:
        result.notImplemented();
        break;
    }
  }

  private handleWindowStageEvent(event: window.WindowStageEventType): void {
    switch (event) {
      case window.WindowStageEventType.INACTIVE:
        this.emitLifecycleEvent('inactive');
        break;
      case window.WindowStageEventType.HIDDEN:
      case window.WindowStageEventType.PAUSED:
        // App moved to background: request transient suspend delay for <100ms MEDIA_KILL.
        if (this.autoPauseDelayId < 0) {
          this.autoPauseDelayId = this.requestSuspendDelaySafe(
            DEFAULT_SUSPEND_REASON,
            AUTO_PAUSE_GRACE_MAX_MS
          );
        }
        this.emitLifecycleEvent('paused');
        break;
      case window.WindowStageEventType.ACTIVE:
      case window.WindowStageEventType.RESUMED:
        if (this.autoPauseDelayId >= 0) {
          this.cancelSuspendDelaySafe(this.autoPauseDelayId);
          this.autoPauseDelayId = -1;
        }
        this.emitLifecycleEvent('resumed');
        break;
      default:
        break;
    }
  }

  private emitLifecycleEvent(state: string): void {
    if (this.eventSink !== null) {
      try {
        this.eventSink.success(state);
      } catch (_err) {
        // Ignore if Dart stream closed.
      }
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
    } catch (_err) {
      // Ignore already-canceled delay tokens.
    }
  }

  private cancelAllSuspendDelays(): void {
    const ids = Array.from(this.activeDelayTimers.keys());
    for (let i = 0; i < ids.length; i += 1) {
      this.cancelSuspendDelaySafe(ids[i]);
    }
    if (this.autoPauseDelayId >= 0) {
      this.cancelSuspendDelaySafe(this.autoPauseDelayId);
      this.autoPauseDelayId = -1;
    }
  }
}

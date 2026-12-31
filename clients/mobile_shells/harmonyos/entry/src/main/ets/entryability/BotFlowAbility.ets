import { AbilityConstant, ConfigurationConstant, UIAbility, Want } from '@kit.AbilityKit';
import { display, KeyboardAvoidMode, window } from '@kit.ArkUI';
import { OhosLifecyclePrivacyBridge } from '../bridges/OhosLifecyclePrivacyBridge';
import {
  OhosSafeAreaPayload,
  OhosViewportMetricsPayload,
  pxToOhosVpCeil,
  unionOhosAvoidEdgesVp,
} from '../bridges/OhosBootPayload';

export { OhosViewportMetricsPayload };

export type OhosMemoryPressureLevel = 'normal' | 'warning' | 'critical';

export function readOhosAvoidEdgePx(win: window.Window, avoidType: window.AvoidAreaType): OhosSafeAreaPayload {
  try {
    const area = win.getWindowAvoidArea(avoidType);
    const topPx = area.topRect.height > 0 ? Math.max(area.topRect.height, area.topRect.top + area.topRect.height) : 0;
    const bottomPx = area.bottomRect.height > 0 ? area.bottomRect.height : 0;
    const leftPx = area.leftRect.width > 0 ? Math.max(area.leftRect.width, area.leftRect.left + area.leftRect.width) : 0;
    const rightPx = area.rightRect.width > 0 ? area.rightRect.width : 0;
    return { top: topPx, bottom: bottomPx, left: leftPx, right: rightPx };
  } catch (_err) {
    return { top: 0, bottom: 0, left: 0, right: 0 };
  }
}

/**
 * Shared ability-to-page runtime hub emitting canonical S3 `ViewportMetricsPayload`,
 * `MemoryPressureLevel`, and `windowStageEvent` transitions to `Index.ets`.
 */
export interface OhosNotifTapPayload {
  id: string;
  approvalId: string;
  todoId: string;
  route: string;
  routeHint: string;
}

export function extractOhosNotificationTapFromWant(want?: Want): OhosNotifTapPayload | null {
  const params = want?.parameters as Record<string, Object> | undefined;
  if (!params) return null;
  const rawApproval = String(params['bf_approval_id'] ?? params['approvalId'] ?? '').trim();
  const rawTodo = String(params['bf_todo_id'] ?? params['todoId'] ?? '').trim();
  const rawId = String(params['bf_notif_id'] ?? params['id'] ?? '').trim();
  const approvalId = rawApproval || rawTodo || rawId;
  const route = String(params['bf_route_hint'] ?? params['bf_approval_route'] ?? params['routeHint'] ?? params['route'] ?? '').trim();
  if (!approvalId && !route) return null;
  const finalRoute = route || '/approvals';
  return {
    id: rawId || approvalId,
    approvalId: approvalId,
    todoId: rawTodo || approvalId,
    route: finalRoute,
    routeHint: finalRoute,
  };
}

export class OhosShellRuntimeHub {
  static instance: OhosShellRuntimeHub = new OhosShellRuntimeHub();

  mainWindow: window.Window | null = null;
  windowReadyPromise: Promise<void> | null = null;
  lastViewportMetrics: OhosViewportMetricsPayload | null = null;
  lastKeyboardHeightVp: number = 0;
  pendingNotifTap: OhosNotifTapPayload | null = null;
  lifecycleBridge: OhosLifecyclePrivacyBridge = new OhosLifecyclePrivacyBridge();
  onViewportMetrics: ((payload: OhosViewportMetricsPayload) => void) | null = null;
  onKeyboardHeightChange: ((kbVp: number) => void) | null = null;
  onMemoryPressure: ((level: OhosMemoryPressureLevel) => void) | null = null;
  onLifecycleState: ((state: 'inactive' | 'paused' | 'resumed') => void) | null = null;
  onNotificationTap: ((payload: OhosNotifTapPayload) => void) | null = null;

  dispatchOrBufferNotificationTap(payload: OhosNotifTapPayload): void {
    if (this.onNotificationTap !== null) {
      this.onNotificationTap(payload);
    } else {
      this.pendingNotifTap = payload;
    }
  }

  consumePendingNotificationTap(): OhosNotifTapPayload | null {
    const next = this.pendingNotifTap;
    this.pendingNotifTap = null;
    return next;
  }
}

/**
 * BotFlow Native HarmonyOS NEXT Entry Ability (ZERO DroiTong, ZERO Flutter).
 * Emits canonical 12-key `ViewportMetricsPayload` (`S3_LLD_TRAIN2_0D_3SHELL_POC_AND_1TO1.md`).
 */
export default class BotFlowAbility extends UIAbility {
  private hub: OhosShellRuntimeHub = OhosShellRuntimeHub.instance;
  private widthVp: number = 390;
  private heightVp: number = 844;
  private safeTop: number = 0;
  private safeBottom: number = 0;
  private safeLeft: number = 0;
  private safeRight: number = 0;
  private kbFromEventVp: number = 0;
  private kbFromAvoidVp: number = 0;
  private keyboardHeight: number = 0;

  onCreate(want: Want, _launchParam: AbilityConstant.LaunchParam): void {
    this.hub.lifecycleBridge.setListener((state) => {
      this.hub.onLifecycleState?.(state);
    });
    const tap = extractOhosNotificationTapFromWant(want);
    if (tap !== null) {
      this.hub.dispatchOrBufferNotificationTap(tap);
    }
  }

  onNewWant(want: Want, _launchParam: AbilityConstant.LaunchParam): void {
    const tap = extractOhosNotificationTapFromWant(want);
    if (tap !== null) {
      this.hub.dispatchOrBufferNotificationTap(tap);
    }
  }

  onWindowStageCreate(windowStage: window.WindowStage): void {
    this.hub.lifecycleBridge.attachWindowStage(windowStage);
    this.hub.windowReadyPromise = windowStage.getMainWindow().then(async (win: window.Window) => {
      this.hub.mainWindow = win;
      try {
        await win.setWindowLayoutFullScreen(true);
      } catch (_err) {}
      this.syncWindowRect(win);
      win.on('windowSizeChange', (size: window.Size) => {
        const density = this.resolveDensity();
        this.widthVp = Math.max(0, Math.round(size.width / density));
        this.heightVp = Math.max(0, Math.round(size.height / density));
        this.syncAvoidAreas(win);
        this.emitViewportMetrics();
      });
      win.on('keyboardHeightChange', (heightPx: number) => {
        const density = this.resolveDensity();
        const kbVp = pxToOhosVpCeil(heightPx, density);
        this.kbFromEventVp = kbVp;
        if (kbVp === 0) {
          this.kbFromAvoidVp = 0;
        }
        this.applyKeyboardHeightVp(Math.max(this.kbFromEventVp, this.kbFromAvoidVp));
      });
      win.on('avoidAreaChange', (data: window.AvoidAreaOptions) => {
        const density = this.resolveDensity();
        if (
          data.type === window.AvoidAreaType.TYPE_SYSTEM ||
          data.type === window.AvoidAreaType.TYPE_CUTOUT ||
          data.type === window.AvoidAreaType.TYPE_NAVIGATION_INDICATOR
        ) {
          this.syncAvoidAreas(win);
          this.emitViewportMetrics();
        } else if (data.type === window.AvoidAreaType.TYPE_KEYBOARD) {
          this.kbFromAvoidVp = pxToOhosVpCeil(data.area.bottomRect.height, density);
          this.applyKeyboardHeightVp(Math.max(this.kbFromEventVp, this.kbFromAvoidVp));
        }
      });
    }).catch(() => {});

    windowStage.loadContent('pages/Index', (err) => {
      if (!err) {
        try {
          const mainWin = windowStage.getMainWindowSync();
          mainWin.getUIContext().setKeyboardAvoidMode(KeyboardAvoidMode.NONE);
          const isDark = this.context.config?.colorMode === ConfigurationConstant.ColorMode.COLOR_MODE_DARK;
          mainWin.setWindowBackgroundColor(isDark ? '#0D0D0D' : '#F8F9FA');
        } catch (_avoidErr) {}
      }
    });
  }

  onWindowStageDestroy(): void {
    const win = this.hub.mainWindow;
    if (win !== null) {
      try { win.off('keyboardHeightChange'); } catch (_err) {}
      try { win.off('avoidAreaChange'); } catch (_err) {}
      try { win.off('windowSizeChange'); } catch (_err) {}
    }
    this.hub.lifecycleBridge.detachWindowStage();
    this.hub.mainWindow = null;
  }

  private applyKeyboardHeightVp(nextKbVp: number): void {
    this.keyboardHeight = nextKbVp;
    this.hub.lastKeyboardHeightVp = nextKbVp;
    this.hub.onKeyboardHeightChange?.(nextKbVp);
    this.emitViewportMetrics();
  }

  onMemoryLevel(level: AbilityConstant.MemoryLevel): void {
    const mapped: OhosMemoryPressureLevel =
      level >= AbilityConstant.MemoryLevel.MEMORY_LEVEL_CRITICAL ? 'critical'
        : level >= AbilityConstant.MemoryLevel.MEMORY_LEVEL_LOW ? 'warning'
        : 'normal';
    this.hub.onMemoryPressure?.(mapped);
  }

  private resolveDensity(): number {
    try {
      const d = display.getDefaultDisplaySync().densityPixels;
      return d > 0 ? d : 1;
    } catch (_err) {
      return 1;
    }
  }

  private syncAvoidAreas(win: window.Window): void {
    const density = this.resolveDensity();
    const merged = unionOhosAvoidEdgesVp(
      [
        readOhosAvoidEdgePx(win, window.AvoidAreaType.TYPE_SYSTEM),
        readOhosAvoidEdgePx(win, window.AvoidAreaType.TYPE_CUTOUT),
        readOhosAvoidEdgePx(win, window.AvoidAreaType.TYPE_NAVIGATION_INDICATOR),
      ],
      density,
    );
    this.safeTop = merged.top;
    this.safeBottom = merged.bottom;
    this.safeLeft = merged.left;
    this.safeRight = merged.right;
    const kb = readOhosAvoidEdgePx(win, window.AvoidAreaType.TYPE_KEYBOARD);
    this.kbFromAvoidVp = pxToOhosVpCeil(kb.bottom, density);
    this.keyboardHeight = Math.max(this.kbFromEventVp, this.kbFromAvoidVp);
    this.hub.lastKeyboardHeightVp = this.keyboardHeight;
  }

  private syncWindowRect(win: window.Window): void {
    try {
      const rect = win.getWindowProperties().windowRect;
      const density = this.resolveDensity();
      if (rect.width > 0 && rect.height > 0) {
        this.widthVp = Math.round(rect.width / density);
        this.heightVp = Math.round(rect.height / density);
      }
      this.syncAvoidAreas(win);
      this.emitViewportMetrics();
    } catch (_err) {}
  }

  private emitViewportMetrics(): void {
    let foldable: boolean = false;
    let halfOpened: boolean = false;
    let folded: boolean = false;
    try {
      foldable = display.isFoldable();
      if (foldable) {
        const status = display.getFoldStatus();
        halfOpened = status === display.FoldStatus.FOLD_STATUS_HALF_FOLDED;
        folded = status === display.FoldStatus.FOLD_STATUS_FOLDED || halfOpened;
      }
    } catch (_err) {}

    const shortest = Math.min(this.widthVp, this.heightVp);
    const formFactor: 'phone' | 'tablet' | 'foldable' =
      foldable ? 'foldable' : (shortest >= 600 ? 'tablet' : 'phone');

    const payload: OhosViewportMetricsPayload = {
      width: this.widthVp,
      height: this.heightVp,
      formFactor: formFactor,
      sizeClass: this.widthVp < 600 ? 'compact' : 'regular',
      orientation: this.heightVp >= this.widthVp ? 'portrait' : 'landscape',
      posture: halfOpened ? 'half-opened' : 'flat',
      folded: folded,
      safeAreaTop: this.safeTop,
      safeAreaBottom: this.safeBottom,
      safeAreaLeft: this.safeLeft,
      safeAreaRight: this.safeRight,
      keyboardHeight: this.keyboardHeight,
    };
    this.hub.lastViewportMetrics = payload;
    this.hub.onViewportMetrics?.(payload);
  }
}

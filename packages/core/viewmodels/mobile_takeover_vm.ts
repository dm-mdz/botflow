import type {
  AfarPresentationMode,
  RemoteDisplayInfo,
  RemoteInputMode,
  RemoteViewProfile,
} from '../transport';
import type { MobileTakeoverSessionState } from '../state/remote';

export type TakeoverHudBannerTone = 'neutral' | 'warn' | 'danger';

export interface TakeoverHudBannerVm {
  readonly visible: boolean;
  readonly tone: TakeoverHudBannerTone;
  readonly textZh: string;
  readonly textEn: string;
  readonly canReconnect: boolean;
}

/** Pure Afar_C (6436..6440) + Track B isolated-browser CAPTCHA (5657) HUD VM. Zero CUA canvas fallback. */
export interface MobileTakeoverHudVm {
  readonly active: boolean;
  readonly isAfarMode: boolean;
  readonly isCdpMode: boolean;
  readonly isEscalating: boolean;
  readonly isHandingBack: boolean;
  readonly isMiniCentered: boolean;
  readonly isFullscreen: boolean;
  readonly presentation: AfarPresentationMode;
  readonly viewProfile: RemoteViewProfile;
  readonly clipboardSync: boolean;
  readonly canTogglePresentation: boolean;
  readonly isViewerUnavailable: boolean;
  readonly canEscalateToAfar: boolean;
  readonly escalateDisabledReasonZh: string | null;
  readonly escalateDisabledReasonEn: string | null;
  readonly showAtomicHandBack: boolean;
  readonly showBrowserCaptchaHandBack: boolean;
  readonly banner: TakeoverHudBannerVm;
  readonly inputMode: RemoteInputMode;
  readonly primaryDisplayId: number;
}

export function deriveMobileTakeoverHudVm(
  state: MobileTakeoverSessionState,
  opts: {
    readonly allowDesktopTakeover: boolean;
    readonly displays?: readonly RemoteDisplayInfo[];
    readonly serverNowMs?: number;
  },
): MobileTakeoverHudVm {
  const isCdpMode = state.transport === 'cdp_throttled';
  const isAfarMode = state.transport === 'afar_hevc';
  const isEscalating = state.transport === 'escalating_afar';
  const isHandingBack = state.transport === 'handing_back';
  const isViewerUnavailable = state.errorCode === 'BF_AFAR_VIEWER_UNAVAILABLE';
  const active = state.transport !== 'idle' || isViewerUnavailable;
  const isMiniCentered = state.presentation === 'mini_centered';
  const isFullscreen = state.presentation === 'fullscreen';
  const canTogglePresentation = isAfarMode && Boolean(state.afarSessionId);

  const canEscalateToAfar = isCdpMode && opts.allowDesktopTakeover && !isViewerUnavailable;
  const escalateDisabledReasonZh = isCdpMode && !opts.allowDesktopTakeover
    ? '该宿主未开启远程桌面接管（请在宿主机桌面端开启）'
    : null;
  const escalateDisabledReasonEn = isCdpMode && !opts.allowDesktopTakeover
    ? 'Host desktop takeover is disabled (enable it on the host desktop app)'
    : null;

  const primaryDisplay = opts.displays?.find((d) => d.is_primary) ?? opts.displays?.[0];
  const primaryDisplayId = primaryDisplay?.display_id ?? 0;

  let banner: TakeoverHudBannerVm = { visible: false, tone: 'neutral', textZh: '', textEn: '', canReconnect: false };

  if (isViewerUnavailable) {
    banner = {
      visible: true,
      tone: 'danger',
      textZh: '当前设备缺少已签名 afar-viewer 组件，无法启动远程桌面',
      textEn: 'Signed afar-viewer component unavailable on this device',
      canReconnect: false,
    };
  } else if (state.afarState === 'disconnected_by_policy') {
    banner = {
      visible: true,
      tone: 'danger',
      textZh: '宿主机已一键断开全部远程接管',
      textEn: 'Host disconnected all remote takeover sessions by policy',
      canReconnect: false,
    };
  } else if (state.afarState === 'crashed') {
    banner = {
      visible: true,
      tone: 'danger',
      textZh: '宿主推流服务异常退出',
      textEn: 'Host streamer exited unexpectedly',
      canReconnect: opts.allowDesktopTakeover,
    };
  } else if (state.cuaAutoExited || state.cuaReason === 'HUMAN_PREEMPTED_EXIT') {
    banner = {
      visible: true,
      tone: 'warn',
      textZh: '已结束本轮 AI 桌面任务并回报 Bot',
      textEn: 'Ended current AI desktop turn after repeated human preemption',
      canReconnect: false,
    };
  } else if (state.cuaBorderState === 'paused_human') {
    const waitSec = opts.serverNowMs && state.cuaNextRetryAtMs > opts.serverNowMs
      ? Math.ceil((state.cuaNextRetryAtMs - opts.serverNowMs) / 1000)
      : Math.ceil(state.cuaRetryDelayMs / 1000);
    banner = {
      visible: true,
      tone: 'warn',
      textZh: `人工已接管，AI 桌面操作已自动暂停${waitSec > 0 ? `（退避 ${waitSec}s）` : ''}`,
      textEn: `Human active; AI desktop control paused${waitSec > 0 ? ` (backoff ${waitSec}s)` : ''}`,
      canReconnect: false,
    };
  }

  const showAtomicHandBack = state.todoId.length > 0 && state.transport !== 'idle';
  return {
    active, isAfarMode, isCdpMode, isEscalating, isHandingBack,
    isMiniCentered, isFullscreen, presentation: state.presentation, viewProfile: state.viewProfile,
    clipboardSync: state.clipboardSync, canTogglePresentation, isViewerUnavailable,
    canEscalateToAfar, escalateDisabledReasonZh, escalateDisabledReasonEn,
    showAtomicHandBack, showBrowserCaptchaHandBack: showAtomicHandBack,
    banner, inputMode: state.inputMode, primaryDisplayId,
  };
}

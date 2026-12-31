<script lang="ts">
  import { formatRemotePhaseLabel, TAKEOVER_ZOOM_MAX, TAKEOVER_ZOOM_MIN, type RemotePhase, type TakeoverZoomMode } from './takeover_surface_helpers';

  interface Props {
    targetDisplayName: string;
    phase: RemotePhase;
    frameWidth: number;
    frameHeight: number;
    latencyMs: number;
    isLocalOrEmptyTarget: boolean;
    fullscreen: boolean;
    zoomMode: TakeoverZoomMode;
    zoomPct: number;
    onConnect: () => void;
    onDisconnect: () => void;
    onEmergencyStop: () => void;
    onToggleFullscreen: () => void;
    onZoomFit: () => void;
    onZoomOut: () => void;
    onZoomReset: () => void;
    onZoomIn: () => void;
  }

  let {
    targetDisplayName,
    phase,
    frameWidth,
    frameHeight,
    latencyMs,
    isLocalOrEmptyTarget,
    fullscreen,
    zoomMode,
    zoomPct,
    onConnect,
    onDisconnect,
    onEmergencyStop,
    onToggleFullscreen,
    onZoomFit,
    onZoomOut,
    onZoomReset,
    onZoomIn,
  }: Props = $props();
</script>

<div class="bf-tk-bar" data-testid="takeover-toolbar">
  <div class="bf-tk-meta">
    <strong class="bf-tk-title" title={targetDisplayName}>{targetDisplayName}</strong>
    <span
      class="bf-tk-badge"
      class:is-ok={phase === 'streaming'}
      class:is-warn={phase === 'connecting' || phase === 'disconnected'}
      class:is-err={phase === 'error' || phase === 'stopping'}
      data-testid="takeover-phase-badge"
    >
      {formatRemotePhaseLabel(phase)}
    </span>
    {#if frameWidth > 0}
      <span class="bf-tk-res">{frameWidth}×{frameHeight}</span>
    {/if}
    {#if latencyMs > 0}<span class="bf-tk-lat">{latencyMs} ms</span>{/if}
  </div>

  <div class="bf-tk-acts">
    <div class="bf-tk-zoom" role="group" aria-label="画面缩放控制">
      <button
        type="button"
        class="bf-tk-zbtn"
        class:is-active={zoomMode === 'fit'}
        data-testid="takeover-zoom-fit-btn"
        onclick={onZoomFit}
      >
        自适应
      </button>
      <button
        type="button"
        class="bf-tk-zbtn"
        data-testid="takeover-zoom-out-btn"
        disabled={zoomMode === 'scale' && zoomPct <= TAKEOVER_ZOOM_MIN}
        aria-label="缩小"
        onclick={onZoomOut}
      >
        -
      </button>
      <button
        type="button"
        class="bf-tk-zbtn bf-tk-zpct"
        class:is-active={zoomMode === 'scale'}
        data-testid="takeover-zoom-reset-btn"
        aria-label="重置缩放 100%"
        onclick={onZoomReset}
      >
        {zoomMode === 'fit' ? '100%' : `${zoomPct}%`}
      </button>
      <button
        type="button"
        class="bf-tk-zbtn"
        data-testid="takeover-zoom-in-btn"
        disabled={zoomMode === 'scale' && zoomPct >= TAKEOVER_ZOOM_MAX}
        aria-label="放大"
        onclick={onZoomIn}
      >
        +
      </button>
    </div>

    <button
      type="button"
      class="bf-tk-btn"
      class:is-active={fullscreen}
      data-testid="takeover-fullscreen-btn"
      onclick={onToggleFullscreen}
    >
      {fullscreen ? '退出全屏' : '全屏'}
    </button>

    {#if !isLocalOrEmptyTarget && (phase === 'error' || phase === 'disconnected' || phase === 'idle')}
      <button
        type="button"
        class="bf-tk-btn-pri"
        data-testid="takeover-connect-btn"
        onclick={onConnect}
      >
        重新连接
      </button>
    {:else if !isLocalOrEmptyTarget && (phase === 'connecting' || phase === 'streaming')}
      <button
        type="button"
        class="bf-tk-btn"
        data-testid="takeover-disconnect-btn"
        onclick={onDisconnect}
      >
        断开
      </button>
    {/if}

    <button
      type="button"
      class="bf-tk-stop"
      data-testid="takeover-emergency-stop-btn"
      disabled={phase === 'stopping'}
      onclick={onEmergencyStop}
    >
      结束
    </button>
  </div>
</div>

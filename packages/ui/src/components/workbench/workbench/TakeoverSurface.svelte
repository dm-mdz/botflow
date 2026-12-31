<script lang="ts">
  import { untrack } from 'svelte';
  import './takeover_surface.css';
  import { isEn, t } from '../../../lib/i18n/index.svelte';
  import { callRemoteRpc } from '../../../bindings/actions/remote_rpc_actions';
  import { formatRpcError } from '../../../bindings/actions/rpc_error_helper';
  import { hostBridge, isControlOnlyHost } from '../../../app/host_platform_adapter';
  import { pushRouter, TOPICS } from '../../../bindings/actions/workbench_rpc_actions';
  import { clusterStore } from '../../../bindings/cluster.svelte';
  import { remoteDeskStore } from '../../../bindings/remote_desk.svelte';
  import TakeoverStateOverlay from './TakeoverStateOverlay.svelte';
  import TakeoverToolbar from './TakeoverToolbar.svelte';
  import {
    attachFullscreenBodyPortal,
    attachNativeH264Lifecycle,
    createTakeoverInputController,
    drawDataUrlToCanvas,
    formatPolicyDisabledMessage,
    isLocalOrEmptyRemoteTarget,
    parseTakeoverToolStateEvent,
    REMOTE_CONTROL_ENABLE_CMD,
    resolveRemoteTargetDisplayName,
    stepTakeoverZoom,
    type RemotePhase,
    type TakeoverZoomMode,
  } from './takeover_surface_helpers';

  interface Props {
    projId?: number | null;
    targetDeviceId: string;
    onClose?: () => void;
  }

  let { projId = null, targetDeviceId, onClose }: Props = $props();

  let wrapEl: HTMLElement | undefined = $state();
  let canvasEl: HTMLCanvasElement | undefined = $state();
  let phase = $state<RemotePhase>('idle');
  let inputBlocked = $state(false);
  let frameWidth = $state(0);
  let frameHeight = $state(0);
  let frameSeq = $state(0);
  let latencyMs = $state(0);
  let lockedScreenFallback = $state(false);
  let lastError = $state<string | null>(null);
  let policyDisabled = $state(false);
  let cliCopied = $state(false);
  let stopErr = $state<string | null>(null);
  let inputErr = $state<string | null>(null);
  let nativeH264Attached = $state(false);
  let canvasFramesActive = $state(false);
  let fullscreen = $state(false);
  let zoomMode = $state<TakeoverZoomMode>('fit');
  let zoomPct = $state(100);
  let streamRequested = false;
  let autoConnectedDeviceId = '';

  const scaledCanvasStyle = $derived.by(() => {
    if (zoomMode === 'fit') return '';
    if (frameWidth > 0 && frameHeight > 0) {
      const w = Math.max(1, Math.round((frameWidth * zoomPct) / 100));
      const h = Math.max(1, Math.round((frameHeight * zoomPct) / 100));
      return `width:${w}px;height:${h}px;`;
    }
    return `width:${zoomPct}%;height:${zoomPct}%;`;
  });

  $effect(() => {
    if (!fullscreen || typeof window === 'undefined') return;
    const cleanupPortal = wrapEl ? attachFullscreenBodyPortal(wrapEl) : () => {};
    const onKey = (ev: KeyboardEvent): void => {
      if (ev.key !== 'Escape') return;
      ev.preventDefault();
      fullscreen = false;
    };
    const onBack = (ev: Event): void => {
      const detail = (ev as CustomEvent<{ handled?: boolean; layer?: string }>).detail;
      if (detail?.handled) return;
      if (detail) {
        detail.handled = true;
        detail.layer = 'takeover_fullscreen';
      }
      ev.preventDefault();
      fullscreen = false;
    };
    window.addEventListener('keydown', onKey);
    window.addEventListener('bf:phone-back', onBack);
    return () => {
      window.removeEventListener('keydown', onKey);
      window.removeEventListener('bf:phone-back', onBack);
      cleanupPortal();
    };
  });

  function handleZoomFit(): void {
    zoomMode = 'fit';
    zoomPct = 100;
  }
  function handleZoomReset(): void {
    zoomMode = 'scale';
    zoomPct = 100;
  }
  const handleZoomStep = (delta: -1 | 1): void => {
    zoomPct = stepTakeoverZoom(zoomMode === 'fit' ? 100 : zoomPct, delta);
    zoomMode = 'scale';
  };

  const controlOnly = $derived(isControlOnlyHost());
  const normalizedTargetId = $derived(targetDeviceId.trim());
  const targetNode = $derived(normalizedTargetId ? clusterStore.nodes.find((n) => n.deviceId === normalizedTargetId) : undefined);
  const isLocalOrEmptyTarget = $derived(isLocalOrEmptyRemoteTarget(normalizedTargetId, clusterStore.status.localDeviceId, targetNode, controlOnly));
  const targetDisplayName = $derived(resolveRemoteTargetDisplayName(normalizedTargetId, targetNode, isLocalOrEmptyTarget, t, controlOnly));
  const canSendInput = $derived(phase === 'streaming' && !inputBlocked && ((frameWidth > 0 && frameHeight > 0) || nativeH264Attached));

  function detachNativeH264(): void {
    if (!nativeH264Attached) return;
    nativeH264Attached = false;
    void hostBridge.nativeH264?.detach().catch(() => undefined);
  }

  function sendStreamStop(): Promise<void> {
    detachNativeH264();
    canvasFramesActive = false;
    if (!streamRequested && phase !== 'streaming' && phase !== 'connecting') return Promise.resolve();
    streamRequested = false;
    return callRemoteRpc('tool.cu.action', { proj_id: projId ?? 0, action: 'stream_stop', target_device_id: targetDeviceId })
      .then(() => undefined)
      .catch(() => undefined);
  }

  $effect(() => {
    const unsub = pushRouter.onTopic(TOPICS.TOPIC_TOOL_STATE, (payload) => {
      const isPrimaryTarget = Boolean(targetNode?.isPrimary || (normalizedTargetId && normalizedTargetId === clusterStore.status.primaryDeviceId));
      const ev = parseTakeoverToolStateEvent(payload, targetDeviceId, frameWidth, frameHeight, frameSeq, { isPrimaryTarget });
      if (ev.kind === 'permission_denied') {
        streamRequested = false;
        phase = 'error';
        inputBlocked = true;
        lastError = ev.error;
      } else if (ev.kind === 'stopped') {
        streamRequested = false;
        canvasFramesActive = false;
        phase = 'disconnected';
        inputBlocked = true;
      } else if (ev.kind === 'frame') {
        if (!canvasFramesActive) {
          canvasFramesActive = true;
          detachNativeH264();
        }
        phase = 'streaming';
        inputBlocked = false;
        frameWidth = ev.width;
        frameHeight = ev.height;
        frameSeq = ev.frameSeq;
        if (ev.latencyMs !== undefined) latencyMs = ev.latencyMs;
        lockedScreenFallback = ev.lockedScreen;
        drawDataUrlToCanvas(() => canvasEl, ev.dataUrl, ev.width, ev.height);
      }
    });
    return () => {
      unsub();
      void sendStreamStop();
    };
  });

  const nativeH264Eligible = $derived(
    Boolean(hostBridge.nativeH264) && !canvasFramesActive && !isLocalOrEmptyTarget && Boolean(normalizedTargetId) && (phase === 'connecting' || phase === 'streaming'),
  );

  $effect(() => {
    const h264 = hostBridge.nativeH264;
    const el = canvasEl;
    const devId = normalizedTargetId;
    if (!nativeH264Eligible || !h264 || !el || !devId) {
      untrack(() => detachNativeH264());
      return;
    }
    return attachNativeH264Lifecycle({
      h264,
      el,
      deviceId: devId,
      isAttached: () => untrack(() => nativeH264Attached),
      detach: detachNativeH264,
      onAttachResult: (attached) => {
        nativeH264Attached = attached;
        if (attached && untrack(() => phase) === 'connecting') {
          phase = 'streaming';
          if (untrack(() => frameSeq) === 0) frameSeq = 1;
        }
      },
    });
  });

  $effect(() => {
    if (isLocalOrEmptyTarget) return;
    const devId = normalizedTargetId;
    if (!devId || autoConnectedDeviceId === devId) return;
    if (untrack(() => phase) !== 'idle') return;
    autoConnectedDeviceId = devId;
    untrack(() => void startConnect());
  });

  $effect(() => {
    if (policyDisabled && clusterStore.status.remoteControlEnabled && untrack(() => phase) === 'error') {
      untrack(() => void startConnect());
    }
  });

  async function startConnect(): Promise<void> {
    if (isLocalOrEmptyTarget) return;
    stopErr = null;
    inputErr = null;
    lastError = null;
    policyDisabled = false;
    const node = clusterStore.nodes.find((n) => n.deviceId === targetDeviceId);
    if (node && !node.online) {
      phase = 'error';
      inputBlocked = true;
      lastError = `目标节点 ${node.name} 当前离线`;
      return;
    }
    try {
      const policy = await callRemoteRpc<{ allow_desktop_takeover?: boolean }>(
        'dev.remote_control.policy',
        { action: 'get', ...(targetDeviceId ? { target_device_id: targetDeviceId } : {}) },
      );
      if (policy?.allow_desktop_takeover === false) {
        phase = 'error'; inputBlocked = true; policyDisabled = true; lastError = formatPolicyDisabledMessage(isEn());
        return;
      }
      phase = 'connecting';
      inputBlocked = false;
      streamRequested = true;
      const startRes = await callRemoteRpc<{
        ok?: boolean;
        permission_denied?: boolean;
        status?: string;
        error?: string;
        message?: string;
      }>('tool.cu.action', {
        proj_id: projId ?? 0,
        action: 'stream_start',
        target_device_id: targetDeviceId,
      });
      if (startRes?.permission_denied === true || startRes?.status === 'permission_denied') {
        streamRequested = false;
        phase = 'error';
        inputBlocked = true;
        lastError =
          startRes.error || startRes.message || '系统屏幕录制或辅助功能权限未授予，无法启动远控画面流';
        return;
      }
      await clusterStore.refreshCuaStatus().catch(() => undefined);
    } catch (err) {
      streamRequested = false;
      phase = 'error';
      inputBlocked = true;
      const rawMsg = err instanceof Error ? err.message : '';
      if (/allow_desktop_takeover/i.test(rawMsg)) {
        policyDisabled = true;
        lastError = formatPolicyDisabledMessage(isEn());
      } else {
        lastError = formatRpcError(err, '读取远控策略失败');
      }
    }
  }

  async function copyEnableCommand(): Promise<void> {
    try { await navigator.clipboard?.writeText(REMOTE_CONTROL_ENABLE_CMD); cliCopied = true; setTimeout(() => { cliCopied = false; }, 2000); } catch (err) { void err; }
  }

  function handleDisconnect(): void {
    inputCtrl.resetDrag();
    sendStreamStop();
    phase = 'disconnected';
    inputBlocked = true;
  }

  async function handleEmergencyStop(): Promise<void> {
    stopErr = null;
    inputCtrl.resetDrag();
    phase = 'stopping';
    inputBlocked = true;
    const stopPromise = sendStreamStop();
    if (controlOnly) {
      await stopPromise;
      if (remoteDeskStore.state.afarSessionId && (!normalizedTargetId || remoteDeskStore.state.targetDeviceId === normalizedTargetId)) {
        await remoteDeskStore.closeStandaloneAfar(clusterStore.status.localDeviceId || 'mobile_viewer', 'emergency_stop').catch(() => undefined);
      }
      fullscreen = false;
      phase = 'disconnected';
      onClose?.();
      return;
    }
    try {
      await clusterStore.setRemoteControlPolicy(false, true, targetDeviceId);
      await clusterStore.forceReleaseCuaLease(targetDeviceId).catch(() => undefined);
      fullscreen = false;
      phase = 'disconnected';
      onClose?.();
    } catch (err) {
      phase = 'error';
      stopErr = formatRpcError(err, '结束远控失败，本地输入已封锁，请重试');
    }
  }

  const inputCtrl = createTakeoverInputController({
    getCanvas: () => canvasEl,
    canSendInput: () => canSendInput,
    getFrameMeta: () => ({ width: frameWidth, height: frameHeight, frameSeq }),
    getTarget: () => ({ projId, targetDeviceId }),
    onInputError: (msg) => {
      inputErr = msg;
    },
  });
</script>

<section
  bind:this={wrapEl}
  class="bf-tk-wrap"
  class:is-fullscreen={fullscreen}
  data-testid="takeover-surface"
  data-fullscreen={fullscreen ? 'true' : 'false'}
  data-zoom-mode={zoomMode}
  data-zoom-pct={String(zoomPct)}
  aria-label="远程桌面画布"
>
  <TakeoverToolbar
    {targetDisplayName}
    {phase}
    {frameWidth}
    {frameHeight}
    {latencyMs}
    {isLocalOrEmptyTarget}
    {fullscreen}
    {zoomMode}
    {zoomPct}
    onConnect={() => void startConnect()}
    onDisconnect={handleDisconnect}
    onEmergencyStop={() => void handleEmergencyStop()}
    onToggleFullscreen={() => (fullscreen = !fullscreen)}
    onZoomFit={handleZoomFit}
    onZoomOut={() => handleZoomStep(-1)}
    onZoomReset={handleZoomReset}
    onZoomIn={() => handleZoomStep(1)}
  />

  {#if stopErr}
    <div class="bf-tk-err" role="alert" data-testid="takeover-stop-error">
      <span>{stopErr}</span>
      <button type="button" class="bf-tk-btn" onclick={() => void handleEmergencyStop()}>
        重试结束
      </button>
    </div>
  {/if}
  {#if inputErr}
    <p class="bf-tk-err" role="alert" data-testid="takeover-input-error">{inputErr}</p>
  {/if}

  <div class="bf-tk-stage" class:is-zoomed={zoomMode === 'scale'}>
    <canvas
      bind:this={canvasEl}
      class="bf-tk-canvas"
      class:is-blocked={!canSendInput}
      class:is-zoomed={zoomMode === 'scale'}
      style={scaledCanvasStyle}
      tabindex="0"
      aria-label="远程桌面交互画布"
      data-testid="takeover-canvas"
      data-native-h264={nativeH264Attached ? 'true' : 'false'}
      onpointerdown={inputCtrl.onPointerDown}
      onpointerup={(ev) => void inputCtrl.onPointerUp(ev)}
      ondblclick={(ev) => void inputCtrl.onDblClick(ev)}
      oncontextmenu={(ev) => ev.preventDefault()}
      onwheel={(ev) => void inputCtrl.onWheel(ev)}
      onkeydown={(ev) => void inputCtrl.onKeyDown(ev)}
    ></canvas>

    {#if lockedScreenFallback && phase === 'streaming'}
      <span class="bf-tk-lock" data-testid="takeover-lockscreen-badge">
        目标机已锁屏（回退画面）
      </span>
    {/if}

    {#if phase !== 'streaming'}
      <TakeoverStateOverlay
        {phase}
        {isLocalOrEmptyTarget}
        {controlOnly}
        {lastError}
        {policyDisabled}
        {cliCopied}
        {targetDisplayName}
        onCopyEnableCommand={() => void copyEnableCommand()}
        onReconnect={() => void startConnect()}
      />
    {/if}
  </div>
</section>

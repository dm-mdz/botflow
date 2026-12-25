<script lang="ts">
  import { untrack } from 'svelte';
  import './takeover-surface.css';
  import { isEn, t } from '../../lib/i18n/index.svelte';
  import { rpcClient } from '../../rpc/client';
  import { formatRpcError } from '../../rpc/error-format';
  import { hostBridge, isControlOnlyHost } from '../../rpc/host_bridge';
  import { pushRouter, TOPICS } from '../../rpc/push_router';
  import { clusterStore } from '../../stores/cluster.svelte';
  import {
    attachNativeH264Lifecycle,
    createTakeoverInputController,
    drawDataUrlToCanvas,
    formatPolicyDisabledMessage,
    formatRemotePhaseLabel,
    isLocalOrEmptyRemoteTarget,
    parseTakeoverToolStateEvent,
    REMOTE_CONTROL_ENABLE_CMD,
    resolveRemoteTargetDisplayName,
    type RemotePhase,
  } from './takeover-surface-helpers';

  interface Props {
    projId?: number | null;
    targetDeviceId: string;
    onClose?: () => void;
  }

  let { projId = null, targetDeviceId, onClose }: Props = $props();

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
  let streamRequested = false;
  let autoConnectedDeviceId = '';

  const controlOnly = $derived(isControlOnlyHost());
  const normalizedTargetId = $derived(targetDeviceId.trim());
  const targetNode = $derived(
    normalizedTargetId
      ? clusterStore.nodes.find((n) => n.deviceId === normalizedTargetId)
      : undefined,
  );
  const isLocalOrEmptyTarget = $derived(
    isLocalOrEmptyRemoteTarget(
      normalizedTargetId,
      clusterStore.status.localDeviceId,
      targetNode,
      controlOnly,
    ),
  );
  const targetDisplayName = $derived(
    resolveRemoteTargetDisplayName(
      normalizedTargetId,
      targetNode,
      isLocalOrEmptyTarget,
      t,
      controlOnly,
    ),
  );

  const canSendInput = $derived(
    phase === 'streaming' &&
      !inputBlocked &&
      ((frameWidth > 0 && frameHeight > 0) || nativeH264Attached),
  );

  function detachNativeH264(): void {
    if (!nativeH264Attached) return;
    nativeH264Attached = false;
    void hostBridge.nativeH264?.detach().catch(() => undefined);
  }

  function sendStreamStop(): void {
    detachNativeH264();
    if (!streamRequested && phase !== 'streaming' && phase !== 'connecting') return;
    streamRequested = false;
    void rpcClient
      .call('tool.cu.action', {
        proj_id: projId ?? 0,
        action: 'stream_stop',
        target_device_id: targetDeviceId,
      })
      .catch(() => undefined);
  }

  $effect(() => {
    const unsub = pushRouter.onTopic(TOPICS.TOPIC_TOOL_STATE, (payload) => {
      const ev = parseTakeoverToolStateEvent(
        payload,
        targetDeviceId,
        frameWidth,
        frameHeight,
        frameSeq,
      );
      if (ev.kind === 'permission_denied') {
        streamRequested = false;
        phase = 'error';
        inputBlocked = true;
        lastError = ev.error;
      } else if (ev.kind === 'stopped') {
        streamRequested = false;
        phase = 'disconnected';
        inputBlocked = true;
      } else if (ev.kind === 'frame') {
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
      sendStreamStop();
    };
  });

  const nativeH264Eligible = $derived(
    Boolean(hostBridge.nativeH264) && !isLocalOrEmptyTarget && Boolean(normalizedTargetId) && (phase === 'connecting' || phase === 'streaming'),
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
      const policy = await rpcClient.call<{ allow_desktop_takeover?: boolean }>(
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
      const startRes = await rpcClient.call<{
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
    try { await navigator.clipboard?.writeText(REMOTE_CONTROL_ENABLE_CMD); cliCopied = true; setTimeout(() => { cliCopied = false; }, 2000); } catch { /* ignore */ }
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
    sendStreamStop();
    try {
      await clusterStore.setRemoteControlPolicy(false, true, targetDeviceId);
      await clusterStore.forceReleaseCuaLease(targetDeviceId).catch(() => undefined);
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

<section class="bf-tk-wrap" data-testid="takeover-surface" aria-label="远程桌面画布">
  <div class="bf-tk-bar">
    <div class="bf-tk-meta">
      <strong class="bf-tk-title" title={targetDisplayName}>{targetDisplayName}</strong>
      <span
        class="bf-pp-badge"
        class:is-ok={phase === 'streaming'}
        class:is-warn={phase === 'connecting' || phase === 'disconnected'}
        class:is-err={phase === 'error' || phase === 'stopping'}
        data-testid="takeover-phase-badge"
      >
        {formatRemotePhaseLabel(phase)}
      </span>
      {#if frameWidth > 0}
        <span class="bf-st-mono">{frameWidth}×{frameHeight}</span>
      {/if}
      {#if latencyMs > 0}<span class="bf-tk-lat">{latencyMs} ms</span>{/if}
    </div>
    <div class="bf-pp-acts">
      {#if !isLocalOrEmptyTarget && (phase === 'error' || phase === 'disconnected' || phase === 'idle')}
        <button
          type="button"
          class="bf-st-pri"
          data-testid="takeover-connect-btn"
          onclick={() => void startConnect()}
        >
          重新连接
        </button>
      {:else if !isLocalOrEmptyTarget && (phase === 'connecting' || phase === 'streaming')}
        <button
          type="button"
          class="bf-st-sec"
          data-testid="takeover-disconnect-btn"
          onclick={handleDisconnect}
        >
          断开
        </button>
      {/if}
      <button
        type="button"
        class="bf-tk-stop"
        data-testid="takeover-emergency-stop-btn"
        disabled={phase === 'stopping'}
        onclick={() => void handleEmergencyStop()}
      >
        结束
      </button>
    </div>
  </div>

  {#if stopErr}
    <div class="bf-st-err" role="alert" data-testid="takeover-stop-error">
      <span>{stopErr}</span>
      <button type="button" class="bf-st-sec" onclick={() => void handleEmergencyStop()}>
        重试结束
      </button>
    </div>
  {/if}
  {#if inputErr}
    <p class="bf-st-err" role="alert" data-testid="takeover-input-error">{inputErr}</p>
  {/if}

  <div class="bf-tk-stage">
    <canvas
      bind:this={canvasEl}
      class="bf-tk-canvas"
      class:is-blocked={!canSendInput}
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
      <div class="bf-tk-overlay" data-testid="takeover-state-overlay">
        {#if isLocalOrEmptyTarget}
          <p class="bf-tk-local-empty" data-testid="takeover-local-empty-notice">
            {controlOnly
              ? t('当前暂无可远程连接的在线电脑')
              : t('当前暂无可远程连接的其他设备（本机无需远程控制自己）')}
          </p>
        {:else if phase === 'error'}
          <p class="bf-st-err" role="alert" data-testid="takeover-error-msg">
            {lastError ?? '远控建连失败'}
          </p>
          {#if policyDisabled}
            <code class="bf-tk-cli-cmd" data-testid="takeover-cli-cmd">{REMOTE_CONTROL_ENABLE_CMD}</code>
          {/if}
          <div class="bf-pp-acts">
            {#if policyDisabled}
              <button type="button" class="bf-st-pri" data-testid="takeover-copy-cli-btn" onclick={() => void copyEnableCommand()}>
                {cliCopied ? t('已复制') : isEn() ? 'Copy Command' : '复制命令'}
              </button>
            {/if}
            <button
              type="button"
              class={policyDisabled ? 'bf-st-sec' : 'bf-st-pri'}
              data-testid="takeover-overlay-reconnect-btn"
              onclick={() => void startConnect()}
            >
              重新连接
            </button>
          </div>
        {:else if phase === 'disconnected'}
          <p data-testid="takeover-disconnected-banner">远控已断开</p>
          <button
            type="button"
            class="bf-st-pri"
            data-testid="takeover-overlay-reconnect-btn"
            onclick={() => void startConnect()}
          >
            重新连接
          </button>
        {:else if phase === 'stopping'}
          <p>正在结束远程控制…</p>
        {:else}
          <p>正在连接 {targetDisplayName}…</p>
        {/if}
      </div>
    {/if}
  </div>
</section>

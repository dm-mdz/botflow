<script lang="ts">
  import './device_remote_desk_popover.css';
  import { t } from '../../../lib/i18n/index.svelte';
  import { isControlOnlyHost } from '../../../app/host_platform_adapter';
  import { formatDeviceLabel, type ClusterNode } from '../../../bindings/cluster.svelte';
  import {
    remoteDeskStore,
    type RemoteDeviceActiveSession,
    type RemoteDisplayInfo,
    type RemoteInputMode,
  } from '../../../bindings/remote_desk.svelte';
  import { UiIcon } from '../../common';
  import {
    computePopoverStyle,
    FPS_OPTIONS,
    INPUT_MODES,
    mapRemoteDeskErrorKey,
    matchResolutionKey,
    RESOLUTION_PRESETS,
  } from './device_remote_desk_helpers';

  interface Props {
    node: ClusterNode;
    open: boolean;
    anchorEl?: HTMLElement | null;
    onClose: () => void;
  }

  let { node, open, anchorEl = null, onClose }: Props = $props();

  let loading = $state(false);
  let busy = $state(false);
  let allowTakeover = $state(false);
  let activeSessions = $state(0);
  let displays = $state<readonly RemoteDisplayInfo[]>([]);
  let activeSession = $state<RemoteDeviceActiveSession | null>(null);
  let selectedDisplayId = $state(0);
  let selectedResKey = $state('1920x1080');
  let selectedFps = $state(30);
  let hideCursor = $state(false);
  let selectedInputMode = $state<RemoteInputMode>('shared_yield');
  let feedbackMsg = $state<string | null>(null);
  let feedbackErr = $state<string | null>(null);
  let inspectSeq = 0;

  const controlOnly = $derived(isControlOnlyHost());
  const deviceTitle = $derived(formatDeviceLabel(node.deviceId, node));
  const hasActiveSession = $derived(activeSession !== null);
  const canDisconnect = $derived(hasActiveSession || (!controlOnly && activeSessions > 0));
  const popStyle = $derived(open ? computePopoverStyle(anchorEl) : '');

  function resetSessionControls(nextDisplays: readonly RemoteDisplayInfo[] = []): void {
    activeSession = null;
    displays = nextDisplays;
    const primary = nextDisplays.find((d) => d.is_primary) ?? nextDisplays[0];
    selectedDisplayId = primary?.display_id ?? 0;
    selectedResKey = '1920x1080';
    selectedFps = 30;
    hideCursor = false;
    selectedInputMode = 'shared_yield';
  }

  async function refreshSnapshot(targetId = node.deviceId, resetBeforeFetch = false): Promise<void> {
    if (!targetId) return;
    const reqSeq = ++inspectSeq;
    if (resetBeforeFetch) {
      feedbackMsg = null;
      activeSessions = 0;
      resetSessionControls([]);
      allowTakeover = node.remoteControlAllowed !== false;
    }
    loading = true;
    feedbackErr = null;
    try {
      const snap = await remoteDeskStore.inspectDeviceRemoteDesk(targetId);
      if (reqSeq !== inspectSeq || !open || node.deviceId !== targetId) return;
      if (!snap.ok) {
        activeSessions = 0;
        resetSessionControls([]);
        feedbackErr = t(mapRemoteDeskErrorKey(snap.statusError ?? snap.error));
        return;
      }
      allowTakeover = snap.allowDesktopTakeover;
      activeSessions = snap.activeSessions;
      if (snap.statusError) {
        resetSessionControls([]);
        feedbackErr = t(mapRemoteDeskErrorKey(snap.statusError));
        return;
      }
      if (snap.activeSession) {
        displays = snap.displays;
        activeSession = snap.activeSession;
        selectedDisplayId = snap.activeSession.display_id;
        selectedResKey = matchResolutionKey(snap.activeSession.width, snap.activeSession.height);
        selectedFps = FPS_OPTIONS.includes(snap.activeSession.fps as 15 | 30 | 60) ? snap.activeSession.fps : 30;
        selectedInputMode = snap.activeSession.input_mode;
      } else {
        resetSessionControls(snap.displays);
      }
    } finally {
      if (reqSeq === inspectSeq) loading = false;
    }
  }

  function handleClosedCycle(): void {
    inspectSeq += 1;
    queueMicrotask(() => {
      if (!open) loading = false;
    });
  }

  $effect(() => {
    const isOpen = open;
    const targetId = node.deviceId;
    if (!isOpen) {
      handleClosedCycle();
      return;
    }
    void refreshSnapshot(targetId, true);
    const onKeyDown = (ev: KeyboardEvent): void => {
      if (ev.key === 'Escape') onClose();
    };
    window.addEventListener('keydown', onKeyDown);
    return () => window.removeEventListener('keydown', onKeyDown);
  });

  async function handleTogglePolicy(): Promise<void> {
    if (controlOnly || busy || !node.online) return;
    const targetId = node.deviceId;
    const reqSeq = inspectSeq;
    busy = true;
    feedbackMsg = null;
    feedbackErr = null;
    try {
      const res = await remoteDeskStore.setRemoteControlPolicy(!allowTakeover, targetId);
      if (reqSeq !== inspectSeq || !open || node.deviceId !== targetId) return;
      if (!res.ok) { feedbackErr = t(mapRemoteDeskErrorKey(res.error)); return; }
      allowTakeover = res.allow_desktop_takeover;
      activeSessions = res.active_sessions;
      if (!allowTakeover) activeSession = null;
      feedbackMsg = allowTakeover ? t('已开启远程桌面接入') : t('已关闭远程桌面接入');
    } finally { busy = false; }
  }

  async function handleApplyDisplay(): Promise<void> {
    if (!activeSession || busy) return;
    const targetId = node.deviceId;
    const reqSeq = inspectSeq;
    const preset = RESOLUTION_PRESETS.find((p) => p.key === selectedResKey) ?? RESOLUTION_PRESETS[1];
    busy = true;
    feedbackMsg = null;
    feedbackErr = null;
    try {
      const res = await remoteDeskStore.applyDeviceDisplaySet({
        target_device_id: targetId, session_id: activeSession.session_id,
        display_id: selectedDisplayId, max_width: preset.width, max_height: preset.height,
        fps: selectedFps, chroma444: false, no_cursor: hideCursor, force_idr: false,
      });
      if (reqSeq !== inspectSeq || !open || node.deviceId !== targetId) return;
      if (!res.ok) { feedbackErr = t(mapRemoteDeskErrorKey(res.error)); return; }
      feedbackMsg = t('已应用显示参数');
    } finally { busy = false; }
  }

  async function handleSelectInputMode(mode: RemoteInputMode): Promise<void> {
    if (!activeSession || busy) return;
    const targetId = node.deviceId;
    const reqSeq = inspectSeq;
    busy = true;
    feedbackMsg = null;
    feedbackErr = null;
    try {
      const res = await remoteDeskStore.applyDeviceInputPolicy({
        targetDeviceId: targetId, sessionId: activeSession.session_id, inputMode: mode,
        audioDown: activeSession.audio_down, audioUp: activeSession.audio_up,
        releaseModifiers: mode === 'view_only',
      });
      if (reqSeq !== inspectSeq || !open || node.deviceId !== targetId) return;
      if (!res.ok) { feedbackErr = t(mapRemoteDeskErrorKey(res.error)); return; }
      selectedInputMode = res.inputMode ?? mode;
      activeSession = { ...activeSession, input_mode: selectedInputMode };
      feedbackMsg = t('输入控制模式已更新');
    } finally { busy = false; }
  }

  async function handleDisconnect(): Promise<void> {
    if (!canDisconnect || busy) return;
    const targetId = node.deviceId;
    const reqSeq = inspectSeq;
    busy = true;
    feedbackMsg = null;
    feedbackErr = null;
    try {
      if (activeSession) {
        const res = await remoteDeskStore.closeDeviceRemoteSession({
          targetDeviceId: targetId, sessionId: activeSession.session_id,
          viewerDeviceId: activeSession.viewer_device_id, reason: 'user_close',
        });
        if (reqSeq !== inspectSeq || !open || node.deviceId !== targetId) return;
        if (!res.ok) { feedbackErr = t(mapRemoteDeskErrorKey(res.error)); return; }
        activeSession = null;
        activeSessions = Math.max(0, activeSessions - 1);
        feedbackMsg = t('已断开当前远程会话');
        return;
      }
      const disc = await remoteDeskStore.disconnectAllRemoteControl(targetId);
      if (reqSeq !== inspectSeq || !open || node.deviceId !== targetId) return;
      if (!disc.ok) { feedbackErr = t(mapRemoteDeskErrorKey(disc.error)); return; }
      activeSessions = disc.active_sessions;
      feedbackMsg = t('已断开该设备全部远程会话');
    } finally { busy = false; }
  }
</script>

{#if open}
  <div
    class="bf-afar-backdrop"
    data-testid="device-remote-desk-backdrop"
    role="presentation"
    onclick={(ev) => {
      ev.stopPropagation();
      onClose();
    }}
  ></div>

  <div
    class="bf-afar-pop"
    style={popStyle}
    role="dialog"
    aria-label={t('远程桌面设置')}
    data-testid="device-remote-desk-popover"
    data-device-id={node.deviceId}
  >
    <header class="bf-afar-head">
      <div class="bf-afar-title-wrap">
        <span class="bf-afar-dot" class:is-online={node.online} aria-hidden="true"></span>
        <h3 class="bf-afar-title">{deviceTitle}</h3>
      </div>
      <div class="bf-afar-head-acts">
        <button type="button" class="bf-afar-icon-btn" disabled={loading || busy} aria-label={t('刷新状态')} data-testid="afar-popover-refresh" onclick={() => void refreshSnapshot()}>
          <UiIcon name="refresh" size={14} />
        </button>
        <button type="button" class="bf-afar-icon-btn" aria-label={t('关闭')} data-testid="afar-popover-close" onclick={onClose}>
          <UiIcon name="x" size={14} />
        </button>
      </div>
    </header>

    <div class="bf-afar-sec" data-testid="afar-popover-policy-sec">
      <div class="bf-afar-row">
        <span class="bf-afar-sec-label">
          <UiIcon name="shield" size={13} />
          <span>{t('远程桌面接入')}</span>
        </span>
        {#if controlOnly}
          <span class="bf-afar-pill" class:is-on={allowTakeover} data-testid="afar-popover-policy-readonly">
            {allowTakeover ? t('已开启') : t('已关闭')}
          </span>
        {:else}
          <button
            type="button"
            role="switch"
            aria-checked={allowTakeover}
            aria-label={t('允许远程桌面接入')}
            class="bf-afar-switch"
            class:is-on={allowTakeover}
            disabled={loading || busy || !node.online}
            data-testid="afar-popover-policy-switch"
            onclick={() => void handleTogglePolicy()}
          >
            <span class="bf-afar-switch-knob"></span>
          </button>
        {/if}
      </div>
      {#if controlOnly}
        <p class="bf-afar-hint">{t('仅主机桌面端可修改远控接入开关')}</p>
      {/if}
    </div>

    <div class="bf-afar-sec" data-testid="afar-popover-display-sec">
      <div class="bf-afar-row">
        <span class="bf-afar-sec-label">
          <UiIcon name="monitor" size={13} />
          <span>{t('显示与画质')}</span>
        </span>
        <button type="button" class="bf-afar-apply-btn" disabled={!hasActiveSession || busy} data-testid="afar-popover-display-apply" onclick={() => void handleApplyDisplay()}>
          {t('应用')}
        </button>
      </div>
      {#if !hasActiveSession}
        <p class="bf-afar-hint" data-testid="afar-popover-session-hint">
          {t('连接远程桌面后可实时调节画面与输入模式')}
        </p>
      {/if}
      <div class="bf-afar-grid">
        <label class="bf-afar-field is-full">
          <span class="bf-afar-field-label">{t('显示器')}</span>
          <select class="bf-afar-select" disabled={!hasActiveSession || busy} data-testid="afar-popover-display-select" bind:value={selectedDisplayId}>
            {#if displays.length === 0}
              <option value={0}>{t('主显示器')}</option>
            {:else}
              {#each displays as disp (disp.display_id)}
                <option value={disp.display_id}>
                  {disp.name || `Display ${disp.display_id}`} ({disp.width}×{disp.height})
                </option>
              {/each}
            {/if}
          </select>
        </label>
        <label class="bf-afar-field">
          <span class="bf-afar-field-label">{t('分辨率上限')}</span>
          <select class="bf-afar-select" disabled={!hasActiveSession || busy} data-testid="afar-popover-resolution-select" bind:value={selectedResKey}>
            {#each RESOLUTION_PRESETS as preset (preset.key)}
              <option value={preset.key}>{preset.label}</option>
            {/each}
          </select>
        </label>
        <label class="bf-afar-field">
          <span class="bf-afar-field-label">{t('帧率')}</span>
          <select class="bf-afar-select" disabled={!hasActiveSession || busy} data-testid="afar-popover-fps-select" bind:value={selectedFps}>
            {#each FPS_OPTIONS as fps (fps)}
              <option value={fps}>{fps} FPS</option>
            {/each}
          </select>
        </label>
      </div>
      <label class="bf-afar-chk-row">
        <input type="checkbox" disabled={!hasActiveSession || busy} data-testid="afar-popover-nocursor-chk" bind:checked={hideCursor} />
        <span>{t('隐藏远端鼠标指针')}</span>
      </label>
    </div>

    <div class="bf-afar-sec" data-testid="afar-popover-input-sec">
      <span class="bf-afar-sec-label">
        <UiIcon name="sliders" size={13} />
        <span>{t('输入控制模式')}</span>
      </span>
      <div class="bf-afar-seg" role="radiogroup" aria-label={t('输入控制模式')} data-testid="afar-popover-input-mode">
        {#each INPUT_MODES as mode (mode.id)}
          <button
            type="button"
            role="radio"
            aria-checked={selectedInputMode === mode.id}
            class="bf-afar-seg-btn"
            class:is-active={selectedInputMode === mode.id}
            disabled={!hasActiveSession || busy}
            data-testid="afar-popover-mode-{mode.id}"
            onclick={() => void handleSelectInputMode(mode.id)}
          >
            {t(mode.label)}
          </button>
        {/each}
      </div>
    </div>

    <button type="button" class="bf-afar-danger-btn" disabled={!canDisconnect || busy} data-testid="afar-popover-disconnect-btn" onclick={() => void handleDisconnect()}>
      <UiIcon name="power" size={13} />
      <span>{hasActiveSession ? t('断开当前会话') : t('断开全部远程会话')}</span>
    </button>

    {#if feedbackErr}
      <div class="bf-afar-banner is-err" role="alert" data-testid="afar-popover-error">{feedbackErr}</div>
    {:else if feedbackMsg}
      <div class="bf-afar-banner is-ok" role="status" data-testid="afar-popover-status">{feedbackMsg}</div>
    {/if}
  </div>
{/if}

<script lang="ts">
  import './voice-asr-card.css';
  import { t } from '../../lib/i18n/index.svelte';
  import {
    enumerateAudioInputDevices,
    formatDeviceFallbackMessage,
    mapVoiceRecorderError,
    probeMicPermissionAndEnumerate,
    subscribeAudioDeviceChange,
    VoiceMicTester,
    type VoiceAudioInputDevice,
  } from '../../lib/voice-input-devices';
  import { prefsStore } from '../../stores/prefs.svelte';
  import UiIcon from '../common/UiIcon.svelte';

  const METER_THRESHOLDS = [6, 14, 22, 30, 38, 46, 54, 62, 70, 78, 86, 94] as const;

  let devices = $state<VoiceAudioInputDevice[]>([]);
  let hasLabels = $state(false);
  let supported = $state(true);
  let refreshing = $state(false);
  let testing = $state(false);
  let startingTest = $state(false);
  let testLevel = $state(0);
  let micError = $state<string | null>(null);
  let fallbackNotice = $state<string | null>(null);

  const tester = new VoiceMicTester();
  let unmounted = false;
  let refreshSeq = 0;

  const selectedDeviceId = $derived(prefsStore.voiceInputDeviceId);
  const showPreservedFallbackOption = $derived(
    selectedDeviceId !== '' &&
      devices.length === 0,
  );
  const meterStatusText = $derived(
    testing
      ? testLevel >= 8
        ? t('已收到声音')
        : t('试音中 · 请说话测试收音')
      : t('点击试音检测麦克风'),
  );

  function reconcileSelectedDevice(nextDevices: VoiceAudioInputDevice[], labelsReady: boolean): void {
    const savedId = prefsStore.voiceInputDeviceId;
    if (!savedId) return;
    const matched = nextDevices.find((d) => d.deviceId === savedId);
    if (matched) {
      if (labelsReady && matched.label && matched.label !== prefsStore.voiceInputDeviceLabel) {
        prefsStore.setVoiceInputDevice(matched.deviceId, matched.label);
      }
      return;
    }
    if (nextDevices.length > 0) {
      const prevLabel = prefsStore.voiceInputDeviceLabel;
      prefsStore.resetVoiceInputDevice();
      fallbackNotice = formatDeviceFallbackMessage(prevLabel);
    }
  }

  async function refreshDevices(probePermission: boolean): Promise<void> {
    const seq = ++refreshSeq;
    refreshing = true;
    if (probePermission) {
      micError = null;
    }
    try {
      const res = probePermission
        ? await probeMicPermissionAndEnumerate()
        : await enumerateAudioInputDevices();
      if (unmounted || seq !== refreshSeq) return;
      supported = res.supported;
      devices = res.devices;
      hasLabels = res.hasLabels;
      reconcileSelectedDevice(res.devices, res.hasLabels);
    } catch (err) {
      if (unmounted || seq !== refreshSeq) return;
      micError = mapVoiceRecorderError(err) || t('获取麦克风设备列表失败，请重试');
    } finally {
      if (!unmounted && seq === refreshSeq) {
        refreshing = false;
      }
    }
  }

  function stopMicTest(): void {
    tester.stop(false);
    startingTest = false;
    testing = false;
    testLevel = 0;
  }

  async function startMicTest(): Promise<void> {
    micError = null;
    fallbackNotice = null;
    startingTest = true;
    testLevel = 0;
    const ok = await tester.start(
      {
        deviceId: prefsStore.voiceInputDeviceId,
        deviceLabel: prefsStore.voiceInputDeviceLabel,
      },
      {
        onLevel: (lvl) => {
          if (!unmounted) testLevel = lvl;
        },
        onFallback: (_reason, msg) => {
          if (unmounted) return;
          prefsStore.resetVoiceInputDevice();
          fallbackNotice = msg;
        },
        onDeviceEnded: () => {
          if (unmounted) return;
          testing = false;
          startingTest = false;
          testLevel = 0;
          const prevLabel = prefsStore.voiceInputDeviceLabel;
          if (prefsStore.voiceInputDeviceId) {
            prefsStore.resetVoiceInputDevice();
            fallbackNotice = formatDeviceFallbackMessage(prevLabel);
          } else {
            micError = t('当前麦克风已断开，已停止试音');
          }
          void refreshDevices(false);
        },
        onError: (msg) => {
          if (unmounted) return;
          testing = false;
          startingTest = false;
          testLevel = 0;
          micError = msg;
        },
      },
    );
    if (unmounted) {
      tester.stop(false);
      return;
    }
    startingTest = false;
    testing = ok;
    if (!ok) {
      testLevel = 0;
      return;
    }
    if (!hasLabels) {
      void refreshDevices(false);
    }
  }

  function handleSelectChange(nextId: string): void {
    micError = null;
    fallbackNotice = null;
    const matched = devices.find((d) => d.deviceId === nextId);
    prefsStore.setVoiceInputDevice(nextId, matched?.label ?? '');
    if (testing || startingTest) {
      void startMicTest();
    }
  }

  function handleToggleTest(): void {
    if (testing || startingTest) {
      stopMicTest();
    } else {
      void startMicTest();
    }
  }

  $effect(() => {
    unmounted = false;
    void refreshDevices(false);
    const unsub = subscribeAudioDeviceChange(() => {
      void refreshDevices(false);
    });
    return () => {
      unmounted = true;
      unsub();
      tester.stop(false);
    };
  });
</script>

<div class="bf-mic-sec" data-testid="settings-asr-mic-section">
  <div class="bf-mic-hdr">
    <span class="bf-st-lbl">{t('麦克风设备')}</span>
    <span class="bf-st-sub">{t('选择用于语音输入的本机麦克风，仅保存在当前设备')}</span>
  </div>

  <div class="bf-mic-row">
    <select
      class="bf-st-sel bf-mic-select"
      data-testid="settings-asr-mic-select"
      aria-label={t('选择语音输入麦克风')}
      value={selectedDeviceId}
      disabled={!supported}
      onchange={(ev) => handleSelectChange((ev.currentTarget as HTMLSelectElement).value)}
    >
      <option value="">{t('跟随系统默认')}</option>
      {#if showPreservedFallbackOption}
        <option value={selectedDeviceId}>
          {prefsStore.voiceInputDeviceLabel || selectedDeviceId}
        </option>
      {/if}
      {#each devices as dev (dev.deviceId)}
        <option value={dev.deviceId}>{dev.label}</option>
      {/each}
    </select>

    <button
      type="button"
      class="bf-st-sec bf-mic-btn"
      data-testid="settings-asr-mic-refresh"
      aria-label={t('刷新麦克风设备列表')}
      disabled={!supported || refreshing}
      onclick={() => void refreshDevices(true)}
    >
      <UiIcon name="refresh" size={13} />
      <span>{refreshing ? t('刷新中…') : t('刷新设备')}</span>
    </button>
  </div>

  <div class="bf-mic-test-row">
    <button
      type="button"
      class="bf-st-sec bf-mic-btn"
      class:is-active={testing}
      data-testid="settings-asr-mic-test-btn"
      aria-label={testing ? t('停止试音') : t('开始试音')}
      aria-pressed={testing}
      disabled={!supported}
      onclick={handleToggleTest}
    >
      <UiIcon name={testing ? 'stop' : 'mic'} size={13} />
      <span>{startingTest ? t('启动中…') : testing ? t('停止试音') : t('开始试音')}</span>
    </button>

    <div class="bf-mic-meter-wrap">
      <div
        class="bf-mic-meter"
        role="meter"
        aria-label={t('麦克风实时音量')}
        aria-valuemin={0}
        aria-valuemax={100}
        aria-valuenow={testLevel}
        data-testid="settings-asr-mic-meter"
      >
        {#each METER_THRESHOLDS as threshold, idx (idx)}
          <span
            class="bf-mic-bar"
            class:is-lit={testing && testLevel >= threshold}
            class:is-hot={threshold >= 78}
          ></span>
        {/each}
      </div>
      <span class="bf-mic-meter-txt" data-testid="settings-asr-mic-meter-status">
        {meterStatusText}
      </span>
    </div>
  </div>

  {#if !supported}
    <span class="bf-st-sub">{t('当前环境不支持枚举麦克风设备，将使用系统默认输入')}</span>
  {:else if devices.length > 0 && !hasLabels && !micError}
    <span class="bf-st-sub">{t('点击“刷新设备”授权后可显示具体麦克风名称')}</span>
  {/if}

  {#if fallbackNotice}
    <p class="bf-mic-notice" role="status" data-testid="settings-asr-mic-fallback">
      {fallbackNotice}
    </p>
  {/if}

  {#if micError}
    <p class="bf-st-err" role="alert" data-testid="settings-asr-mic-error">
      {micError}
    </p>
  {/if}
</div>

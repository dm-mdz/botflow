<script lang="ts">
  import './voice_asr_card.css';
  import { t } from '../../../lib/i18n/index.svelte';
  import { isControlOnlyHost } from '../../../app/host_platform_adapter';
  import type { VoiceDeviceItem } from '../../../bindings/actions/voice_rpc_actions';
  import { prefsStore } from '../../../bindings/prefs.svelte';
  import { voiceAsrConfigStore } from '../../../bindings/voice_asr_config.svelte';
  import { UiIcon } from '../../common';
  import {
    formatDeviceFallbackMessage,
    mapVoiceError,
    VoiceSessionController,
  } from '../../chat';

  const METER_THRESHOLDS = [6, 14, 22, 30, 38, 46, 54, 62, 70, 78, 86, 94] as const;

  let devices = $state<VoiceDeviceItem[]>([]);
  let refreshing = $state(false);
  let testing = $state(false);
  let startingTest = $state(false);
  let testLevel = $state(0);
  let micError = $state<string | null>(null);
  let fallbackNotice = $state<string | null>(null);

  let testerCtrl: VoiceSessionController | null = null;
  let unmounted = false;
  let refreshSeq = 0;

  const selectedDeviceName = $derived(
    voiceAsrConfigStore.preferredMic || prefsStore.voiceInputDeviceLabel || prefsStore.voiceInputDeviceId,
  );
  const showPreservedFallbackOption = $derived(
    selectedDeviceName !== '' && !devices.some((d) => d.name === selectedDeviceName),
  );
  const meterStatusText = $derived(
    testing
      ? testLevel >= 8
        ? t('已收到声音')
        : t('试音中 · 请说话测试收音')
      : t('点击试音检测麦克风'),
  );

  async function refreshDevices(clearErr: boolean): Promise<void> {
    if (isControlOnlyHost()) {
      devices = [];
      refreshing = false;
      if (clearErr) micError = null;
      return;
    }
    const seq = ++refreshSeq;
    refreshing = true;
    if (clearErr) micError = null;
    try {
      const res = await voiceAsrConfigStore.refreshDevices();
      if (unmounted || seq !== refreshSeq) return;
      devices = [...res.devices];
      const saved = voiceAsrConfigStore.preferredMic;
      if (saved && devices.length > 0 && !devices.some((d) => d.name === saved)) {
        fallbackNotice = formatDeviceFallbackMessage(saved);
      }
    } catch (err) {
      if (unmounted || seq !== refreshSeq) return;
      micError = mapVoiceError(err) || t('获取麦克风设备列表失败，请重试');
    } finally {
      if (!unmounted && seq === refreshSeq) refreshing = false;
    }
  }

  function stopMicTest(): void {
    const ctrl = testerCtrl;
    testerCtrl = null;
    if (ctrl) void ctrl.cancel();
    startingTest = false;
    testing = false;
    testLevel = 0;
  }

  async function startMicTest(overrideDeviceName?: string): Promise<void> {
    stopMicTest();
    micError = null;
    fallbackNotice = null;
    startingTest = true;
    testLevel = 0;
    const targetDevice = (overrideDeviceName !== undefined ? overrideDeviceName : selectedDeviceName).trim();
    const ctrl = new VoiceSessionController({
      onLevel: (lvl) => {
        if (!unmounted && testerCtrl === ctrl) testLevel = lvl;
      },
      onDeviceFallback: (msg) => {
        if (!unmounted && testerCtrl === ctrl) {
          prefsStore.resetVoiceInputDevice();
          fallbackNotice = msg;
        }
      },
      onAutoStop: () => {
        if (!unmounted && testerCtrl === ctrl) {
          testerCtrl = null;
          testing = false;
          startingTest = false;
          testLevel = 0;
        }
      },
      onError: (msg) => {
        if (!unmounted && testerCtrl === ctrl) {
          testerCtrl = null;
          testing = false;
          startingTest = false;
          testLevel = 0;
          micError = msg;
        }
      },
    });
    testerCtrl = ctrl;
    try {
      await ctrl.start({
        convId: 0,
        deviceName: targetDevice || undefined,
        cancelOnBackground: true,
      });
      if (unmounted || testerCtrl !== ctrl) {
        void ctrl.cancel();
        return;
      }
      startingTest = false;
      testing = true;
    } catch (err) {
      if (testerCtrl === ctrl) testerCtrl = null;
      startingTest = false;
      testing = false;
      testLevel = 0;
      if (!unmounted) micError = mapVoiceError(err);
    }
  }

  function handleSelectChange(nextName: string): void {
    micError = null;
    fallbackNotice = null;
    prefsStore.setVoiceInputDevice(nextName, nextName);
    void voiceAsrConfigStore.setPreferredMic(nextName).catch((err) => {
      if (!unmounted) micError = mapVoiceError(err);
    });
    if (testing || startingTest) void startMicTest(nextName);
  }

  function handleToggleTest(): void {
    if (testing || startingTest) stopMicTest();
    else void startMicTest();
  }

  $effect(() => {
    unmounted = false;
    if (!isControlOnlyHost()) void refreshDevices(false);
    return () => {
      unmounted = true;
      const ctrl = testerCtrl;
      testerCtrl = null;
      ctrl?.destroy();
    };
  });
</script>

<div class="bf-mic-sec" data-testid="settings-asr-mic-section">
  <div class="bf-mic-hdr">
    <span class="bf-st-lbl">{t('麦克风设备')}</span>
    <span class="bf-st-sub">{t('仅对当前设备生效')}</span>
  </div>

  <div class="bf-mic-row">
    <select
      class="bf-st-sel bf-mic-select"
      data-testid="settings-asr-mic-select"
      aria-label={t('选择语音输入麦克风')}
      value={selectedDeviceName}
      onchange={(ev) => handleSelectChange((ev.currentTarget as HTMLSelectElement).value)}
    >
      <option value="">{t('跟随系统默认')}</option>
      {#if showPreservedFallbackOption}
        <option value={selectedDeviceName}>{selectedDeviceName}</option>
      {/if}
      {#each devices as dev (dev.name)}
        <option value={dev.name}>
          {dev.is_default ? `${dev.name} (${t('默认')})` : dev.name}
        </option>
      {/each}
    </select>

    <button
      type="button"
      class="bf-st-sec bf-mic-btn"
      data-testid="settings-asr-mic-refresh"
      aria-label={t('刷新麦克风设备列表')}
      disabled={refreshing}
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

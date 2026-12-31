<script module lang="ts">
  export { MAX_INFLIGHT_SEGMENTS } from './voice_wave_meter';
</script>

<script lang="ts">
  import './composer_voice_btn.css';
  import { tick } from 'svelte';
  import { t } from '../../lib/i18n/index.svelte';
  import { voiceHotkeyBus } from '../../lib/voice_hotkey';
  import { draftsStore } from '../../bindings/drafts.svelte';
  import { prefsStore } from '../../bindings/prefs.svelte';
  import { routerStore } from '../../bindings/router.svelte';
  import { voiceAsrConfigStore } from '../../bindings/voice_asr_config.svelte';
  import { hasRawNativeAsrHost, HybridVoiceSessionController, prepareVoiceStartConfig } from '../../bindings/actions/voice_native_asr';
  import { UiIcon, attachPopoverDismiss } from '../common';
  import VoiceWaveBars from './VoiceWaveBars.svelte';
  import { mapVoiceError } from './voice_session_controller';
  import {
    createVoiceWaveMeter,
    IDLE_BARS,
    portalNodeToBody,
    positionAnchoredTip,
    type VoiceVisualPhase,
    type VoiceVisualState,
    type VoiceWaveBars5,
    type VoiceWaveMeterController,
  } from './voice_wave_meter';

  const SPEAKING_HIGH = 12;
  const SPEAKING_LOW = 8;
  const SPEAKING_DECAY_MS = 350;

  interface Props {
    convId?: number;
    disabled?: boolean;
    buttonTestId?: string;
    onInsertTranscript?: (text: string) => void;
    onInsertTranscriptForConv?: (targetConvId: number, text: string) => void;
    onError?: (msg: string | null) => void;
    onHint?: (msg: string | null) => void;
    onOpenVoiceSettings?: () => void;
    onBeforeStartRecording?: () => void;
    onVoiceStateChange?: (state: VoiceVisualState) => void;
    getCaretRange?: (targetConvId: number) => { start: number; end: number } | null;
    onNativeCaretChange?: (targetConvId: number, caretPos: number) => void;
  }

  let {
    convId = 0,
    disabled = false,
    buttonTestId = 'composer-voice-btn',
    onInsertTranscript,
    onInsertTranscriptForConv,
    onError,
    onHint,
    onOpenVoiceSettings,
    onBeforeStartRecording,
    onVoiceStateChange,
    getCaretRange,
    onNativeCaretChange,
  }: Props = $props();

  let recording = $state(false);
  let starting = $state(false);
  let loadingConfig = $state(false);
  let stopping = $state(false);
  let transcribing = $state(false);
  let speaking = $state(false);
  let commitSeq = $state(0);
  let bars = $state<VoiceWaveBars5>(IDLE_BARS);
  let showEnableTip = $state(false);
  let voiceBtnEl = $state<HTMLButtonElement | undefined>(undefined);
  let tipEl = $state<HTMLDivElement | undefined>(undefined);

  let controller: HybridVoiceSessionController | null = null;
  let meter: VoiceWaveMeterController | null = null;
  let activeConvId = 0;
  let voiceEpoch = 0;
  let unmounted = false;
  let pendingStop = false;
  let tipTimer: ReturnType<typeof setTimeout> | null = null;
  let speakingDecayTimer: ReturnType<typeof setTimeout> | null = null;
  let lastEmittedKey = '';

  const isTranscribing = $derived(!recording && transcribing);
  const visualPhase = $derived<VoiceVisualPhase>(
    isTranscribing ? 'transcribing' : recording ? (speaking ? 'speaking' : 'listening') : 'idle',
  );
  const buttonAriaLabel = $derived(
    starting ? t('正在启动语音输入') : recording ? t('停止语音输入') : isTranscribing ? t('正在转写…') : t('语音输入'),
  );

  $effect(() => {
    const inFlight = transcribing ? 1 : 0;
    const key = `${visualPhase}|${recording ? 1 : 0}|${inFlight}|${commitSeq}`;
    if (key === lastEmittedKey) return;
    lastEmittedKey = key;
    onVoiceStateChange?.({ phase: visualPhase, recording, inFlight, commitSeq });
  });

  function clearTipTimer(): void { if (!tipTimer) return; clearTimeout(tipTimer); tipTimer = null; }
  function clearSpeakingState(): void {
    if (speakingDecayTimer) { clearTimeout(speakingDecayTimer); speakingDecayTimer = null; }
    speaking = false;
  }
  function resetUiState(): void { recording = false; transcribing = false; clearSpeakingState(); meter?.setActive(false); }

  function handleAudioLevel(lvl: number): void {
    meter?.pushLevel(lvl);
    if (lvl >= SPEAKING_HIGH) {
      if (speakingDecayTimer) {
        clearTimeout(speakingDecayTimer);
        speakingDecayTimer = null;
      }
      speaking = true;
    } else if (lvl < SPEAKING_LOW && speaking && !speakingDecayTimer) {
      speakingDecayTimer = setTimeout(() => {
        speakingDecayTimer = null;
        speaking = false;
      }, SPEAKING_DECAY_MS);
    }
  }

  function handleSpeechActive(active: boolean): void {
    if (!active) return;
    if (speakingDecayTimer) {
      clearTimeout(speakingDecayTimer);
      speakingDecayTimer = null;
    }
    speaking = true;
  }

  function deliverTranscript(targetConvId: number, text: string): void {
    const clean = text.trim();
    if (!clean) return;
    if (onInsertTranscriptForConv) onInsertTranscriptForConv(targetConvId, clean);
    else onInsertTranscript?.(clean);
    if (targetConvId === convId) commitSeq += 1;
  }

  function showVoiceEnableTip(): void {
    showEnableTip = true;
    tipTimer = setTimeout(() => {
      showEnableTip = false;
      tipTimer = null;
    }, 12_000);
  }

  async function startRecording(): Promise<void> {
    if (starting || recording) return;
    if (onBeforeStartRecording) {
      onBeforeStartRecording();
    } else if (typeof document !== 'undefined') {
      const ae = document.activeElement;
      if (ae instanceof HTMLElement && (ae.tagName === 'TEXTAREA' || ae.tagName === 'INPUT' || ae.isContentEditable)) {
        ae.blur();
      }
    }
    const myEpoch = ++voiceEpoch;
    const hasNativeHost = hasRawNativeAsrHost();
    const needsConfigFetch = hasNativeHost || !(voiceAsrConfigStore.loaded && voiceAsrConfigStore.enabled);
    starting = true;
    loadingConfig = needsConfigFetch;
    pendingStop = false;
    onError?.(null);
    onHint?.(null);
    showEnableTip = false;
    clearTipTimer();
    let created: HybridVoiceSessionController | null = null;
    try {
      const pre = needsConfigFetch
        ? await prepareVoiceStartConfig(true)
        : { ready: true, nativeSupported: false, cfg: voiceAsrConfigStore.snapshot() };
      if (myEpoch === voiceEpoch) loadingConfig = false;
      if (unmounted || myEpoch !== voiceEpoch) return;
      if (pre.error) { onError?.(pre.error); return; }
      if (!pre.ready) {
        showVoiceEnableTip();
        return;
      }
      activeConvId = convId;
      created = new HybridVoiceSessionController({
        onLevel: handleAudioLevel,
        onSpeechActive: handleSpeechActive,
        onDeliver: deliverTranscript,
        getDraftText: convId > 0 ? (cid) => draftsStore.get(cid).text : undefined,
        setDraftText: convId > 0 ? (cid, txt) => draftsStore.setText(cid, txt) : undefined,
        getCaretRange,
        onNativeCaretChange,
        onNativeCommit: (cid) => { if (cid === convId) commitSeq += 1; },
        onTranscribingChange: (busy) => {
          if (unmounted || myEpoch !== voiceEpoch) return;
          transcribing = busy;
          if (busy) { recording = false; clearSpeakingState(); meter?.setActive(false); }
        },
        onDeviceFallback: (msg) => {
          if (unmounted || myEpoch !== voiceEpoch) return;
          prefsStore.resetVoiceInputDevice();
          onHint?.(msg);
        },
        onHint: (msg) => { if (!unmounted && myEpoch === voiceEpoch) onHint?.(msg); },
        onAutoStop: () => {
          if (unmounted || myEpoch !== voiceEpoch) return;
          recording = false; clearSpeakingState(); meter?.setActive(false);
        },
        onError: (msg) => {
          if (unmounted || myEpoch !== voiceEpoch) return;
          resetUiState();
          if (controller === created) controller = null;
          onError?.(msg);
        },
        onSessionEnd: () => {
          if (unmounted || myEpoch !== voiceEpoch) return;
          resetUiState();
          if (controller === created) controller = null;
        },
      });
      controller = created;
      const deviceName = pre.cfg.preferredMic || prefsStore.voiceInputDeviceLabel || prefsStore.voiceInputDeviceId || undefined;
      await created.start({ convId, deviceName, language: pre.cfg.language, formatBullets: pre.cfg.formatBullets });
      if (unmounted || myEpoch !== voiceEpoch || controller !== created || pendingStop) {
        pendingStop = false;
        if (controller === created) controller = null;
        await created.cancel();
        return;
      }
      recording = true;
      meter?.setActive(true);
    } catch (err) {
      if (controller === created) controller = null;
      if (created) await created.cancel().catch(() => undefined);
      if (myEpoch === voiceEpoch) {
        resetUiState();
        const msg = mapVoiceError(err);
        if (voiceAsrConfigStore.loaded && !voiceAsrConfigStore.enabled && !/permission|权限|denied/i.test(msg)) {
          showVoiceEnableTip();
        } else {
          onError?.(msg);
        }
      }
    } finally {
      if (myEpoch === voiceEpoch) { starting = false; loadingConfig = false; }
    }
  }

  export async function stopRecording(opts?: { discardPending?: boolean }): Promise<void> {
    const discardPending = opts?.discardPending === true;
    if (!recording && !starting && !controller && !(discardPending && transcribing)) return;
    if (discardPending) {
      voiceEpoch += 1;
      transcribing = false;
      starting = false;
    }
    recording = false;
    clearSpeakingState();
    meter?.setActive(false);
    const ctrl = controller;
    if (discardPending) {
      controller = null;
      if (ctrl) void ctrl.cancel();
      return;
    }
    if (ctrl) {
      stopping = true;
      try {
        await ctrl.stop();
      } finally {
        stopping = false;
        if (controller === ctrl && !ctrl.isRecording && !ctrl.isTranscribing) controller = null;
      }
    }
  }

  async function toggleRecording(): Promise<void> {
    if (disabled || stopping || loadingConfig) return;
    if (starting) {
      pendingStop = true;
      await stopRecording({ discardPending: true });
      return;
    }
    if (recording) await stopRecording();
    else await startRecording();
  }

  function handleOpenSettings(): void {
    showEnableTip = false;
    clearTipTimer();
    if (onOpenVoiceSettings) onOpenVoiceSettings();
    else routerStore.openSettings('prefs', 'voice-asr');
  }

  $effect(() => {
    if (recording && convId !== activeConvId) void stopRecording();
  });

  $effect(() => {
    if (!showEnableTip) return;
    let alive = true;
    void tick().then(() => {
      if (alive) positionAnchoredTip(voiceBtnEl, tipEl);
    });
    const onRepos = (): void => positionAnchoredTip(voiceBtnEl, tipEl);
    if (typeof window !== 'undefined') {
      window.addEventListener('resize', onRepos);
      window.addEventListener('scroll', onRepos, true);
    }
    const detachDismiss = attachPopoverDismiss({
      id: 'composer-voice-enable-tip',
      getInsideElements: () => [voiceBtnEl, tipEl],
      onClose: () => {
        showEnableTip = false;
        clearTipTimer();
      },
    });
    return () => {
      alive = false;
      detachDismiss();
      if (typeof window !== 'undefined') {
        window.removeEventListener('resize', onRepos);
        window.removeEventListener('scroll', onRepos, true);
      }
    };
  });

  $effect(() => {
    unmounted = false;
    meter = createVoiceWaveMeter({
      onBars: (next) => {
        bars = next;
      },
    });
    const unregHotkey = voiceHotkeyBus.registerTarget({
      isRecording: () => recording,
      isStarting: () => starting,
      getConvId: () => convId,
      toggleFromHotkey: () => {
        void toggleRecording();
      },
      cancelFromHotkey: () => {
        void stopRecording({ discardPending: true });
      },
    });
    return () => {
      unmounted = true;
      unregHotkey();
      clearTipTimer();
      clearSpeakingState();
      meter?.destroy();
      meter = null;
      const ctrl = controller;
      controller = null;
      ctrl?.destroy();
    };
  });
</script>

<div class="bf-voice-wrap">
  {#if showEnableTip}
    <div bind:this={tipEl} use:portalNodeToBody class="bf-voice-tip" role="status" data-testid="composer-voice-enable-tip">
      <span class="bf-voice-tip-txt">{t('请先在设置 → 通用中开启语音输入')}</span>
      <button type="button" class="bf-voice-tip-btn" data-testid="composer-voice-open-settings" onclick={handleOpenSettings}>
        {t('去设置-通用开启')}
      </button>
    </div>
  {/if}
  <button
    bind:this={voiceBtnEl}
    type="button"
    class="bf-voice-btn"
    class:is-starting={starting}
    class:is-recording={recording}
    class:is-active-level={recording && speaking}
    class:is-transcribing={isTranscribing}
    aria-label={buttonAriaLabel}
    aria-pressed={recording}
    aria-busy={starting || isTranscribing}
    data-testid={buttonTestId}
    disabled={disabled || loadingConfig}
    onclick={() => void toggleRecording()}
  >
    {#if recording}
      <VoiceWaveBars mode="wave" {bars} />
    {:else if isTranscribing}
      <VoiceWaveBars mode="ring" />
    {:else}
      <span class="bf-voice-mic-icon" aria-hidden="true"><UiIcon name="mic" size={15} /></span>
    {/if}
  </button>
</div>

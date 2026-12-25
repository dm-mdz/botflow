<script module lang="ts">
  export { MAX_INFLIGHT_SEGMENTS } from './voice-wave-meter';
</script>

<script lang="ts">
  import './composer-voice-btn.css';
  import { tick } from 'svelte';
  import { t } from '../../lib/i18n/index.svelte';
  import {
    mapVoiceRecorderError,
    transcribeVoiceSegment,
    VoiceRecorderController,
    type VoiceSegmentPayload,
  } from '../../lib/voice-recorder';
  import { voiceHotkeyBus } from '../../lib/voice-hotkey';
  import { clusterStore, formatDeviceLabel } from '../../stores/cluster.svelte';
  import { prefsStore } from '../../stores/prefs.svelte';
  import { routerStore } from '../../stores/router.svelte';
  import { voiceAsrConfigStore } from '../../stores/voice_asr_config.svelte';
  import UiIcon from '../common/UiIcon.svelte';
  import { attachPopoverDismiss } from '../common/popover-dismiss';
  import VoiceWaveBars from './VoiceWaveBars.svelte';
  import {
    createVoiceWaveMeter,
    IDLE_BARS,
    MAX_INFLIGHT_SEGMENTS,
    portalNodeToBody,
    positionAnchoredTip,
    type VoiceVisualPhase,
    type VoiceVisualState,
    type VoiceWaveBars5,
    type VoiceWaveMeterController,
  } from './voice-wave-meter';

  const SPEAKING_HIGH = 12;
  const SPEAKING_LOW = 8;
  const SPEAKING_DECAY_MS = 350;

  interface Props {
    convId?: number;
    disabled?: boolean;
    onInsertTranscript?: (text: string) => void;
    onInsertTranscriptForConv?: (targetConvId: number, text: string) => void;
    onError?: (msg: string | null) => void;
    onHint?: (msg: string | null) => void;
    onOpenVoiceSettings?: () => void;
    onBeforeStartRecording?: () => void;
    onVoiceStateChange?: (state: VoiceVisualState) => void;
  }

  interface ActiveVoiceSession {
    sessionId: number;
    epoch: number;
    discarded: boolean;
    targetConvId: number;
    language: string;
    formatBullets: boolean;
    nextCommitSeq: number;
    committedSeqs: Set<number>;
    bufferedResults: Map<number, string>;
    inFlight: number;
  }

  let {
    convId = 0, disabled = false, onInsertTranscript, onInsertTranscriptForConv,
    onError, onHint, onOpenVoiceSettings, onBeforeStartRecording, onVoiceStateChange,
  }: Props = $props();

  let recording = $state(false);
  let starting = $state(false);
  let stopping = $state(false);
  let pendingStop = false;
  let transcribingCount = $state(0);
  let speaking = $state(false);
  let commitSeq = $state(0);
  let bars = $state<VoiceWaveBars5>(IDLE_BARS);
  let showEnableTip = $state(false);
  let voiceBtnEl = $state<HTMLButtonElement | undefined>(undefined);
  let tipEl = $state<HTMLDivElement | undefined>(undefined);

  let recorder: VoiceRecorderController | null = null;
  let activeSession: ActiveVoiceSession | null = null;
  let meter: VoiceWaveMeterController | null = null;
  let voiceEpoch = 0;
  let unmounted = false;
  let tipTimer: ReturnType<typeof setTimeout> | null = null;
  let speakingDecayTimer: ReturnType<typeof setTimeout> | null = null;
  let lastEmittedKey = '';

  const isTranscribing = $derived(!recording && transcribingCount > 0);
  const visualPhase = $derived<VoiceVisualPhase>(
    isTranscribing ? 'transcribing' : recording ? (speaking ? 'speaking' : 'listening') : 'idle',
  );
  const buttonAriaLabel = $derived(
    starting ? t('正在启动语音输入') : recording ? t('停止语音输入') : isTranscribing ? t('正在转写…') : t('语音输入'),
  );

  $effect(() => {
    const key = `${visualPhase}|${recording ? 1 : 0}|${transcribingCount > 0 ? 1 : 0}|${commitSeq}`;
    if (key === lastEmittedKey) return;
    lastEmittedKey = key;
    onVoiceStateChange?.({ phase: visualPhase, recording, inFlight: transcribingCount, commitSeq });
  });

  function clearTipTimer(): void {
    if (tipTimer) { clearTimeout(tipTimer); tipTimer = null; }
  }

  function clearSpeakingState(): void {
    if (speakingDecayTimer) { clearTimeout(speakingDecayTimer); speakingDecayTimer = null; }
    speaking = false;
  }

  function handleAudioLevel(lvl: number): void {
    meter?.pushLevel(lvl);
    if (lvl >= SPEAKING_HIGH) {
      if (speakingDecayTimer) { clearTimeout(speakingDecayTimer); speakingDecayTimer = null; }
      speaking = true;
    } else if (lvl < SPEAKING_LOW && speaking && !speakingDecayTimer) {
      speakingDecayTimer = setTimeout(() => { speakingDecayTimer = null; speaking = false; }, SPEAKING_DECAY_MS);
    }
  }

  function deliverTranscript(targetConvId: number, text: string): void {
    const clean = text.trim();
    if (!clean) return;
    if (onInsertTranscriptForConv) onInsertTranscriptForConv(targetConvId, clean);
    else onInsertTranscript?.(clean);
    if (targetConvId === convId) commitSeq += 1;
  }

  function flushOrderedResults(session: ActiveVoiceSession): void {
    while (session.bufferedResults.has(session.nextCommitSeq)) {
      const seq = session.nextCommitSeq;
      const text = session.bufferedResults.get(seq) ?? '';
      session.bufferedResults.delete(seq);
      session.nextCommitSeq += 1;
      if (session.committedSeqs.has(seq)) continue;
      session.committedSeqs.add(seq);
      if (text) deliverTranscript(session.targetConvId, text);
    }
  }

  function resolveProxyHostName(deviceId?: string): string {
    const id = (deviceId ?? '').trim();
    if (!id) return '';
    const cand = voiceAsrConfigStore.proxyCandidates.find((c) => c.device_id === id);
    if (cand?.name) return cand.name;
    const node = clusterStore.nodes.find((n) => n.deviceId === id);
    return node ? formatDeviceLabel(node.deviceId, node) : id;
  }

  async function transcribeWithRetryOnce(
    seg: VoiceSegmentPayload,
    session: ActiveVoiceSession,
  ): Promise<{
    ok: boolean;
    text: string;
    error?: string;
    executedOnDeviceId?: string;
    failoverUsed?: boolean;
    failoverFromDeviceId?: string;
  }> {
    let lastErr = '';
    const proxyDeviceId = voiceAsrConfigStore.proxyDeviceId || undefined;
    for (let attempt = 0; attempt < 2; attempt += 1) {
      if (unmounted || session.discarded || session.epoch !== voiceEpoch) {
        return { ok: false, text: '' };
      }
      try {
        const res = await transcribeVoiceSegment({
          audioB64: seg.audioB64,
          language: session.language,
          formatBullets: session.formatBullets,
          ...(proxyDeviceId ? { proxyDeviceId } : {}),
        });
        if (res.ok) {
          return {
            ok: true,
            text: res.text.trim(),
            executedOnDeviceId: res.executedOnDeviceId,
            failoverUsed: res.failoverUsed,
            failoverFromDeviceId: res.failoverFromDeviceId,
          };
        }
        lastErr = res.error ?? '';
      } catch (err) {
        lastErr = err instanceof Error ? err.message : '';
      }
    }
    return { ok: false, text: '', error: lastErr };
  }

  function dispatchSegment(seg: VoiceSegmentPayload, session: ActiveVoiceSession): void {
    if (unmounted || session.discarded || session.epoch !== voiceEpoch || seg.recordSessionId !== session.sessionId) return;
    if (session.committedSeqs.has(seg.segSeq) || session.bufferedResults.has(seg.segSeq)) return;
    session.inFlight += 1;
    transcribingCount += 1;
    if (recorder && recorder.sessionId === session.sessionId) {
      recorder.setBackpressure(session.inFlight >= MAX_INFLIGHT_SEGMENTS);
    }
    void transcribeWithRetryOnce(seg, session)
      .then((res) => {
        if (unmounted || session.discarded || session.epoch !== voiceEpoch) return;
        if (!res.ok) {
          const clean = (res.error ?? '').trim();
          onError?.(clean ? t('语音转写失败：{reason}', { reason: clean }) : t('语音转写失败，请检查设置-通用中的语音服务'));
          session.bufferedResults.set(seg.segSeq, '');
        } else {
          if (res.failoverUsed) {
            const newHost = resolveProxyHostName(res.executedOnDeviceId) || t('其他在线电脑');
            const oldHost = resolveProxyHostName(res.failoverFromDeviceId);
            onHint?.(
              oldHost
                ? t('{oldHost} 不可达，语音识别已自动切换至 {newHost}', { oldHost, newHost })
                : t('语音代理已切换至 {host}', { host: newHost }),
            );
          }
          session.bufferedResults.set(seg.segSeq, res.text);
        }
        flushOrderedResults(session);
      })
      .finally(() => {
        session.inFlight = Math.max(0, session.inFlight - 1);
        if (!session.discarded) {
          transcribingCount = Math.max(0, transcribingCount - 1);
        }
        if (recorder && recorder.sessionId === session.sessionId) {
          recorder.setBackpressure(session.inFlight >= MAX_INFLIGHT_SEGMENTS);
        }
      });
  }

  async function startRecording(): Promise<void> {
    if (starting || recording) return;
    onBeforeStartRecording?.();
    const myEpoch = ++voiceEpoch;
    starting = true; pendingStop = false; onError?.(null); showEnableTip = false; clearTipTimer();
    let createdRecorder: VoiceRecorderController | null = null;
    try {
      const cfg = voiceAsrConfigStore.loaded && voiceAsrConfigStore.enabled
        ? voiceAsrConfigStore.snapshot()
        : await voiceAsrConfigStore.preheat(true);
      if (unmounted || myEpoch !== voiceEpoch) return;
      if (!cfg.loaded && cfg.lastError) { onError?.(cfg.lastError || t('无法读取语音输入配置，请检查本机内核连接')); return; }
      if (!cfg.enabled) {
        showEnableTip = true;
        tipTimer = setTimeout(() => { showEnableTip = false; tipTimer = null; }, 12_000);
        return;
      }
      const session: ActiveVoiceSession = {
        sessionId: 0, epoch: myEpoch, discarded: false, targetConvId: convId, language: cfg.language, formatBullets: cfg.formatBullets,
        nextCommitSeq: 1, committedSeqs: new Set<number>(), bufferedResults: new Map<number, string>(), inFlight: 0,
      };
      createdRecorder = new VoiceRecorderController({
        onLevel: handleAudioLevel,
        onSegment: (seg) => {
          if (session.sessionId === 0 && createdRecorder && createdRecorder.sessionId > 0) {
            session.sessionId = createdRecorder.sessionId;
          }
          dispatchSegment(seg, session);
        },
        onAutoStop: () => {
          if (unmounted || session.discarded || session.epoch !== voiceEpoch) return;
          recording = false; clearSpeakingState(); meter?.setActive(false);
          if (recorder === createdRecorder) recorder = null;
        },
        onDeviceFallback: (msg) => {
          if (unmounted || session.discarded || session.epoch !== voiceEpoch) return;
          prefsStore.resetVoiceInputDevice();
          onHint?.(msg);
        },
        onError: (msg) => {
          if (unmounted || session.discarded || session.epoch !== voiceEpoch) return;
          recording = false; clearSpeakingState(); meter?.setActive(false);
          if (recorder === createdRecorder) recorder = null;
          onError?.(msg);
        },
      });
      recorder = createdRecorder;
      await createdRecorder.start({
        deviceId: prefsStore.voiceInputDeviceId,
        deviceLabel: prefsStore.voiceInputDeviceLabel,
      });
      if (unmounted || myEpoch !== voiceEpoch || recorder !== createdRecorder || pendingStop) {
        pendingStop = false;
        if (recorder === createdRecorder) recorder = null;
        await createdRecorder.stop();
        return;
      }
      session.sessionId = createdRecorder.sessionId;
      activeSession = session;
      recording = true;
      meter?.setActive(true);
    } catch (err) {
      if (recorder === createdRecorder) recorder = null;
      if (createdRecorder) await createdRecorder.stop().catch(() => undefined);
      if (myEpoch === voiceEpoch) {
        recording = false; clearSpeakingState(); meter?.setActive(false);
        onError?.(mapVoiceRecorderError(err));
      }
    } finally {
      if (myEpoch === voiceEpoch) starting = false;
    }
  }

  export async function stopRecording(opts?: { discardPending?: boolean }): Promise<void> {
    const discardPending = opts?.discardPending === true;
    if (!recording && !starting && !recorder && !(discardPending && (transcribingCount > 0 || activeSession))) {
      return;
    }
    if (discardPending) {
      voiceEpoch += 1;
      if (activeSession) {
        activeSession.discarded = true;
        activeSession.bufferedResults.clear();
        activeSession = null;
      }
      transcribingCount = 0;
      starting = false;
    }
    recording = false; clearSpeakingState(); meter?.setActive(false);
    const ctrl = recorder; recorder = null;
    if (ctrl) {
      stopping = true;
      try {
        await ctrl.stop();
      } finally {
        stopping = false;
      }
    }
  }

  async function toggleRecording(fromHotkey = false): Promise<void> {
    if (disabled || stopping) return;
    if (starting) {
      if (fromHotkey) pendingStop = true;
      return;
    }
    if (recording) await stopRecording();
    else await startRecording();
  }

  function handleOpenSettings(): void {
    showEnableTip = false; clearTipTimer();
    if (onOpenVoiceSettings) onOpenVoiceSettings();
    else routerStore.openSettings('prefs', 'voice-asr');
  }

  $effect(() => {
    const curConvId = convId;
    if (recording && activeSession && curConvId !== activeSession.targetConvId) void stopRecording();
  });

  $effect(() => {
    if (!showEnableTip) return;
    let alive = true;
    void tick().then(() => { if (alive) positionAnchoredTip(voiceBtnEl, tipEl); });
    const onRepos = (): void => positionAnchoredTip(voiceBtnEl, tipEl);
    if (typeof window !== 'undefined') { window.addEventListener('resize', onRepos); window.addEventListener('scroll', onRepos, true); }
    const detachDismiss = attachPopoverDismiss({
      id: 'composer-voice-enable-tip', getInsideElements: () => [voiceBtnEl, tipEl],
      onClose: () => { showEnableTip = false; clearTipTimer(); },
    });
    return () => {
      alive = false; detachDismiss();
      if (typeof window !== 'undefined') { window.removeEventListener('resize', onRepos); window.removeEventListener('scroll', onRepos, true); }
    };
  });

  $effect(() => {
    unmounted = false;
    meter = createVoiceWaveMeter({ onBars: (next) => { bars = next; } });
    const unregHotkey = voiceHotkeyBus.registerTarget({
      isRecording: () => recording,
      isStarting: () => starting,
      getConvId: () => convId,
      toggleFromHotkey: () => { void toggleRecording(true); },
      cancelFromHotkey: () => { void stopRecording({ discardPending: true }); },
    });
    return () => {
      unmounted = true;
      unregHotkey();
      clearTipTimer(); clearSpeakingState(); meter?.destroy(); meter = null;
      const ctrl = recorder; recorder = null;
      if (ctrl) void ctrl.stop();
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
    data-testid="composer-voice-btn"
    disabled={disabled || starting}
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

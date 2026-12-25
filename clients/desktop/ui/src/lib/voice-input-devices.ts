import { t } from './i18n/index.svelte';
import { calcYiweiAudioLevelFromRms } from './voice-vad-segmenter';

export interface VoiceAudioInputDevice {
  deviceId: string;
  label: string;
  groupId: string;
}

export interface EnumerateAudioInputResult {
  devices: VoiceAudioInputDevice[];
  hasLabels: boolean;
  supported: boolean;
}

export interface OpenMicStreamResult {
  stream: MediaStream;
  usedFallback: boolean;
  fallbackReason?: 'unavailable' | 'overconstrained';
  actualDeviceId: string;
}

export interface VoiceMicTesterCallbacks {
  onLevel: (level: number) => void;
  onFallback?: (reason: 'unavailable' | 'overconstrained', message: string) => void;
  onDeviceEnded?: () => void;
  onError?: (message: string) => void;
}

export const BASE_AUDIO_CONSTRAINTS: MediaTrackConstraints = {
  channelCount: 1,
  sampleRate: 16_000,
  echoCancellation: false,
  noiseSuppression: false,
  autoGainControl: false,
};

const SYNTHETIC_DEFAULT_IDS = new Set(['', 'default', 'communications']);
const MIC_TEST_LEVEL_TICK_MS = 50;

export function normalizeAudioDeviceId(deviceId?: string | null): string {
  if (typeof deviceId !== 'string') return '';
  const trimmed = deviceId.trim();
  return SYNTHETIC_DEFAULT_IDS.has(trimmed) ? '' : trimmed;
}

export function computeRmsLevel(samples: Float32Array): { rms: number; level: number } {
  if (samples.length === 0) return { rms: 0, level: 0 };
  let sumSq = 0;
  for (let i = 0; i < samples.length; i += 1) {
    const v = samples[i]!;
    sumSq += v * v;
  }
  const rms = Math.sqrt(sumSq / samples.length);
  const level = calcYiweiAudioLevelFromRms(rms);
  return { rms, level };
}

/**
 * Convert native mic bridge `rmsLevel` (already Yiwei-curved `0..1` from `TabletMicBridge`, or `0..100`)
 * linearly into `0..100` (preventing double-curve saturation). Only `fallbackRms` applies Yiwei curve.
 */
export function normalizeNativeMicLevel(rmsLevel: number | undefined, fallbackRms = 0): number {
  if (typeof rmsLevel === 'number' && Number.isFinite(rmsLevel) && rmsLevel >= 0) {
    const scaled = rmsLevel <= 1 ? rmsLevel * 100 : rmsLevel;
    return Math.max(0, Math.min(100, Math.round(scaled)));
  }
  return calcYiweiAudioLevelFromRms(Math.max(0, fallbackRms));
}

function getErrNameAndMsg(err: unknown): { name: string; msg: string } {
  const errObj =
    typeof err === 'object' && err !== null ? (err as { name?: unknown; message?: unknown }) : null;
  const name =
    err instanceof Error ? err.name : typeof errObj?.name === 'string' ? errObj.name : '';
  const msg =
    err instanceof Error
      ? err.message
      : typeof errObj?.message === 'string'
        ? errObj.message
        : typeof err === 'string'
          ? err
          : '';
  return { name, msg };
}

export function isPermissionDeniedError(err: unknown): boolean {
  const { name, msg } = getErrNameAndMsg(err);
  return (
    name === 'NotAllowedError' ||
    name === 'PermissionDeniedError' ||
    name === 'SecurityError' ||
    /denied|permission|not allowed/i.test(msg)
  );
}

export function isOverconstrainedError(err: unknown): boolean {
  const { name } = getErrNameAndMsg(err);
  return name === 'OverconstrainedError' || name === 'ConstraintNotSatisfiedError';
}

export function isDeviceUnavailableError(err: unknown): boolean {
  const { name, msg } = getErrNameAndMsg(err);
  return (
    name === 'NotFoundError' ||
    name === 'DevicesNotFoundError' ||
    name === 'NotReadableError' ||
    name === 'AbortError' ||
    /not found|no device|requested device|could not start audio source/i.test(msg)
  );
}

export function mapVoiceRecorderError(err: unknown): string {
  const { name, msg } = getErrNameAndMsg(err);
  if (isPermissionDeniedError(err)) {
    return t('未授予麦克风权限，请在系统隐私设置中允许访问麦克风');
  }
  if (isOverconstrainedError(err)) {
    return t('当前麦克风不支持请求的音频采集参数，请更换默认输入设备后重试');
  }
  if (
    name === 'NotFoundError' ||
    name === 'DevicesNotFoundError' ||
    /not found|no device|requested device/i.test(msg)
  ) {
    return t('未检测到可用的麦克风设备');
  }
  if (
    name === 'NotReadableError' ||
    name === 'AbortError' ||
    /could not start audio source/i.test(msg)
  ) {
    return t('麦克风正被其他应用占用，无法启动录音');
  }
  return msg.trim() || t('无法启动麦克风录音');
}

export function formatDeviceFallbackMessage(deviceLabel?: string): string {
  const clean = typeof deviceLabel === 'string' ? deviceLabel.trim() : '';
  if (clean) {
    return t('所选麦克风“{name}”当前不可用，已自动回退到系统默认设备', { name: clean });
  }
  return t('所选麦克风当前不可用，已自动回退到系统默认设备');
}

export function stopStreamTracks(stream: MediaStream | null | undefined): void {
  if (!stream || typeof stream.getTracks !== 'function') return;
  for (const track of stream.getTracks()) {
    try {
      track.stop();
    } catch {
      // Ignore already stopped track
    }
  }
}

function extractActualDeviceId(stream: MediaStream): string {
  const track =
    (typeof stream.getAudioTracks === 'function' ? stream.getAudioTracks()[0] : undefined) ??
    (typeof stream.getTracks === 'function' ? stream.getTracks()[0] : undefined);
  if (!track || typeof track.getSettings !== 'function') return '';
  try {
    const id = track.getSettings().deviceId;
    return typeof id === 'string' ? id : '';
  } catch {
    return '';
  }
}

export async function enumerateAudioInputDevices(): Promise<EnumerateAudioInputResult> {
  if (
    typeof navigator === 'undefined' ||
    !navigator.mediaDevices ||
    typeof navigator.mediaDevices.enumerateDevices !== 'function'
  ) {
    return { devices: [], hasLabels: false, supported: false };
  }
  const rawList = await navigator.mediaDevices.enumerateDevices();
  const seen = new Set<string>();
  const devices: VoiceAudioInputDevice[] = [];
  let hasLabels = false;
  for (const item of rawList) {
    if (!item || item.kind !== 'audioinput') continue;
    const id = typeof item.deviceId === 'string' ? item.deviceId.trim() : '';
    if (SYNTHETIC_DEFAULT_IDS.has(id) || seen.has(id)) continue;
    seen.add(id);
    const rawLabel = typeof item.label === 'string' ? item.label.trim() : '';
    if (rawLabel) hasLabels = true;
    devices.push({
      deviceId: id,
      label: rawLabel || t('麦克风 {index}', { index: devices.length + 1 }),
      groupId: typeof item.groupId === 'string' ? item.groupId : '',
    });
  }
  return { devices, hasLabels, supported: true };
}

export async function probeMicPermissionAndEnumerate(): Promise<EnumerateAudioInputResult> {
  const initial = await enumerateAudioInputDevices();
  if (!initial.supported) return initial;
  if (initial.devices.length > 0 && initial.hasLabels) return initial;
  if (typeof navigator !== 'undefined' && navigator.mediaDevices?.getUserMedia) {
    let stream: MediaStream | null = null;
    try {
      stream = await navigator.mediaDevices.getUserMedia({ audio: true });
    } catch (err) {
      throw new Error(mapVoiceRecorderError(err));
    } finally {
      stopStreamTracks(stream);
    }
    return enumerateAudioInputDevices();
  }
  return initial;
}

async function openDefaultMicStream(): Promise<MediaStream> {
  try {
    return await navigator.mediaDevices.getUserMedia({ audio: { ...BASE_AUDIO_CONSTRAINTS } });
  } catch (err) {
    if (!isOverconstrainedError(err)) throw err;
    try {
      return await navigator.mediaDevices.getUserMedia({
        audio: { echoCancellation: false, noiseSuppression: false, autoGainControl: false },
      });
    } catch (err2) {
      if (!isOverconstrainedError(err2)) throw err2;
      return navigator.mediaDevices.getUserMedia({ audio: true });
    }
  }
}

export async function openMicStreamWithFallback(opts?: {
  deviceId?: string;
}): Promise<OpenMicStreamResult> {
  if (typeof navigator === 'undefined' || !navigator.mediaDevices?.getUserMedia) {
    throw new Error(t('当前环境不支持麦克风录音'));
  }
  const targetId = normalizeAudioDeviceId(opts?.deviceId);
  if (!targetId) {
    const stream = await openDefaultMicStream();
    return { stream, usedFallback: false, actualDeviceId: extractActualDeviceId(stream) };
  }

  let fallbackReason: 'unavailable' | 'overconstrained' = 'unavailable';
  try {
    const stream = await navigator.mediaDevices.getUserMedia({
      audio: { ...BASE_AUDIO_CONSTRAINTS, deviceId: { exact: targetId } },
    });
    return {
      stream,
      usedFallback: false,
      actualDeviceId: extractActualDeviceId(stream) || targetId,
    };
  } catch (firstErr) {
    if (isPermissionDeniedError(firstErr)) throw firstErr;
    if (isOverconstrainedError(firstErr)) {
      fallbackReason = 'overconstrained';
      try {
        const stream = await navigator.mediaDevices.getUserMedia({
          audio: { deviceId: { exact: targetId } },
        });
        return {
          stream,
          usedFallback: false,
          actualDeviceId: extractActualDeviceId(stream) || targetId,
        };
      } catch (secondErr) {
        if (isPermissionDeniedError(secondErr)) throw secondErr;
        if (isDeviceUnavailableError(secondErr)) fallbackReason = 'unavailable';
      }
    } else if (!isDeviceUnavailableError(firstErr)) {
      throw firstErr;
    }
  }

  const fallbackStream = await openDefaultMicStream();
  return {
    stream: fallbackStream,
    usedFallback: true,
    fallbackReason,
    actualDeviceId: extractActualDeviceId(fallbackStream),
  };
}

export function subscribeAudioDeviceChange(cb: () => void): () => void {
  if (
    typeof navigator === 'undefined' ||
    !navigator.mediaDevices ||
    typeof navigator.mediaDevices.addEventListener !== 'function'
  ) {
    return () => {};
  }
  const handler = (): void => cb();
  navigator.mediaDevices.addEventListener('devicechange', handler);
  return () => {
    navigator.mediaDevices?.removeEventListener?.('devicechange', handler);
  };
}

function resolveAudioContextCtor(): typeof AudioContext | undefined {
  if (typeof window === 'undefined') return undefined;
  return (
    window.AudioContext ??
    (window as unknown as { webkitAudioContext?: typeof AudioContext }).webkitAudioContext
  );
}

export function hasVoiceAudioContext(): boolean {
  return typeof resolveAudioContextCtor() === 'function';
}

export function createVoiceAudioContext(targetSampleRate = 16_000): AudioContext | null {
  const AudioCtxCtor = resolveAudioContextCtor();
  if (!AudioCtxCtor) return null;
  if (Number.isFinite(targetSampleRate) && targetSampleRate > 0) {
    try {
      return new AudioCtxCtor({ sampleRate: targetSampleRate });
    } catch {
      // Fallback to host default sample rate when explicit sampleRate is unsupported
    }
  }
  return new AudioCtxCtor();
}

export function attachVoiceBackgroundStop(onStop: () => void): () => void {
  let active = true;
  const trigger = (): void => {
    if (!active) return;
    onStop();
  };
  const onVis = (): void => {
    if (typeof document !== 'undefined' && document.hidden) trigger();
  };
  if (typeof document !== 'undefined') document.addEventListener('visibilitychange', onVis);
  if (typeof window !== 'undefined') {
    window.addEventListener('pagehide', trigger);
    window.addEventListener('bf-tablet-background', trigger);
  }
  return () => {
    if (!active) return;
    active = false;
    if (typeof document !== 'undefined') document.removeEventListener('visibilitychange', onVis);
    if (typeof window !== 'undefined') {
      window.removeEventListener('pagehide', trigger);
      window.removeEventListener('bf-tablet-background', trigger);
    }
  };
}

export class VoiceMicTester {
  private active = false;
  private startToken = 0;
  private stream: MediaStream | null = null;
  private audioCtx: AudioContext | null = null;
  private sourceNode: MediaStreamAudioSourceNode | null = null;
  private analyserNode: AnalyserNode | null = null;
  private processorNode: ScriptProcessorNode | null = null;
  private gainNode: GainNode | null = null;
  private pollTimer: ReturnType<typeof setInterval> | null = null;
  private trackedTrack: MediaStreamTrack | null = null;
  private trackEndedHandler: (() => void) | null = null;
  private unsubBgStop: (() => void) | null = null;
  private onLevelCb: ((level: number) => void) | null = null;

  get isRunning(): boolean {
    return this.active;
  }

  async start(
    opts: { deviceId?: string; deviceLabel?: string },
    cb: VoiceMicTesterCallbacks,
  ): Promise<boolean> {
    this.stop(false);
    const myToken = ++this.startToken;
    const AudioCtxCtor = resolveAudioContextCtor();
    if (!AudioCtxCtor) {
      cb.onError?.(t('当前环境不支持 Web Audio 采集'));
      return false;
    }

    let opened: OpenMicStreamResult;
    try {
      opened = await openMicStreamWithFallback({ deviceId: opts.deviceId });
    } catch (err) {
      if (myToken === this.startToken) cb.onError?.(mapVoiceRecorderError(err));
      return false;
    }

    if (myToken !== this.startToken) {
      stopStreamTracks(opened.stream);
      return false;
    }

    let ctx: AudioContext | null = null;
    try {
      ctx = new AudioCtxCtor();
      if (ctx.state === 'suspended') {
        await ctx.resume().catch(() => undefined);
      }
      if (myToken !== this.startToken) {
        stopStreamTracks(opened.stream);
        void ctx.close().catch(() => undefined);
        return false;
      }

      const source = ctx.createMediaStreamSource(opened.stream);
      this.stream = opened.stream;
      this.audioCtx = ctx;
      this.sourceNode = source;
      this.onLevelCb = cb.onLevel;
      this.active = true;
      this.unsubBgStop = attachVoiceBackgroundStop(() => this.stop());

      if (typeof ctx.createAnalyser === 'function') {
        const analyser = ctx.createAnalyser();
        analyser.fftSize = 1024;
        source.connect(analyser);
        this.analyserNode = analyser;
        const buf = new Float32Array(analyser.fftSize || 1024);
        const sample = (): void => {
          if (!this.active || !this.analyserNode) return;
          this.analyserNode.getFloatTimeDomainData(buf);
          cb.onLevel(computeRmsLevel(buf).level);
        };
        sample();
        this.pollTimer = setInterval(sample, MIC_TEST_LEVEL_TICK_MS);
      } else if (typeof ctx.createScriptProcessor === 'function') {
        const processor = ctx.createScriptProcessor(2048, 1, 1);
        const gain = ctx.createGain();
        gain.gain.value = 0;
        let lastEmitMs = 0;
        processor.onaudioprocess = (ev: AudioProcessingEvent) => {
          if (!this.active) return;
          const now = Date.now();
          if (now - lastEmitMs < MIC_TEST_LEVEL_TICK_MS) return;
          lastEmitMs = now;
          cb.onLevel(computeRmsLevel(ev.inputBuffer.getChannelData(0)).level);
        };
        source.connect(processor);
        processor.connect(gain);
        gain.connect(ctx.destination);
        this.processorNode = processor;
        this.gainNode = gain;
      }

      const primaryTrack =
        (typeof opened.stream.getAudioTracks === 'function'
          ? opened.stream.getAudioTracks()[0]
          : undefined) ??
        (typeof opened.stream.getTracks === 'function' ? opened.stream.getTracks()[0] : undefined);
      if (primaryTrack && typeof primaryTrack.addEventListener === 'function') {
        const onEnded = (): void => {
          if (!this.active) return;
          this.stop(true);
          cb.onDeviceEnded?.();
        };
        primaryTrack.addEventListener('ended', onEnded);
        this.trackedTrack = primaryTrack;
        this.trackEndedHandler = onEnded;
      }

      if (opened.usedFallback) {
        cb.onFallback?.(
          opened.fallbackReason ?? 'unavailable',
          formatDeviceFallbackMessage(opts.deviceLabel),
        );
      }
      return true;
    } catch (err) {
      const stillCurrent = myToken === this.startToken;
      stopStreamTracks(opened.stream);
      if (ctx && !this.audioCtx) void ctx.close().catch(() => undefined);
      this.stop(false);
      if (stillCurrent) cb.onError?.(mapVoiceRecorderError(err));
      return false;
    }
  }

  stop(emitZero = true): void {
    this.startToken += 1;
    const wasActive = this.active;
    const prevLevelCb = this.onLevelCb;
    this.active = false;
    this.onLevelCb = null;
    this.unsubBgStop?.();
    this.unsubBgStop = null;

    if (this.pollTimer !== null) {
      clearInterval(this.pollTimer);
      this.pollTimer = null;
    }
    if (this.trackedTrack && this.trackEndedHandler) {
      if (typeof this.trackedTrack.removeEventListener === 'function') {
        this.trackedTrack.removeEventListener('ended', this.trackEndedHandler);
      }
      this.trackedTrack = null;
      this.trackEndedHandler = null;
    }
    if (this.processorNode) {
      this.processorNode.onaudioprocess = null;
      try {
        this.processorNode.disconnect();
      } catch {
        // Ignore
      }
      this.processorNode = null;
    }
    if (this.analyserNode) {
      try {
        this.analyserNode.disconnect();
      } catch {
        // Ignore
      }
      this.analyserNode = null;
    }
    if (this.sourceNode) {
      try {
        this.sourceNode.disconnect();
      } catch {
        // Ignore
      }
      this.sourceNode = null;
    }
    if (this.gainNode) {
      try {
        this.gainNode.disconnect();
      } catch {
        // Ignore
      }
      this.gainNode = null;
    }
    if (this.stream) {
      stopStreamTracks(this.stream);
      this.stream = null;
    }
    if (this.audioCtx) {
      const ctx = this.audioCtx;
      this.audioCtx = null;
      void ctx.close().catch(() => undefined);
    }
    if (emitZero && wasActive) {
      prevLevelCb?.(0);
    }
  }
}

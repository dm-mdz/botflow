/** T4-ISS-14: 4-OS native streaming ASR adapter w/ live draft span rewrite & 5724..5728 fallback. */
import { t } from '../../lib/i18n/index.svelte';
import { getRawHostApi, hostBridge, type NativeAsrEventPayload, type NativeAsrProbeResult } from '../../rpc/host_bridge';
import { prefsStore } from '../prefs.svelte';
import { voiceAsrConfigStore } from '../voice_asr_config.svelte';
import { mapVoiceError, VoiceSessionController, type VoiceSessionCallbacks, type VoiceSessionStartOptions } from './voice_rpc_actions';

const UNSUPPORTED_PROBE: NativeAsrProbeResult = { supported: false, engine: 'none', supportsStreamingPartial: false, supportsOffline: false, reason: 'UNSUPPORTED_ON_HOST' };
let probePromise: Promise<NativeAsrProbeResult> | null = null;
let lastResolvedProbe: NativeAsrProbeResult | null = null;

const isNativePermissionDenied = (code?: string, err?: unknown): boolean =>
  code === 'PERMISSION_DENIED' || /permission[_\s-]*denied|record_audio|权限/i.test(err instanceof Error ? err.message : String(err ?? ''));
function markNativeAsrSessionUnavailable(reason: string): void {
  const next: NativeAsrProbeResult = { ...UNSUPPORTED_PROBE, reason };
  lastResolvedProbe = next;
  probePromise = Promise.resolve(next);
}

const isNativeAsrAllowed = (): boolean =>
  prefsStore.voiceNativeAsrEnabled && prefsStore.voiceAsrPreferredEngine !== 'remote';
export const hasRawNativeAsrHost = (): boolean => typeof getRawHostApi()?.asrProbe === 'function';
export function resetNativeAsrProbeCache(): void {
  probePromise = null;
  lastResolvedProbe = null;
}
export function probeNativeAsr(forceRefresh = false): Promise<NativeAsrProbeResult> {
  if (!hasRawNativeAsrHost()) return Promise.resolve(UNSUPPORTED_PROBE);
  if (!forceRefresh && probePromise) return probePromise;
  probePromise = hostBridge.asrProbe!()
    .then((res) => (res && typeof res.supported === 'boolean' ? res : UNSUPPORTED_PROBE))
    .catch(() => UNSUPPORTED_PROBE)
    .then((res) => ((lastResolvedProbe = res), res));
  return probePromise;
}

export interface NativeAsrSpanState {
  convId: number;
  utteranceId: string;
  spanStart: number;
  spanEnd: number;
  committedCount: number;
  anchored?: boolean;
}
export function applyNativeAsrTextEvent(
  currentText: string,
  span: NativeAsrSpanState,
  ev: Pick<NativeAsrEventPayload, 'kind' | 'utteranceId' | 'text'>,
): { nextText: string; nextSpan: NativeAsrSpanState; committed: boolean; caretPos: number } {
  const incoming = typeof ev.text === 'string' ? ev.text.trim() : '';
  if (!incoming || (ev.kind !== 'partial' && ev.kind !== 'final')) {
    return { nextText: currentText, nextSpan: span, committed: false, caretPos: span.spanEnd };
  }
  const uid = (ev.utteranceId ?? '').trim() || 'default';
  const same = span.utteranceId === uid && span.spanStart >= 0 && span.spanEnd <= currentText.length;
  const useAnchor = !same && span.anchored === true && span.spanStart >= 0 && span.spanStart <= currentText.length;
  const start = same || useAnchor ? span.spanStart : currentText.length;
  const end = same
    ? span.spanEnd
    : useAnchor
      ? Math.max(start, Math.min(currentText.length, span.spanEnd))
      : currentText.length;
  const prefix = currentText.slice(0, start);
  const tail = currentText.slice(end);
  const leadSpace = prefix && /[A-Za-z0-9]$/.test(prefix) && /^[A-Za-z0-9]/.test(incoming) ? ' ' : '';
  const trailSpace = tail && /[A-Za-z0-9]$/.test(incoming) && /^[A-Za-z0-9]/.test(tail) ? ' ' : '';
  const piece = `${leadSpace}${incoming}`;
  const nextEnd = start + piece.length;
  const committed = ev.kind === 'final';
  return {
    nextText: `${prefix}${piece}${trailSpace}${tail}`,
    committed,
    caretPos: nextEnd,
    nextSpan: {
      convId: span.convId,
      utteranceId: committed ? '' : uid,
      spanStart: committed ? nextEnd : start,
      spanEnd: nextEnd + (committed ? 0 : trailSpace.length),
      committedCount: span.committedCount + (committed ? 1 : 0),
      ...(span.anchored ? { anchored: true } : {}),
    },
  };
}
export async function prepareVoiceStartConfig(forcePreheat: boolean): Promise<{
  ready: boolean; nativeSupported: boolean; cfg: ReturnType<typeof voiceAsrConfigStore.snapshot>; error?: string;
}> {
  if (isNativeAsrAllowed() && hasRawNativeAsrHost() && (await probeNativeAsr()).supported) return { ready: true, nativeSupported: true, cfg: voiceAsrConfigStore.snapshot() };
  const needsFetch = !(voiceAsrConfigStore.loaded && voiceAsrConfigStore.enabled);
  const cfg = needsFetch ? await voiceAsrConfigStore.preheat(forcePreheat) : voiceAsrConfigStore.snapshot();
  if (cfg.lastError && !cfg.enabled) return { ready: false, nativeSupported: false, cfg, error: cfg.lastError || t('无法读取语音输入配置，请检查本机内核连接') };
  return { ready: cfg.enabled, nativeSupported: false, cfg };
}

export interface HybridVoiceCallbacks extends VoiceSessionCallbacks {
  getDraftText?: (convId: number) => string;
  setDraftText?: (convId: number, text: string) => void;
  getCaretRange?: (convId: number) => { start: number; end: number } | null;
  onNativeCaretChange?: (convId: number, caretPos: number) => void;
  onNativeCommit?: (convId: number) => void;
}
export class HybridVoiceSessionController {
  private backend: VoiceSessionController | null = null;
  private nativeSid = '';
  private unsubNative: (() => void) | null = null;
  private span: NativeAsrSpanState = { convId: 0, utteranceId: '', spanStart: 0, spanEnd: 0, committedCount: 0 };
  private lastOpts: VoiceSessionStartOptions = {};
  private epoch = 0;

  constructor(private readonly cb: HybridVoiceCallbacks) {}
  get isRecording(): boolean { return Boolean(this.nativeSid) || Boolean(this.backend?.isRecording); }
  get isTranscribing(): boolean { return Boolean(this.backend?.isTranscribing); }
  get isNativeMode(): boolean { return Boolean(this.nativeSid); }

  start(opts: VoiceSessionStartOptions = {}): Promise<number> {
    if (this.isRecording) return Promise.resolve(1);
    const myEpoch = ++this.epoch;
    this.lastOpts = opts;
    if (!isNativeAsrAllowed() || !hasRawNativeAsrHost() || (lastResolvedProbe && !lastResolvedProbe.supported)) {
      return this.startBackend(myEpoch, opts);
    }
    return this.startWithNativeProbe(myEpoch, opts);
  }
  private async startWithNativeProbe(myEpoch: number, opts: VoiceSessionStartOptions): Promise<number> {
    const probe = await probeNativeAsr();
    if (myEpoch !== this.epoch) return 0;
    if (isNativeAsrAllowed() && probe.supported && hostBridge.asrStart && hostBridge.onAsrEvent) {
      const convId = opts.convId ?? 0;
      const curText = this.cb.getDraftText ? this.cb.getDraftText(convId) : '';
      const range = this.cb.getCaretRange?.(convId);
      const start = range && range.start >= 0 && range.start <= curText.length ? range.start : curText.length;
      const end = range && range.end >= start && range.end <= curText.length ? range.end : start;
      this.span = { convId, utteranceId: '', spanStart: start, spanEnd: end, committedCount: 0, anchored: true };
      this.unsubNative?.();
      this.unsubNative = hostBridge.onAsrEvent((ev) => this.handleNativeEvent(myEpoch, ev));
      const lang = opts.language && opts.language !== 'auto' ? opts.language : undefined;
      let res: Awaited<ReturnType<NonNullable<typeof hostBridge.asrStart>>> | null = null;
      let startErr: unknown = null;
      try {
        res = await hostBridge.asrStart({ ...(lang ? { language: lang, locale: lang } : {}), preferOffline: probe.supportsOffline });
      } catch (err) { startErr = err; }
      if (myEpoch !== this.epoch) return (this.teardownNative(true), 0);
      if (this.backend) {
        if (res?.ok && res.sessionId) void hostBridge.asrCancel?.(res.sessionId).catch(() => undefined);
        return 1;
      }
      if (res?.ok) return ((this.nativeSid = res.sessionId ?? 'native'), 1);
      this.teardownNative(false);
      if (isNativePermissionDenied(res?.code, res?.error ?? startErr)) {
        throw new Error(res?.error || (startErr instanceof Error ? startErr.message : '') || t('麦克风或语音识别权限未开启'));
      }
      if (res?.code !== 'BUSY' && res?.code !== 'NETWORK') markNativeAsrSessionUnavailable(res?.code || 'ASR_START_FAILED');
    }
    return this.startBackend(myEpoch, opts);
  }
  private async startBackend(myEpoch: number, opts: VoiceSessionStartOptions): Promise<number> {
    if (myEpoch !== this.epoch) return 0;
    if (!voiceAsrConfigStore.loaded) await voiceAsrConfigStore.preheat(false).catch(() => undefined);
    if (myEpoch !== this.epoch) return 0;
    const ctrl = new VoiceSessionController(this.cb);
    this.backend = ctrl;
    try { return await ctrl.start(opts); } catch (err) { if (this.backend === ctrl) this.backend = null; throw err; }
  }
  private handleNativeEvent(myEpoch: number, ev: NativeAsrEventPayload): void {
    if (myEpoch !== this.epoch || (this.nativeSid && ev.sessionId && ev.sessionId !== this.nativeSid)) return;
    if (ev.kind === 'level') {
      if (typeof ev.level === 'number') this.cb.onLevel?.(ev.level);
      if (typeof ev.speechActive === 'boolean') this.cb.onSpeechActive?.(ev.speechActive);
    } else if (ev.kind === 'partial' || ev.kind === 'final') {
      if (this.cb.getDraftText && this.cb.setDraftText) {
        const cur = this.cb.getDraftText(this.span.convId);
        let activeSpan = this.span;
        if (!activeSpan.utteranceId && this.cb.getCaretRange) {
          const range = this.cb.getCaretRange(activeSpan.convId);
          if (range && range.start >= 0 && range.start <= cur.length) {
            const s = range.start;
            const e = range.end >= s && range.end <= cur.length ? range.end : s;
            activeSpan = { ...activeSpan, spanStart: s, spanEnd: e, anchored: true };
          }
        }
        const res = applyNativeAsrTextEvent(cur, activeSpan, ev);
        this.span = res.nextSpan;
        if (res.nextText !== cur) {
          this.cb.setDraftText(this.span.convId, res.nextText);
          this.cb.onNativeCaretChange?.(this.span.convId, res.caretPos);
        }
        if (res.committed) this.cb.onNativeCommit?.(this.span.convId);
      } else if (ev.kind === 'final' && ev.text?.trim()) {
        this.span = { ...this.span, committedCount: this.span.committedCount + 1 };
        this.cb.onDeliver?.(this.span.convId, ev.text.trim());
      } else if (ev.kind === 'partial' && ev.text) this.cb.onPreview?.(ev.text);
    } else if (ev.kind === 'error') {
      if (ev.errorCode !== 'PERMISSION_DENIED' && ev.errorCode !== 'EMPTY' && ev.fallbackSuggested !== false && this.span.committedCount === 0) {
        if (ev.errorCode !== 'BUSY' && ev.errorCode !== 'NETWORK') markNativeAsrSessionUnavailable(ev.errorCode || 'UNAVAILABLE');
        this.teardownNative(true);
        void this.startBackend(myEpoch, this.lastOpts).catch((err) => this.endNative(mapVoiceError(err)));
        return;
      }
      this.endNative(ev.errorMessage || (ev.errorCode === 'PERMISSION_DENIED' ? t('麦克风或语音识别权限未开启') : t('语音识别失败')));
    } else if (ev.kind === 'end') this.endNative();
  }
  private endNative(errMsg?: string): void {
    this.teardownNative(false);
    if (errMsg) this.cb.onError?.(errMsg);
    this.cb.onSessionEnd?.();
  }
  private teardownNative(sendCancel: boolean): void {
    const sid = this.nativeSid;
    this.nativeSid = '';
    this.unsubNative?.();
    this.unsubNative = null;
    if (sendCancel && sid) void hostBridge.asrCancel?.(sid).catch(() => undefined);
  }
  stop(): Promise<void> {
    if (!this.nativeSid) return this.backend ? this.backend.stop() : Promise.resolve();
    return this.stopNative();
  }
  private async stopNative(): Promise<void> {
    await hostBridge.asrStop?.(this.nativeSid).catch(() => undefined);
    this.endNative();
  }
  cancel(): Promise<void> {
    this.epoch += 1;
    if (this.nativeSid || this.unsubNative) this.teardownNative(true);
    const b = this.backend;
    this.backend = null;
    return b ? b.cancel() : Promise.resolve();
  }
  waitForTerminal(timeoutMs = 4000): Promise<void> {
    return this.backend ? this.backend.waitForTerminal(timeoutMs) : Promise.resolve();
  }
  destroy(): void {
    this.epoch += 1;
    this.teardownNative(true);
    this.backend?.destroy();
    this.backend = null;
  }
}

import { abilityAccessCtrl, bundleManager, common, Permissions } from '@kit.AbilityKit';
import { speechRecognizer } from '@kit.CoreSpeechKit';
import { formatOhosError } from './OhosErrorFormat';

const MIC_PERMISSION: Permissions = 'ohos.permission.MICROPHONE';

export interface OhosAsrProbeResult {
  ok: boolean;
  supported: boolean;
  engine: 'harmony_core_speech' | 'none';
  platform: 'harmonyos';
  supportsStreamingPartial: boolean;
  supportsOffline: boolean;
  reason?: string;
}

export interface OhosAsrStartResult {
  ok: boolean;
  sessionId?: string;
  engine?: 'harmony_core_speech';
  code?: string;
  error?: string;
}

export interface OhosAsrEvent {
  sessionId: string;
  kind: 'partial' | 'final' | 'level' | 'error' | 'end';
  seq: number;
  utteranceId?: string;
  text?: string;
  level?: number;
  speechActive?: boolean;
  errorCode?: string;
  errorMessage?: string;
  fallbackSuggested?: boolean;
}

/**
 * HarmonyOS NEXT native on-device streaming ASR bridge (`T4-ISS-14`):
 * Uses `@kit.CoreSpeechKit` `speechRecognizer` with verified `online: 1` (offline NPU mode
 * per `@hms.ai.speechRecognizer.d.ts:281`), streaming volatile partial + final auto-correction.
 */
export class OhosSpeechBridge {
  private context: common.UIAbilityContext;
  private engine: speechRecognizer.SpeechRecognitionEngine | null = null;
  private activeSessionId: string = '';
  private seqCounter: number = 0;
  private utteranceCounter: number = 1;
  private eventCb: ((ev: OhosAsrEvent) => void) | null = null;
  private ended: boolean = false;

  constructor(context: common.UIAbilityContext) {
    this.context = context;
  }

  private createEngineParams(): speechRecognizer.CreateEngineParams {
    return { language: 'zh-CN', online: 1, extraParams: { locate: 'CN', recognizerMode: 'long' } };
  }

  async probe(): Promise<OhosAsrProbeResult> {
    let tmp: speechRecognizer.SpeechRecognitionEngine | null = null;
    try {
      tmp = await speechRecognizer.createEngine(this.createEngineParams());
      return {
        ok: true, supported: true, engine: 'harmony_core_speech',
        platform: 'harmonyos', supportsStreamingPartial: true, supportsOffline: true,
      };
    } catch (err) {
      return {
        ok: true, supported: false, engine: 'none', platform: 'harmonyos',
        supportsStreamingPartial: false, supportsOffline: false, reason: formatOhosError(err as Object),
      };
    } finally {
      try { tmp?.shutdown(); } catch (_e) {}
    }
  }

  async start(params: Record<string, Object>, onEvent: (ev: OhosAsrEvent) => void): Promise<OhosAsrStartResult> {
    await this.cancel();
    if (!(await this.ensureMicPermission())) {
      return { ok: false, code: 'PERMISSION_DENIED', error: 'ohos.permission.MICROPHONE denied' };
    }
    const rawSid = String(params['sessionId'] ?? '').trim();
    const sessionId = rawSid.length > 0 ? rawSid : `ohos_${Date.now()}`;
    this.activeSessionId = sessionId;
    this.seqCounter = 0;
    this.utteranceCounter = 1;
    this.eventCb = onEvent;
    this.ended = false;
    try {
      const eng = await speechRecognizer.createEngine(this.createEngineParams());
      this.engine = eng;
      eng.setListener({
        onStart: (sid: string) => {
          this.emit({ sessionId: sid || sessionId, kind: 'level', seq: ++this.seqCounter, level: 0.14, speechActive: false });
        },
        onEvent: (sid: string, eventCode: number) => {
          const speaking = eventCode === 1;
          this.emit({ sessionId: sid || sessionId, kind: 'level', seq: ++this.seqCounter, level: speaking ? 0.56 : 0.08, speechActive: speaking });
        },
        onResult: (sid: string, res: speechRecognizer.SpeechRecognitionResult) => {
          const uttId = `u${this.utteranceCounter}`;
          this.emit({ sessionId: sid || sessionId, kind: res.isFinal ? 'final' : 'partial', seq: ++this.seqCounter, utteranceId: uttId, text: res.result ?? '' });
          this.emit({ sessionId: sid || sessionId, kind: 'level', seq: ++this.seqCounter, level: 0.48, speechActive: true });
          if (res.isFinal) this.utteranceCounter += 1;
        },
        onComplete: (sid: string) => {
          this.emitEndOnce(sid || sessionId);
          this.teardownEngine();
        },
        onError: (sid: string, errCode: number, errMsg: string) => {
          this.emit({
            sessionId: sid || sessionId, kind: 'error', seq: ++this.seqCounter,
            errorCode: errCode === 1002200006 ? 'BUSY' : 'UNAVAILABLE',
            errorMessage: errMsg || `core_speech_err_${errCode}`, fallbackSuggested: true,
          });
          this.emitEndOnce(sid || sessionId);
          this.teardownEngine();
        },
      });
      eng.startListening({
        sessionId: sessionId,
        audioInfo: { audioType: 'pcm', sampleRate: 16000, soundChannel: 1, sampleBit: 16 },
        extraParams: { recognitionMode: 0, vadBegin: 10000, vadEnd: 3000, maxAudioDuration: 60000 },
      });
      return { ok: true, sessionId: sessionId, engine: 'harmony_core_speech' };
    } catch (err) {
      this.teardownEngine();
      return { ok: false, code: 'UNAVAILABLE', error: formatOhosError(err as Object) };
    }
  }

  async stop(sessionId?: string): Promise<void> {
    const sid = (sessionId && sessionId.length > 0) ? sessionId : this.activeSessionId;
    if (this.engine !== null && sid.length > 0) { try { this.engine.finish(sid); } catch (_e) {} }
    this.emitEndOnce(sid);
    this.teardownEngine();
  }

  async cancel(sessionId?: string): Promise<void> {
    const sid = (sessionId && sessionId.length > 0) ? sessionId : this.activeSessionId;
    if (this.engine !== null && sid.length > 0) { try { this.engine.cancel(sid); } catch (_e) {} }
    this.emitEndOnce(sid);
    this.teardownEngine();
  }

  private emit(ev: OhosAsrEvent): void { try { this.eventCb?.(ev); } catch (_e) {} }

  private emitEndOnce(sid: string): void {
    if (this.ended || sid.length === 0) return;
    this.ended = true;
    this.emit({ sessionId: sid, kind: 'end', seq: ++this.seqCounter });
  }

  private teardownEngine(): void {
    const eng = this.engine;
    this.engine = null;
    this.activeSessionId = '';
    this.eventCb = null;
    if (eng !== null) { try { eng.shutdown(); } catch (_e) {} }
  }

  private async ensureMicPermission(): Promise<boolean> {
    const atManager = abilityAccessCtrl.createAtManager();
    try {
      const info = await bundleManager.getBundleInfoForSelf(bundleManager.BundleFlag.GET_BUNDLE_INFO_WITH_APPLICATION);
      if (atManager.checkAccessTokenSync(info.appInfo.accessTokenId, MIC_PERMISSION) === abilityAccessCtrl.GrantStatus.PERMISSION_GRANTED) return true;
      const req = await atManager.requestPermissionsFromUser(this.context, [MIC_PERMISSION]);
      return (req?.authResults?.length ?? 0) > 0 && req.authResults[0] === abilityAccessCtrl.GrantStatus.PERMISSION_GRANTED;
    } catch (_err) {
      return false;
    }
  }
}

import { abilityAccessCtrl, bundleManager, common, Permissions } from '@kit.AbilityKit';
import { audio } from '@kit.AudioKit';
import { util } from '@kit.ArkTS';
import { formatOhosError } from './OhosErrorFormat';

const MIC_PERMISSION: Permissions = 'ohos.permission.MICROPHONE';
const SAMPLE_RATE: number = 16000;

export interface OhosMicChunk {
  pcm16leBase64: string;
  sampleRate: number;
  rmsLevel: number;
  elapsedMs: number;
}

/**
 * HarmonyOS NEXT native microphone capture bridge (`@kit.AudioKit` `AudioCapturer`
 * 16kHz mono PCM16LE + RMS) streaming chunks to Svelte 5 `VoiceRecorderController`.
 */
export class OhosMicBridge {
  private context: common.UIAbilityContext;
  private capturer: audio.AudioCapturer | null = null;
  private running: boolean = false;
  private startedMs: number = 0;
  private base64Helper: util.Base64Helper = new util.Base64Helper();

  constructor(context: common.UIAbilityContext) {
    this.context = context;
  }

  async startCapture(
    onChunk: (chunk: OhosMicChunk) => void,
    onError?: (message: string) => void,
  ): Promise<string | null> {
    await this.stopCapture();
    const granted = await this.ensureMicPermission();
    if (!granted) {
      return 'ohos.permission.MICROPHONE denied';
    }
    try {
      const streamInfo: audio.AudioStreamInfo = {
        samplingRate: audio.AudioSamplingRate.SAMPLE_RATE_16000,
        channels: audio.AudioChannel.CHANNEL_1,
        sampleFormat: audio.AudioSampleFormat.SAMPLE_FORMAT_S16LE,
        encodingType: audio.AudioEncodingType.ENCODING_TYPE_RAW,
      };
      const capturerInfo: audio.AudioCapturerInfo = {
        source: audio.SourceType.SOURCE_TYPE_VOICE_RECOGNITION,
        capturerFlags: 0,
      };
      const cap = await audio.createAudioCapturer({
        streamInfo: streamInfo,
        capturerInfo: capturerInfo,
      });
      this.capturer = cap;
      this.running = true;
      this.startedMs = Date.now();

      cap.on('stateChange', (state: audio.AudioState) => {
        if (this.running && (state === audio.AudioState.STATE_STOPPED || state === audio.AudioState.STATE_RELEASED)) {
          this.reportRuntimeError(`AudioCapturer interrupted (state=${state})`, onError);
        }
      });

      cap.on('readData', (buf: ArrayBuffer) => {
        if (!this.running) {
          return;
        }
        if (buf.byteLength <= 0) {
          this.reportRuntimeError('AudioCapturer readData returned empty buffer', onError);
          return;
        }
        try {
          const bytes = new Uint8Array(buf);
          const view = new DataView(buf);
          const sampleCount = Math.floor(buf.byteLength / 2);
          let sumSq = 0;
          for (let i = 0; i < sampleCount; i += 1) {
            const s = view.getInt16(i * 2, true) / 32768.0;
            sumSq += s * s;
          }
          const rms = sampleCount > 0 ? Math.min(1.0, Math.sqrt(sumSq / sampleCount) * 4.0) : 0;
          onChunk({
            pcm16leBase64: this.base64Helper.encodeToStringSync(bytes),
            sampleRate: SAMPLE_RATE,
            rmsLevel: rms,
            elapsedMs: Date.now() - this.startedMs,
          });
        } catch (err) {
          this.reportRuntimeError(`AudioCapturer readData failed: ${formatOhosError(err as Object)}`, onError);
        }
      });

      await cap.start();
      return null;
    } catch (err) {
      const msg = `AudioCapturer start failed: ${formatOhosError(err as Object)}`;
      await this.stopCapture();
      if (onError !== undefined) {
        try { onError(msg); } catch (_cbErr) {}
      }
      return msg;
    }
  }

  private reportRuntimeError(message: string, onError?: (message: string) => void): void {
    if (!this.running) {
      return;
    }
    this.running = false;
    void this.stopCapture();
    if (onError !== undefined) {
      try { onError(message); } catch (_cbErr) {}
    }
  }

  async stopCapture(): Promise<void> {
    this.running = false;
    const cap = this.capturer;
    this.capturer = null;
    if (cap !== null) {
      try { cap.off('readData'); } catch (_err) {}
      try { cap.off('stateChange'); } catch (_err) {}
      try {
        await cap.stop();
      } catch (_err) {}
      try {
        await cap.release();
      } catch (_err) {}
    }
  }

  private async ensureMicPermission(): Promise<boolean> {
    const atManager = abilityAccessCtrl.createAtManager();
    let tokenId: number = 0;
    try {
      const info = await bundleManager.getBundleInfoForSelf(
        bundleManager.BundleFlag.GET_BUNDLE_INFO_WITH_APPLICATION,
      );
      tokenId = info.appInfo.accessTokenId;
    } catch (_err) {
      return false;
    }
    const status = atManager.checkAccessTokenSync(tokenId, MIC_PERMISSION);
    if (status === abilityAccessCtrl.GrantStatus.PERMISSION_GRANTED) {
      return true;
    }
    try {
      const req = await atManager.requestPermissionsFromUser(this.context, [MIC_PERMISSION]);
      const results = req?.authResults ?? [];
      return results.length > 0 && results[0] === abilityAccessCtrl.GrantStatus.PERMISSION_GRANTED;
    } catch (_err) {
      return false;
    }
  }
}

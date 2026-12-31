export type OhosAudioOwner = 'none' | 'voice_asr' | 'afar_audio';

/**
 * Serial audio lifecycle arbitrator (`S3_LLD_TRAIN2_1C_PHONE_1TO1_AND_2_3B_MOBILE.md` §5.5).
 * Ensures strictly at most 1 active audio owner (`voice_asr` vs `afar_audio`) at a time.
 */
export class OhosAudioArbitrator {
  private owner: OhosAudioOwner = 'none';
  private afarAudioDown: boolean = false;
  private afarAudioUp: boolean = false;

  getOwner(): OhosAudioOwner {
    return this.owner;
  }

  isAfarAudioUpLocked(): boolean {
    return this.owner === 'afar_audio' && this.afarAudioUp;
  }

  async acquireVoiceAsr(onStopAfarAudio?: () => Promise<void>): Promise<string | null> {
    if (this.owner === 'afar_audio' && this.afarAudioUp) {
      return 'AUDIO_ARBITRATOR_BUSY: remote desk audio_up active';
    }
    const needStopAfar = this.owner === 'afar_audio';
    this.owner = 'voice_asr';
    this.afarAudioDown = false;
    this.afarAudioUp = false;
    if (needStopAfar && onStopAfarAudio !== undefined) {
      await onStopAfarAudio();
    }
    return null;
  }

  async acquireAfarAudio(
    audioDown: boolean,
    audioUp: boolean,
    onStopVoiceAsr: () => Promise<void>,
  ): Promise<boolean> {
    if (!audioDown && !audioUp) {
      if (this.owner === 'afar_audio') {
        this.owner = 'none';
      }
      this.afarAudioDown = false;
      this.afarAudioUp = false;
      return false;
    }
    const needStopVoice = this.owner === 'voice_asr';
    this.owner = 'afar_audio';
    this.afarAudioDown = audioDown;
    this.afarAudioUp = audioUp;
    if (needStopVoice) {
      await onStopVoiceAsr();
    }
    return true;
  }

  release(owner: OhosAudioOwner): void {
    if (this.owner === owner) {
      this.owner = 'none';
      if (owner === 'afar_audio') {
        this.afarAudioDown = false;
        this.afarAudioUp = false;
      }
    }
  }
}

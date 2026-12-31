/**
 * BF-867 thin UI barrel re-exporting `VoiceSessionController` and helpers from
 * `bindings/actions/voice_rpc_actions` (preserves BF-ARCH-21 l3_shared -> bindings edge).
 */
export {
  attachVoiceBackgroundStop,
  cancelVoiceSessionRpc,
  createTransientVoiceHintTimer,
  formatDeviceFallbackMessage,
  formatVoiceEmptyAudioHint,
  mapVoiceError,
  mapVoiceWarnCode,
  startVoiceSessionRpc,
  stopVoiceSessionRpc,
  subscribeVoiceStatePush,
  VoiceSessionController,
  type TransientHintTimer,
  type VoiceSessionCallbacks,
  type VoiceSessionStartOptions,
} from '../../bindings/actions/voice_rpc_actions';

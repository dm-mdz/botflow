package io.botflow.mobile.shell.bridges

/**
 * Serial audio lifecycle arbitrator (`S3_LLD_TRAIN2_1C_PHONE_1TO1_AND_2_3B_MOBILE.md` §5.5).
 * Guarantees strictly at most 1 active audio owner (`VOICE_ASR` vs `AFAR_AUDIO`) at any instant:
 * - Opening `AFAR_AUDIO` automatically terminates any active `VOICE_ASR` capture.
 * - While `AFAR_AUDIO` holds `audioUp == true`, `VOICE_ASR` capture requests are denied cleanly.
 * - Closing `AFAR_AUDIO` or disabling both audio directions releases focus back to `NONE`.
 */
class MobileAudioArbitrator {
    enum class Owner {
        NONE,
        VOICE_ASR,
        AFAR_AUDIO,
    }

    private val lock = Any()
    private var currentOwner: Owner = Owner.NONE
    private var afarAudioDown: Boolean = false
    private var afarAudioUp: Boolean = false

    fun currentOwner(): Owner = synchronized(lock) { currentOwner }

    fun isAfarAudioUpLocked(): Boolean = synchronized(lock) {
        currentOwner == Owner.AFAR_AUDIO && afarAudioUp
    }

    /**
     * Attempts to claim audio ownership for `AndroidMicBridge` (`voice_asr`).
     * Returns `null` on success, or an error string if blocked by active `afar_audio` uplink.
     */
    fun acquireVoiceAsr(onStopAfarAudio: (() -> Unit)? = null): String? {
        val needStopAfar: Boolean
        synchronized(lock) {
            if (currentOwner == Owner.AFAR_AUDIO && afarAudioUp) {
                return "AUDIO_ARBITRATOR_BUSY: remote desk audio_up active"
            }
            needStopAfar = currentOwner == Owner.AFAR_AUDIO
            if (needStopAfar) {
                afarAudioDown = false
                afarAudioUp = false
            }
            currentOwner = Owner.VOICE_ASR
        }
        if (needStopAfar) {
            onStopAfarAudio?.invoke()
        }
        return null
    }

    /**
     * Claims or updates audio ownership for `AndroidRemoteDeskBridge` (`afar_audio`).
     * Automatically halts active `VOICE_ASR` capture before activating `AFAR_AUDIO`.
     */
    fun acquireAfarAudio(
        audioDown: Boolean,
        audioUp: Boolean,
        onStopVoiceAsr: () -> Unit,
    ): Boolean {
        val needStopVoice: Boolean
        synchronized(lock) {
            if (!audioDown && !audioUp) {
                if (currentOwner == Owner.AFAR_AUDIO) {
                    currentOwner = Owner.NONE
                }
                afarAudioDown = false
                afarAudioUp = false
                return false
            }
            needStopVoice = currentOwner == Owner.VOICE_ASR
            currentOwner = Owner.AFAR_AUDIO
            afarAudioDown = audioDown
            afarAudioUp = audioUp
        }
        if (needStopVoice) {
            onStopVoiceAsr()
        }
        return true
    }

    fun release(owner: Owner) {
        synchronized(lock) {
            if (currentOwner == owner) {
                currentOwner = Owner.NONE
                if (owner == Owner.AFAR_AUDIO) {
                    afarAudioDown = false
                    afarAudioUp = false
                }
            }
        }
    }
}

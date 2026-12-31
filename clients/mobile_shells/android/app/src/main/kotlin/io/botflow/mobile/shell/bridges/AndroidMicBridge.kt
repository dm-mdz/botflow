package io.botflow.mobile.shell.bridges

import android.annotation.SuppressLint
import android.content.Context
import android.media.AudioFormat
import android.media.AudioRecord
import android.media.MediaRecorder
import android.media.audiofx.AutomaticGainControl
import android.os.SystemClock
import android.util.Base64
import org.json.JSONObject
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.atomic.AtomicBoolean
import kotlin.math.min
import kotlin.math.sqrt

/**
 * Android native microphone bridge (`AudioRecord` 16kHz mono PCM16LE + RMS) paired with
 * `BfMicForegroundService` for Android 14+ foreground microphone compliance.
 */
class AndroidMicBridge(private val appContext: Context) {
    companion object {
        const val SAMPLE_RATE = 16000
        const val FRAME_SAMPLES = 3200 // 200ms @ 16kHz
    }

    private val running = AtomicBoolean(false)
    private var audioRecord: AudioRecord? = null
    private var agc: AutomaticGainControl? = null
    private var workerThread: Thread? = null

    @SuppressLint("MissingPermission")
    fun startCapture(onChunk: (JSONObject) -> Unit, onError: ((String) -> Unit)? = null): String? {
        stopCapture()
        val minBuf = AudioRecord.getMinBufferSize(
            SAMPLE_RATE,
            AudioFormat.CHANNEL_IN_MONO,
            AudioFormat.ENCODING_PCM_16BIT,
        )
        if (minBuf <= 0) return "Device does not support 16kHz mono PCM audio capture"

        val record = runCatching {
            AudioRecord(
                MediaRecorder.AudioSource.VOICE_RECOGNITION,
                SAMPLE_RATE,
                AudioFormat.CHANNEL_IN_MONO,
                AudioFormat.ENCODING_PCM_16BIT,
                maxOf(minBuf, FRAME_SAMPLES * 4),
            )
        }.getOrNull() ?: return "AudioRecord initialization failed (check RECORD_AUDIO permission)"

        if (record.state != AudioRecord.STATE_INITIALIZED) {
            record.release()
            return "AudioRecord handle failed to initialize"
        }

        BfMicForegroundService.start(appContext)
        audioRecord = record
        if (AutomaticGainControl.isAvailable()) {
            agc = runCatching {
                AutomaticGainControl.create(record.audioSessionId)?.apply { enabled = true }
            }.getOrNull()
        }
        running.set(true)
        val startedMs = SystemClock.elapsedRealtime()
        val startErr = runCatching { record.startRecording() }.exceptionOrNull()
        if (startErr != null) {
            running.set(false)
            stopCapture()
            val msg = "AudioRecord startRecording failed: ${startErr.message ?: startErr.javaClass.simpleName}"
            runCatching { onError?.invoke(msg) }
            return msg
        }

        workerThread = Thread {
            val shortBuf = ShortArray(FRAME_SAMPLES)
            val byteBuf = ByteArray(FRAME_SAMPLES * 2)
            while (running.get()) {
                var filled = 0
                while (filled < FRAME_SAMPLES && running.get()) {
                    val read = record.read(shortBuf, filled, FRAME_SAMPLES - filled)
                    if (read < 0) {
                        if (running.getAndSet(false)) {
                            runCatching { audioRecord?.stop() }
                            BfMicForegroundService.stop(appContext)
                            runCatching { onError?.invoke("AudioRecord read failed (code=$read)") }
                        }
                        break
                    }
                    if (read == 0) break
                    filled += read
                }
                if (!running.get() || filled <= 0) break
                val bb = ByteBuffer.wrap(byteBuf).order(ByteOrder.LITTLE_ENDIAN)
                var sumSq = 0.0
                for (i in 0 until filled) {
                    val sample = shortBuf[i]
                    bb.putShort(sample)
                    val norm = sample.toDouble() / 32768.0
                    sumSq += norm * norm
                }
                val rmsLevel = min(1.0, sqrt(sumSq / filled) * 4.0)
                val b64 = Base64.encodeToString(byteBuf, 0, filled * 2, Base64.NO_WRAP)
                val chunk = JSONObject()
                    .put("pcm16leBase64", b64)
                    .put("sampleRate", SAMPLE_RATE)
                    .put("rmsLevel", rmsLevel)
                    .put("elapsedMs", SystemClock.elapsedRealtime() - startedMs)
                onChunk(chunk)
            }
        }.apply {
            name = "bf-mobile-mic"
            start()
        }
        return null
    }

    fun stopCapture() {
        val wasRunning = running.getAndSet(false)
        if (wasRunning) {
            runCatching { audioRecord?.stop() }
            runCatching { workerThread?.join(300) }
        }
        workerThread = null
        runCatching { agc?.release() }
        agc = null
        runCatching { audioRecord?.release() }
        audioRecord = null
        BfMicForegroundService.stop(appContext)
    }
}

package io.botflow.mobile

import android.Manifest
import android.app.Activity
import android.content.pm.PackageManager
import android.media.AudioFormat
import android.media.AudioManager
import android.media.AudioRecord
import android.media.MediaRecorder
import android.media.audiofx.AcousticEchoCanceler
import android.media.audiofx.NoiseSuppressor
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.util.Log
import androidx.core.app.ActivityCompat
import androidx.core.content.ContextCompat
import io.flutter.plugin.common.EventChannel
import io.flutter.plugin.common.MethodCall
import io.flutter.plugin.common.MethodChannel
import java.util.concurrent.ConcurrentLinkedQueue
import java.util.concurrent.atomic.AtomicBoolean
import kotlin.math.PI
import kotlin.math.abs
import kotlin.math.exp
import kotlin.math.min
import kotlin.math.roundToInt
import kotlin.math.sqrt
import kotlin.math.tanh

/**
 * Native Android 16kHz / 16-bit mono PCM (`pcm16le`) microphone recorder bridge
 * with hardware NS/AEC (AGC disabled per `BF-655` to prevent floor noise pumping),
 * Afar-aligned 80Hz HPF + smooth tanh soft limiter, ~50ms streaming chunks,
 * and clean tail flush on stop (`BF-637`).
 */
class BfAudioRecordBridge(private val activity: Activity) : EventChannel.StreamHandler {
    private val mainHandler = Handler(Looper.getMainLooper())
    private val recording = AtomicBoolean(false)
    private val pendingEvents = ConcurrentLinkedQueue<HashMap<String, Any>>()

    @Volatile
    private var eventSink: EventChannel.EventSink? = null
    private var audioRecord: AudioRecord? = null
    private var noiseSuppressor: NoiseSuppressor? = null
    private var echoCanceler: AcousticEchoCanceler? = null
    private var captureThread: Thread? = null
    private var pendingPermissionResult: MethodChannel.Result? = null

    private var hpfAlpha = 0.9690724f
    private var hpfPrevX = 0.0f
    private var hpfPrevY = 0.0f

    fun handle(call: MethodCall, result: MethodChannel.Result) {
        when (call.method) {
            "hasPermission" -> result.success(hasAudioPermission())
            "requestPermission" -> {
                if (hasAudioPermission()) {
                    result.success(true)
                    return
                }
                if (pendingPermissionResult != null) {
                    result.error("ERR_PERM_BUSY", "正在请求麦克风权限", null)
                    return
                }
                pendingPermissionResult = result
                ActivityCompat.requestPermissions(
                    activity,
                    arrayOf(Manifest.permission.RECORD_AUDIO),
                    REQ_RECORD_AUDIO,
                )
            }
            "start" -> {
                val sampleRate = call.argument<Int>("sample_rate") ?: DEFAULT_SAMPLE_RATE
                startCapture(sampleRate, result)
            }
            "stop" -> {
                stopCapture(flushTail = true)
                result.success(null)
            }
            else -> result.notImplemented()
        }
    }

    fun onRequestPermissionsResult(
        requestCode: Int,
        grantResults: IntArray,
    ): Boolean {
        if (requestCode != REQ_RECORD_AUDIO) {
            return false
        }
        val cb = pendingPermissionResult
        pendingPermissionResult = null
        val granted = grantResults.isNotEmpty() &&
            grantResults[0] == PackageManager.PERMISSION_GRANTED
        cb?.success(granted)
        return true
    }

    private fun hasAudioPermission(): Boolean {
        return ContextCompat.checkSelfPermission(
            activity,
            Manifest.permission.RECORD_AUDIO,
        ) == PackageManager.PERMISSION_GRANTED
    }

    private fun attachAudioEffects(sessionId: Int): Boolean {
        releaseAudioEffects()
        if (sessionId == AudioManager.ERROR || sessionId <= 0) {
            return false
        }
        // BF-655: AutomaticGainControl intentionally omitted to avoid room-floor noise pumping.
        if (NoiseSuppressor.isAvailable()) {
            noiseSuppressor = runCatching {
                NoiseSuppressor.create(sessionId)?.apply { enabled = true }
            }.getOrNull()
        }
        if (AcousticEchoCanceler.isAvailable()) {
            echoCanceler = runCatching {
                AcousticEchoCanceler.create(sessionId)?.apply { enabled = true }
            }.getOrNull()
        }
        return noiseSuppressor?.enabled == true
    }

    private fun releaseAudioEffects() {
        runCatching { noiseSuppressor?.release() }
        noiseSuppressor = null
        runCatching { echoCanceler?.release() }
        echoCanceler = null
    }

    private fun startCapture(requestedRate: Int, result: MethodChannel.Result) {
        if (!hasAudioPermission()) {
            result.error(
                "ERR_PERM_DENIED",
                "未授予麦克风权限，请在系统设置中开启 BotFlow 麦克风访问",
                null,
            )
            return
        }
        if (recording.get()) {
            result.success(null)
            return
        }

        val sampleRate = if (requestedRate > 0) requestedRate else DEFAULT_SAMPLE_RATE
        val minBuf = AudioRecord.getMinBufferSize(
            sampleRate,
            AudioFormat.CHANNEL_IN_MONO,
            AudioFormat.ENCODING_PCM_16BIT,
        )
        if (minBuf <= 0) {
            result.error("ERR_NO_DEVICE", "当前设备不支持 16kHz 麦克风录音", null)
            return
        }
        // ~50ms chunks (1600B @ 16kHz mono PCM16LE) for crisp animation and low stop latency.
        val chunkBytes = ((sampleRate * 2) / 20) and 1.inv()
        val bufferBytes = maxOf(minBuf * 2, chunkBytes * 4)

        var srcLabel = "voice_comm"
        val recorder = try {
            createRecorder(MediaRecorder.AudioSource.VOICE_COMMUNICATION, sampleRate, bufferBytes)
                ?: run {
                    srcLabel = "voice_rec"
                    createRecorder(MediaRecorder.AudioSource.VOICE_RECOGNITION, sampleRate, bufferBytes)
                }
                ?: run {
                    srcLabel = "mic"
                    createRecorder(MediaRecorder.AudioSource.MIC, sampleRate, bufferBytes)
                }
        } catch (se: SecurityException) {
            result.error("ERR_PERM_DENIED", "未授予麦克风权限", null)
            return
        }

        if (recorder == null || recorder.state != AudioRecord.STATE_INITIALIZED) {
            recorder?.release()
            result.error("ERR_INIT_FAILED", "无法初始化原生麦克风设备", null)
            return
        }

        hpfAlpha = exp(-2.0 * PI * DSP_HPF_CUTOFF_HZ / sampleRate.toDouble()).toFloat()
        hpfPrevX = 0.0f
        hpfPrevY = 0.0f
        pendingEvents.clear()
        val nativeNs = attachAudioEffects(recorder.audioSessionId)
        Log.i(
            "CLI_ASR",
            "%%01CLI_ASR/6/MIC_START(l): src=$srcLabel mode=ns_aec native=${if (nativeNs) 1 else 0} reason=agc_off",
        )

        audioRecord = recorder
        recording.set(true)
        try {
            recorder.startRecording()
        } catch (err: IllegalStateException) {
            stopCapture(flushTail = false)
            result.error("ERR_START_FAILED", "启动麦克风失败：${err.message}", null)
            return
        }

        captureThread = Thread(
            { runCaptureLoop(recorder, sampleRate, chunkBytes) },
            "bf-audio-record",
        ).apply {
            isDaemon = true
            start()
        }
        result.success(null)
    }

    private fun createRecorder(
        source: Int,
        sampleRate: Int,
        bufferBytes: Int,
    ): AudioRecord? {
        return try {
            val rec = AudioRecord(
                source,
                sampleRate,
                AudioFormat.CHANNEL_IN_MONO,
                AudioFormat.ENCODING_PCM_16BIT,
                bufferBytes,
            )
            if (rec.state == AudioRecord.STATE_INITIALIZED) {
                rec
            } else {
                rec.release()
                null
            }
        } catch (_: Throwable) {
            null
        }
    }

    private fun runCaptureLoop(
        recorder: AudioRecord,
        sampleRate: Int,
        chunkBytes: Int,
    ) {
        val readBuf = ByteArray(chunkBytes)
        try {
            while (recording.get()) {
                val read = try {
                    recorder.read(readBuf, 0, readBuf.size)
                } catch (_: Throwable) {
                    break
                }
                if (read <= 0) {
                    continue
                }
                emitCleanedChunk(readBuf, read, sampleRate)
            }
            // Drain any remaining buffered tail samples before AudioRecord is released.
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) {
                for (attempt in 0 until 4) {
                    val tailRead = runCatching {
                        recorder.read(readBuf, 0, readBuf.size, AudioRecord.READ_NON_BLOCKING)
                    }.getOrDefault(0)
                    if (tailRead <= 0) {
                        break
                    }
                    emitCleanedChunk(readBuf, tailRead, sampleRate)
                }
            }
        } finally {
            mainHandler.post { drainPendingEventsOnMain() }
        }
    }

    private fun emitCleanedChunk(readBuf: ByteArray, length: Int, sampleRate: Int) {
        val alignedLen = length and 1.inv()
        if (alignedLen <= 0) {
            return
        }
        val payloadBytes = readBuf.copyOf(alignedLen)
        val rms = applyCleanupDspAndRms(payloadBytes, alignedLen)
        pendingEvents.add(
            hashMapOf<String, Any>(
                "type" to "pcm",
                "bytes" to payloadBytes,
                "rms" to rms,
                "sample_rate" to sampleRate,
            ),
        )
        mainHandler.post { drainPendingEventsOnMain() }
    }

    private fun drainPendingEventsOnMain() {
        val sink = eventSink ?: return
        while (true) {
            val ev = pendingEvents.poll() ?: break
            runCatching { sink.success(ev) }
        }
    }

    private fun softLimit(v: Float): Float {
        if (!v.isFinite()) return 0.0f
        val av = abs(v)
        if (av <= DSP_LIMIT_THRESH) {
            return v
        }
        val excess = ((av - DSP_LIMIT_THRESH) / DSP_LIMIT_HEADROOM).toDouble()
        val shaped = DSP_LIMIT_THRESH + DSP_LIMIT_HEADROOM * tanh(excess).toFloat()
        return if (v < 0.0f) -shaped else shaped
    }

    private fun applyCleanupDspAndRms(bytes: ByteArray, length: Int): Double {
        val samples = length / 2
        if (samples <= 0) return 0.0
        var prevX = hpfPrevX
        var prevY = hpfPrevY
        val alpha = hpfAlpha
        var sumSq = 0.0
        var i = 0
        while (i + 1 < length) {
            val lo = bytes[i].toInt() and 0xFF
            val hi = bytes[i + 1].toInt()
            val sample = (hi shl 8) or lo

            val x = sample.toFloat() * (1.0f / 32768.0f)
            val y = alpha * (prevY + x - prevX)
            prevX = x
            prevY = y

            val limited = softLimit(y)
            val scaled = (limited * 32767.0f).coerceIn(-32768.0f, 32767.0f).roundToInt()
            bytes[i] = (scaled and 0xFF).toByte()
            bytes[i + 1] = ((scaled shr 8) and 0xFF).toByte()

            val norm = scaled.toDouble() / 32768.0
            sumSq += norm * norm
            i += 2
        }
        hpfPrevX = prevX
        hpfPrevY = prevY
        return min(1.0, sqrt(sumSq / samples))
    }

    fun stopCapture(flushTail: Boolean = true) {
        recording.set(false)
        val rec = audioRecord
        audioRecord = null
        val thread = captureThread
        captureThread = null
        try {
            if (rec != null) {
                runCatching {
                    if (rec.recordingState == AudioRecord.RECORDSTATE_RECORDING) {
                        rec.stop()
                    }
                }
            }
            if (thread != null && thread !== Thread.currentThread()) {
                runCatching { thread.join(STOP_JOIN_TIMEOUT_MS) }
                if (thread.isAlive) {
                    thread.interrupt()
                }
            }
            if (flushTail) {
                if (Looper.myLooper() == Looper.getMainLooper()) {
                    drainPendingEventsOnMain()
                } else {
                    mainHandler.post { drainPendingEventsOnMain() }
                }
            } else {
                pendingEvents.clear()
            }
        } finally {
            releaseAudioEffects()
            if (rec != null) {
                runCatching { rec.release() }
            }
        }
    }

    fun dispose() {
        pendingPermissionResult?.success(false)
        pendingPermissionResult = null
        stopCapture(flushTail = false)
        eventSink = null
    }

    override fun onListen(arguments: Any?, events: EventChannel.EventSink?) {
        eventSink = events
    }

    override fun onCancel(arguments: Any?) {
        eventSink = null
    }

    companion object {
        const val CHANNEL_NAME = "botflow.native/audio_record"
        const val EVENTS_CHANNEL_NAME = "botflow.native/audio_record/events"
        private const val DEFAULT_SAMPLE_RATE = 16000
        private const val REQ_RECORD_AUDIO = 41689
        private const val DSP_HPF_CUTOFF_HZ = 80.0
        private const val DSP_LIMIT_THRESH = 0.90f
        private const val DSP_LIMIT_HEADROOM = 0.08f
        private const val STOP_JOIN_TIMEOUT_MS = 180L
    }
}

package dev.botflow.tabletshell.bridges

import android.annotation.SuppressLint
import android.media.AudioFormat
import android.media.AudioRecord
import android.media.MediaRecorder
import android.os.SystemClock
import android.util.Base64
import org.json.JSONObject
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.atomic.AtomicBoolean
import kotlin.math.min
import kotlin.math.sqrt

/**
 * Android tablet native microphone bridge using `AudioRecord`.
 * Streams 16kHz mono `pcm16le` 200ms frames (`3200` samples) + RMS to Svelte UI
 * and deterministically releases hardware resources on `stopCapture()`.
 */
class TabletMicBridge {
  companion object {
    const val SAMPLE_RATE = 16000
    const val FRAME_SAMPLES = 3200 // 200ms @ 16kHz
  }

  private val running = AtomicBoolean(false)
  private var audioRecord: AudioRecord? = null
  private var workerThread: Thread? = null

  @SuppressLint("MissingPermission")
  fun startCapture(onChunk: (JSONObject) -> Unit): String? {
    stopCapture()
    val minBuf = AudioRecord.getMinBufferSize(
      SAMPLE_RATE,
      AudioFormat.CHANNEL_IN_MONO,
      AudioFormat.ENCODING_PCM_16BIT,
    )
    if (minBuf <= 0) return "设备不支持 16kHz 单声道 PCM 录音"

    val record = runCatching {
      AudioRecord(
        MediaRecorder.AudioSource.VOICE_RECOGNITION,
        SAMPLE_RATE,
        AudioFormat.CHANNEL_IN_MONO,
        AudioFormat.ENCODING_PCM_16BIT,
        maxOf(minBuf, FRAME_SAMPLES * 4),
      )
    }.getOrNull() ?: return "麦克风初始化失败，请检查录音权限"

    if (record.state != AudioRecord.STATE_INITIALIZED) {
      record.release()
      return "麦克风句柄未能初始化"
    }

    audioRecord = record
    running.set(true)
    val startedMs = SystemClock.elapsedRealtime()
    record.startRecording()

    workerThread = Thread {
      val shortBuf = ShortArray(FRAME_SAMPLES)
      val byteBuf = ByteArray(FRAME_SAMPLES * 2)
      while (running.get()) {
        var filled = 0
        while (filled < FRAME_SAMPLES && running.get()) {
          val read = record.read(shortBuf, filled, FRAME_SAMPLES - filled)
          if (read <= 0) break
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
      name = "bf-tablet-mic"
      start()
    }
    return null
  }

  fun stopCapture() {
    if (!running.getAndSet(false)) return
    runCatching { audioRecord?.stop() }
    runCatching { workerThread?.join(300) }
    workerThread = null
    runCatching { audioRecord?.release() }
    audioRecord = null
  }
}

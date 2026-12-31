package io.botflow.mobile.shell.bridges

import android.Manifest
import android.content.Context
import android.content.pm.PackageManager
import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioRecord
import android.media.AudioTrack
import android.media.MediaCodec
import android.media.MediaFormat
import android.media.MediaRecorder
import android.os.Handler
import android.os.HandlerThread
import androidx.core.content.ContextCompat
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.ArrayDeque
import java.util.concurrent.atomic.AtomicBoolean

/**
 * Bidirectional Android Opus audio engine for Remote Desk:
 * - Downlink: 48kHz Opus -> [MediaCodec] (`audio/opus`) -> low-latency [AudioTrack]
 *   with a bounded jitter queue on a dedicated [HandlerThread].
 * - Uplink: 48kHz mono [AudioRecord] -> [MediaCodec] (`audio/opus`) -> `af_mob_push_mic_opus`,
 *   strictly gated by [MobileAudioArbitrator] and `RECORD_AUDIO` permission.
 */
class AfarAndroidAudioEngine(
    private val context: Context,
    private val onEncodedMicOpus: (ByteArray, Int) -> Unit,
) {
    private data class OpusPacket(val data: ByteArray, val ptsUs: Long, val channels: Int)

    private val downLock = Any()
    private val downQueue = ArrayDeque<OpusPacket>(MAX_JITTER_PACKETS + 2)
    private val downRunning = AtomicBoolean(false)
    private val upRunning = AtomicBoolean(false)

    @Volatile private var downThread: HandlerThread? = null
    @Volatile private var downHandler: Handler? = null
    @Volatile private var decoder: MediaCodec? = null
    @Volatile private var audioTrack: AudioTrack? = null
    @Volatile private var downChannels = 2

    @Volatile private var upThread: Thread? = null

    fun isDownlinkActive(): Boolean = downRunning.get()
    fun isUplinkActive(): Boolean = upRunning.get()
    fun isAudioActive(): Boolean = downRunning.get() || upRunning.get()

    fun setAudioDirections(down: Boolean, up: Boolean) {
        if (down) startDownlink() else stopDownlink()
        if (up) startUplink() else stopUplink()
    }

    fun startDownlink() {
        if (!downRunning.compareAndSet(false, true)) return
        val t = HandlerThread("bf-afar-aud-dec").apply {
            isDaemon = true
            start()
        }
        val h = Handler(t.looper)
        downThread = t
        downHandler = h
        h.post { initDownlinkOnThread(2) }
    }

    fun feedDownlinkOpus(opusData: ByteArray, channels: Int, captureUs: Long, isPlc: Boolean) {
        if (!downRunning.get() || opusData.isEmpty() || isPlc) return
        val ch = if (channels == 1) 1 else 2
        val pkt = OpusPacket(opusData.copyOf(), captureUs.coerceAtLeast(0L), ch)
        synchronized(downLock) {
            while (downQueue.size >= MAX_JITTER_PACKETS) {
                downQueue.pollFirst()
            }
            downQueue.addLast(pkt)
        }
        downHandler?.post { drainDownlinkOnThread() }
    }

    fun stopDownlink() {
        if (!downRunning.compareAndSet(true, false)) return
        val h = downHandler
        val t = downThread
        downHandler = null
        downThread = null
        synchronized(downLock) { downQueue.clear() }
        if (h != null) {
            h.post {
                releaseDownlinkOnThread()
                runCatching { t?.quitSafely() }
            }
        } else {
            runCatching { t?.quitSafely() }
        }
    }

    fun startUplink(): Boolean {
        val granted = ContextCompat.checkSelfPermission(
            context,
            Manifest.permission.RECORD_AUDIO,
        ) == PackageManager.PERMISSION_GRANTED
        if (!granted) return false
        if (!upRunning.compareAndSet(false, true)) return true
        val worker = Thread({ runMicUplinkLoop() }, "bf-afar-mic-up").apply { isDaemon = true }
        upThread = worker
        worker.start()
        return true
    }

    fun stopUplink() {
        if (!upRunning.compareAndSet(true, false)) return
        upThread?.interrupt()
        upThread = null
    }

    fun stopAll() {
        stopDownlink()
        stopUplink()
    }

    private fun initDownlinkOnThread(channels: Int) {
        releaseDownlinkOnThread()
        downChannels = channels
        runCatching {
            val dec = MediaCodec.createDecoderByType(MediaFormat.MIMETYPE_AUDIO_OPUS)
            val fmt = MediaFormat.createAudioFormat(MediaFormat.MIMETYPE_AUDIO_OPUS, SAMPLE_RATE_HZ, channels)
            fmt.setByteBuffer("csd-0", ByteBuffer.wrap(buildOpusHeadCsd(channels, SAMPLE_RATE_HZ)))
            fmt.setByteBuffer("csd-1", ByteBuffer.wrap(buildOpusNsCsd(OPUS_PRESKIP_NS)))
            fmt.setByteBuffer("csd-2", ByteBuffer.wrap(buildOpusNsCsd(OPUS_SEEK_PREROLL_NS)))
            dec.configure(fmt, null, null, 0)
            dec.start()

            val chMask = if (channels == 1) AudioFormat.CHANNEL_OUT_MONO else AudioFormat.CHANNEL_OUT_STEREO
            val minBuf = AudioTrack.getMinBufferSize(SAMPLE_RATE_HZ, chMask, AudioFormat.ENCODING_PCM_16BIT)
                .coerceAtLeast(OPUS_FRAME_SAMPLES * channels * 2)
            val trackBuf = maxOf(minBuf, OPUS_FRAME_SAMPLES * channels * 2 * 4)
            val track = AudioTrack.Builder()
                .setAudioAttributes(
                    AudioAttributes.Builder()
                        .setUsage(AudioAttributes.USAGE_MEDIA)
                        .setContentType(AudioAttributes.CONTENT_TYPE_SPEECH)
                        .build(),
                )
                .setAudioFormat(
                    AudioFormat.Builder()
                        .setSampleRate(SAMPLE_RATE_HZ)
                        .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                        .setChannelMask(chMask)
                        .build(),
                )
                .setTransferMode(AudioTrack.MODE_STREAM)
                .setPerformanceMode(AudioTrack.PERFORMANCE_MODE_LOW_LATENCY)
                .setBufferSizeInBytes(trackBuf)
                .build()
            track.play()
            decoder = dec
            audioTrack = track
        }.onFailure {
            releaseDownlinkOnThread()
        }
    }

    private fun drainDownlinkOnThread() {
        if (!downRunning.get()) return
        val info = MediaCodec.BufferInfo()
        while (downRunning.get()) {
            val pkt = synchronized(downLock) { downQueue.pollFirst() } ?: break
            if (decoder == null || pkt.channels != downChannels) {
                initDownlinkOnThread(pkt.channels)
            }
            val dec = decoder ?: continue
            val track = audioTrack ?: continue
            runCatching {
                val inIdx = dec.dequeueInputBuffer(5_000)
                if (inIdx >= 0) {
                    val inBuf = dec.getInputBuffer(inIdx)
                    if (inBuf != null && pkt.data.size <= inBuf.remaining()) {
                        inBuf.clear()
                        inBuf.put(pkt.data)
                        dec.queueInputBuffer(inIdx, 0, pkt.data.size, pkt.ptsUs, 0)
                    } else {
                        dec.queueInputBuffer(inIdx, 0, 0, pkt.ptsUs, 0)
                    }
                }
                var outIdx = dec.dequeueOutputBuffer(info, 2_000)
                while (outIdx >= 0) {
                    val outBuf = dec.getOutputBuffer(outIdx)
                    if (outBuf != null && info.size > 0) {
                        outBuf.position(info.offset)
                        outBuf.limit(info.offset + info.size)
                        val pcm = ByteArray(info.size)
                        outBuf.get(pcm)
                        track.write(pcm, 0, pcm.size, AudioTrack.WRITE_NON_BLOCKING)
                    }
                    dec.releaseOutputBuffer(outIdx, false)
                    outIdx = dec.dequeueOutputBuffer(info, 0)
                }
            }.onFailure {
                releaseDownlinkOnThread()
            }
        }
    }

    private fun releaseDownlinkOnThread() {
        runCatching { audioTrack?.pause() }
        runCatching { audioTrack?.flush() }
        runCatching { audioTrack?.release() }
        audioTrack = null
        runCatching { decoder?.stop() }
        runCatching { decoder?.release() }
        decoder = null
    }

    private fun runMicUplinkLoop() {
        var recorder: AudioRecord? = null
        var encoder: MediaCodec? = null
        try {
            val frameBytes = OPUS_FRAME_SAMPLES * 2
            val minRec = AudioRecord.getMinBufferSize(
                SAMPLE_RATE_HZ,
                AudioFormat.CHANNEL_IN_MONO,
                AudioFormat.ENCODING_PCM_16BIT,
            ).coerceAtLeast(frameBytes * 2)
            recorder = AudioRecord(
                MediaRecorder.AudioSource.VOICE_COMMUNICATION,
                SAMPLE_RATE_HZ,
                AudioFormat.CHANNEL_IN_MONO,
                AudioFormat.ENCODING_PCM_16BIT,
                maxOf(minRec, frameBytes * 4),
            )
            if (recorder.state != AudioRecord.STATE_INITIALIZED) return

            encoder = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_AUDIO_OPUS)
            val fmt = MediaFormat.createAudioFormat(MediaFormat.MIMETYPE_AUDIO_OPUS, SAMPLE_RATE_HZ, 1)
            fmt.setInteger(MediaFormat.KEY_BIT_RATE, MIC_OPUS_BITRATE)
            fmt.setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, frameBytes * 2)
            encoder.configure(fmt, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
            encoder.start()
            recorder.startRecording()

            val pcm = ByteArray(frameBytes)
            val info = MediaCodec.BufferInfo()
            var ptsUs = 0L
            while (upRunning.get() && !Thread.currentThread().isInterrupted) {
                val read = recorder.read(pcm, 0, frameBytes)
                if (read <= 0) continue
                val inIdx = encoder.dequeueInputBuffer(10_000)
                if (inIdx >= 0) {
                    val inBuf = encoder.getInputBuffer(inIdx)
                    if (inBuf != null && read <= inBuf.remaining()) {
                        inBuf.clear()
                        inBuf.put(pcm, 0, read)
                        encoder.queueInputBuffer(inIdx, 0, read, ptsUs, 0)
                        ptsUs += 20_000L
                    } else {
                        encoder.queueInputBuffer(inIdx, 0, 0, ptsUs, 0)
                    }
                }
                var outIdx = encoder.dequeueOutputBuffer(info, 5_000)
                while (outIdx >= 0) {
                    val outBuf = encoder.getOutputBuffer(outIdx)
                    val isConfig = (info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0
                    if (!isConfig && outBuf != null && info.size > 0) {
                        outBuf.position(info.offset)
                        outBuf.limit(info.offset + info.size)
                        val packet = ByteArray(info.size)
                        outBuf.get(packet)
                        onEncodedMicOpus(packet, OPUS_FRAME_SAMPLES)
                    }
                    encoder.releaseOutputBuffer(outIdx, false)
                    outIdx = encoder.dequeueOutputBuffer(info, 0)
                }
            }
        } catch (_: Throwable) {
        } finally {
            upRunning.set(false)
            runCatching { recorder?.stop() }
            runCatching { recorder?.release() }
            runCatching { encoder?.stop() }
            runCatching { encoder?.release() }
        }
    }

    companion object {
        const val SAMPLE_RATE_HZ = 48_000
        const val OPUS_FRAME_SAMPLES = 960 // 20ms @ 48kHz
        const val MIC_OPUS_BITRATE = 48_000
        const val MAX_JITTER_PACKETS = 6
        const val OPUS_PRESKIP_NS = 6_500_000L // 312 samples @ 48kHz
        const val OPUS_SEEK_PREROLL_NS = 80_000_000L

        /**
         * Builds RFC 7845 19-byte `OpusHead` CSD-0 required by Android `MediaCodec` `audio/opus`.
         */
        fun buildOpusHeadCsd(channels: Int, sampleRate: Int = SAMPLE_RATE_HZ): ByteArray {
            val ch = channels.coerceIn(1, 2)
            val buf = ByteBuffer.allocate(19).order(ByteOrder.LITTLE_ENDIAN)
            buf.put("OpusHead".toByteArray(Charsets.US_ASCII))
            buf.put(1.toByte()) // version
            buf.put(ch.toByte()) // channel count
            buf.putShort(312.toShort()) // pre-skip samples
            buf.putInt(sampleRate)
            buf.putShort(0.toShort()) // output gain
            buf.put(0.toByte()) // mapping family 0
            return buf.array()
        }

        fun buildOpusNsCsd(nanos: Long): ByteArray =
            ByteBuffer.allocate(8).order(ByteOrder.LITTLE_ENDIAN).putLong(nanos).array()
    }
}

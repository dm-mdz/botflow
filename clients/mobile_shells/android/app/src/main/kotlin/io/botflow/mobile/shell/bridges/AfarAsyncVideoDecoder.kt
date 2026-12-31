package io.botflow.mobile.shell.bridges

import android.media.MediaCodec
import android.media.MediaFormat
import android.os.Build
import android.os.Handler
import android.os.HandlerThread
import android.os.Looper
import android.util.Log
import android.view.Surface
import java.util.ArrayDeque
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean

/**
 * Dedicated async [MediaCodec] video decoder running on its own [HandlerThread].
 * Guarantees ZERO blocking on `libafar_mobile_core`'s C11 UDP/FEC receive thread,
 * handles [MediaCodec.Callback.onOutputFormatChanged] dynamically, preserves post-config
 * IDR keyframes across async reconfigures, and bounds pending frames under GPU pressure.
 */
class AfarAsyncVideoDecoder(
    private val onOutputSizeChanged: (Int, Int) -> Unit,
    private val onRequestIdr: () -> Unit,
) {
    data class QueuedFrame(
        val data: ByteArray,
        val ptsUs: Long,
        val flags: Int,
        val isKey: Boolean,
    )

    private val lock = Any()
    private val pendingFrames = ArrayDeque<QueuedFrame>(MAX_PENDING_FRAMES + 4)
    private val availableInputIds = ArrayDeque<Int>(8)
    private val released = AtomicBoolean(false)

    @Volatile
    private var thread: HandlerThread? = null

    @Volatile
    private var handler: Handler? = null

    @Volatile
    private var codec: MediaCodec? = null

    @Volatile
    private var configuredMime: String? = null

    @Volatile
    private var configuredSurface: Surface? = null

    @Volatile
    private var targetSurface: Surface? = null

    @Volatile
    private var configuredWidth: Int = 0

    @Volatile
    private var configuredHeight: Int = 0

    @Volatile
    private var configuredCsd: ByteArray? = null

    @Volatile
    private var generation: Long = 0L

    fun isConfiguredOrConfiguringFor(surface: Surface): Boolean =
        !released.get() && targetSurface === surface

    fun configure(
        surface: Surface,
        width: Int,
        height: Int,
        csdAnnexB: ByteArray,
        mime: String = resolveVideoMime(csdAnnexB),
    ) {
        if (released.get() || !surface.isValid) return
        val cfgCopy = csdAnnexB.copyOf()
        val w = width.coerceAtLeast(320)
        val ht = height.coerceAtLeast(240)
        synchronized(lock) {
            if (shouldSkipRedundantConfigure(
                    hasActiveCodec = codec != null,
                    sameSurface = configuredSurface === surface,
                    sameDims = (configuredWidth == w && configuredHeight == ht),
                    sameMime = (configuredMime == mime),
                    existingCsd = configuredCsd,
                    incomingCsd = cfgCopy,
                )
            ) {
                targetSurface = surface
                return
            }
            // Clear only stale pre-configure frames synchronously BEFORE returning so any IDR
            // keyframe delivered immediately after `onVideoConfig` is preserved for the new codec.
            pendingFrames.clear()
            targetSurface = surface
        }
        val h = ensureHandler()
        h.post {
            if (released.get() || !surface.isValid || targetSurface !== surface) return@post
            configureOnDecoderThread(surface, w, ht, cfgCopy, mime)
        }
    }

    fun enqueueFrame(annexB: ByteArray, captureUs: Long, isKey: Boolean) {
        if (released.get() || annexB.isEmpty()) return
        val pkt = QueuedFrame(
            data = annexB,
            ptsUs = captureUs.coerceAtLeast(0L),
            flags = if (isKey) MediaCodec.BUFFER_FLAG_KEY_FRAME else 0,
            isKey = isKey,
        )
        synchronized(lock) {
            if (pendingFrames.size >= MAX_PENDING_FRAMES) {
                val dropped = dropOldestNonKeyLocked()
                if (!dropped && !isKey) return
                if (!dropped) dropOldestNonConfigLocked()
            }
            pendingFrames.addLast(pkt)
        }
        handler?.post { drainInputsOnDecoderThread() }
    }

    fun stopDecoder() {
        targetSurface = null
        val h = handler ?: return
        val looper: Looper? = h.looper
        stopDecoderSync(
            isOnTargetThread = (looper != null && Looper.myLooper() == looper),
            postTask = { task -> h.post(task) },
            releaseAction = { releaseCodecOnDecoderThread(clearPending = true) },
            timeoutMs = STOP_DECODER_TIMEOUT_MS,
        )
    }

    fun release() {
        if (!released.compareAndSet(false, true)) return
        targetSurface = null
        val h = handler
        val t = thread
        handler = null
        thread = null
        if (h != null) {
            h.post {
                releaseCodecOnDecoderThread(clearPending = true)
                runCatching { t?.quitSafely() }
            }
        } else {
            runCatching { t?.quitSafely() }
        }
    }

    private fun ensureHandler(): Handler {
        synchronized(lock) {
            handler?.let { return it }
            val t = HandlerThread("bf-afar-vid-dec").apply {
                isDaemon = true
                start()
            }
            val h = Handler(t.looper)
            thread = t
            handler = h
            return h
        }
    }

    private fun configureOnDecoderThread(
        surface: Surface,
        width: Int,
        height: Int,
        csdAnnexB: ByteArray,
        mime: String,
    ) {
        // Keep `pendingFrames` intact so an IDR keyframe that arrived between `configure()`
        // and this HandlerThread turn is decoded right after the CSD config buffer!
        releaseCodecOnDecoderThread(clearPending = false)
        val myGen = ++generation
        var createdDec: MediaCodec? = null
        runCatching {
            val dec = MediaCodec.createDecoderByType(mime)
            createdDec = dec
            dec.setCallback(
                object : MediaCodec.Callback() {
                    override fun onInputBufferAvailable(mc: MediaCodec, index: Int) {
                        if (myGen != generation || mc !== codec) return
                        synchronized(lock) { availableInputIds.addLast(index) }
                        drainInputsOnDecoderThread()
                    }

                    override fun onOutputBufferAvailable(
                        mc: MediaCodec,
                        index: Int,
                        info: MediaCodec.BufferInfo,
                    ) {
                        if (myGen != generation || mc !== codec) return
                        runCatching { mc.releaseOutputBuffer(index, info.size > 0) }
                    }

                    override fun onError(mc: MediaCodec, e: MediaCodec.CodecException) {
                        if (myGen != generation || mc !== codec) return
                        runCatching { Log.w(TAG, "MediaCodec async error: ${e.diagnosticInfo}") }
                        releaseCodecOnDecoderThread(clearPending = true)
                        targetSurface = null
                        onRequestIdr()
                    }

                    override fun onOutputFormatChanged(mc: MediaCodec, format: MediaFormat) {
                        if (myGen != generation || mc !== codec) return
                        val (fw, fh) = extractDisplaySizeFromFormat(format)
                        if (fw > 0 && fh > 0) {
                            onOutputSizeChanged(fw, fh)
                        }
                    }
                },
                handler,
            )
            val usedLowLatency = configureWithLowLatencyFallback(
                tryLowLatency = Build.VERSION.SDK_INT >= Build.VERSION_CODES.R,
                configureFn = { enableLowLatency ->
                    val fmt = MediaFormat.createVideoFormat(mime, width, height)
                    if (enableLowLatency && Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                        fmt.setInteger(MediaFormat.KEY_LOW_LATENCY, 1)
                    }
                    dec.configure(fmt, surface, null, 0)
                },
            )
            synchronized(lock) {
                availableInputIds.clear()
                prependCodecConfigPreservingFrames(pendingFrames, csdAnnexB)
            }
            // Bind `codec = dec` STRICTLY BEFORE `dec.start()` so any immediate
            // `onInputBufferAvailable` callback passes `mc === codec` with 0 dropped buffers!
            startCodecAfterBinding(
                bindActive = {
                    codec = dec
                    configuredMime = mime
                    configuredSurface = surface
                    configuredWidth = width
                    configuredHeight = height
                    configuredCsd = csdAnnexB
                },
                startCodec = { dec.start() },
            )
            runCatching {
                Log.i(TAG, "Configured $mime ${width}x${height} lowLatency=$usedLowLatency csd=${csdAnnexB.size}B")
            }
        }.onFailure { err ->
            runCatching { Log.w(TAG, "configureOnDecoderThread failed for $mime ${width}x${height}: ${err.message}") }
            val orphan = createdDec
            if (codec == null && orphan != null) {
                runCatching { orphan.release() }
            }
            releaseCodecOnDecoderThread(clearPending = true)
            targetSurface = null
            onRequestIdr()
        }
    }

    private fun drainInputsOnDecoderThread() {
        val dec = codec ?: return
        while (true) {
            val inIdx: Int
            val pkt: QueuedFrame
            synchronized(lock) {
                if (availableInputIds.isEmpty() || pendingFrames.isEmpty()) return
                inIdx = availableInputIds.removeFirst()
                pkt = pendingFrames.removeFirst()
            }
            runCatching {
                val buf = dec.getInputBuffer(inIdx) ?: return@runCatching
                buf.clear()
                if (pkt.data.size <= buf.remaining()) {
                    buf.put(pkt.data)
                    dec.queueInputBuffer(inIdx, 0, pkt.data.size, pkt.ptsUs, pkt.flags)
                } else {
                    dec.queueInputBuffer(inIdx, 0, 0, pkt.ptsUs, 0)
                }
            }.onFailure { err ->
                runCatching { Log.w(TAG, "queueInputBuffer failed: ${err.message}") }
                releaseCodecOnDecoderThread(clearPending = true)
                targetSurface = null
                onRequestIdr()
                return
            }
        }
    }

    private fun dropOldestNonKeyLocked(): Boolean {
        val it = pendingFrames.iterator()
        while (it.hasNext()) {
            val f = it.next()
            if (!f.isKey && (f.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG) == 0) {
                it.remove()
                return true
            }
        }
        return false
    }

    private fun dropOldestNonConfigLocked() {
        val it = pendingFrames.iterator()
        while (it.hasNext()) {
            val f = it.next()
            if ((f.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG) == 0) {
                it.remove()
                return
            }
        }
    }

    private fun releaseCodecOnDecoderThread(clearPending: Boolean) {
        generation++
        synchronized(lock) {
            availableInputIds.clear()
            if (clearPending) {
                pendingFrames.clear()
            }
        }
        val dec = codec
        codec = null
        configuredMime = null
        configuredSurface = null
        configuredWidth = 0
        configuredHeight = 0
        configuredCsd = null
        if (dec != null) {
            runCatching { dec.stop() }
            runCatching { dec.release() }
        }
    }

    companion object {
        private const val TAG = "AfarVideoDec"
        const val MAX_PENDING_FRAMES = 4
        const val STOP_DECODER_TIMEOUT_MS = 150L

        /**
         * Avoids redundant teardown/recreate when the host re-sends identical VPS/SPS/PPS
         * before periodic IDR frames on an already-configured live codec + surface.
         */
        fun shouldSkipRedundantConfigure(
            hasActiveCodec: Boolean,
            sameSurface: Boolean,
            sameDims: Boolean,
            sameMime: Boolean,
            existingCsd: ByteArray?,
            incomingCsd: ByteArray,
        ): Boolean =
            hasActiveCodec && sameSurface && sameDims && sameMime &&
                existingCsd != null && existingCsd.contentEquals(incomingCsd)

        /**
         * Configures with `KEY_LOW_LATENCY=1` when requested, falling back cleanly to standard
         * format if the OEM/Qualcomm codec rejects low-latency mode during `configure()`.
         * Returns `true` when low-latency succeeded, `false` when standard fallback was used.
         */
        fun configureWithLowLatencyFallback(
            tryLowLatency: Boolean,
            configureFn: (Boolean) -> Unit,
        ): Boolean {
            if (!tryLowLatency) {
                configureFn(false)
                return false
            }
            return try {
                configureFn(true)
                true
            } catch (_: Exception) {
                configureFn(false)
                false
            }
        }

        /**
         * Places Annex-B CSD (`BUFFER_FLAG_CODEC_CONFIG`) strictly ahead of any already-queued
         * post-configure IDR/video frames without discarding those keyframes.
         */
        fun prependCodecConfigPreservingFrames(
            pending: ArrayDeque<QueuedFrame>,
            csdAnnexB: ByteArray,
        ) {
            if (csdAnnexB.isEmpty()) return
            while (pending.isNotEmpty() &&
                (pending.peekFirst()?.flags?.and(MediaCodec.BUFFER_FLAG_CODEC_CONFIG) ?: 0) != 0
            ) {
                pending.pollFirst()
            }
            pending.addFirst(
                QueuedFrame(
                    data = csdAnnexB,
                    ptsUs = 0L,
                    flags = MediaCodec.BUFFER_FLAG_CODEC_CONFIG,
                    isKey = true,
                ),
            )
        }

        /**
         * Binds the active decoder reference strictly BEFORE invoking `MediaCodec.start()` so
         * immediate async `onInputBufferAvailable` callbacks never observe a stale/null reference.
         */
        fun startCodecAfterBinding(bindActive: () -> Unit, startCodec: () -> Unit) {
            bindActive()
            startCodec()
        }

        /**
         * Synchronously stops the decoder when already on the decoder thread, or posts to the
         * decoder thread and awaits a bounded [CountDownLatch] (`<= timeoutMs`) strictly when
         * `postTask` accepts the runnable (preventing deadlocks or hangs on dead handlers).
         */
        fun stopDecoderSync(
            isOnTargetThread: Boolean,
            postTask: (Runnable) -> Boolean,
            releaseAction: () -> Unit,
            timeoutMs: Long = STOP_DECODER_TIMEOUT_MS,
        ): Boolean {
            if (isOnTargetThread) {
                releaseAction()
                return true
            }
            val latch = CountDownLatch(1)
            val posted = postTask(
                Runnable {
                    try {
                        releaseAction()
                    } finally {
                        latch.countDown()
                    }
                },
            )
            if (!posted) return false
            return runCatching {
                latch.await(timeoutMs.coerceAtLeast(1L), TimeUnit.MILLISECONDS)
            }.getOrDefault(false)
        }

        fun resolveVideoMime(csdAnnexB: ByteArray?): String {
            if (csdAnnexB == null || csdAnnexB.size < 5) return MediaFormat.MIMETYPE_VIDEO_HEVC
            var i = 0
            while (i + 4 < csdAnnexB.size) {
                val isSc4 = csdAnnexB[i] == 0.toByte() && csdAnnexB[i + 1] == 0.toByte() &&
                    csdAnnexB[i + 2] == 0.toByte() && csdAnnexB[i + 3] == 1.toByte()
                val isSc3 = !isSc4 && csdAnnexB[i] == 0.toByte() &&
                    csdAnnexB[i + 1] == 0.toByte() && csdAnnexB[i + 2] == 1.toByte()
                if (isSc4 || isSc3) {
                    val hdrPos = i + if (isSc4) 4 else 3
                    if (hdrPos < csdAnnexB.size) {
                        val b = csdAnnexB[hdrPos].toInt() and 0xFF
                        val hevcType = (b ushr 1) and 0x3F
                        if (hevcType == 32 || hevcType == 33 || hevcType == 34) {
                            return MediaFormat.MIMETYPE_VIDEO_HEVC
                        }
                        val avcType = b and 0x1F
                        if (avcType == 7 || avcType == 8) {
                            return MediaFormat.MIMETYPE_VIDEO_AVC
                        }
                    }
                    i = hdrPos
                } else {
                    i++
                }
            }
            return MediaFormat.MIMETYPE_VIDEO_HEVC
        }

        fun extractDisplaySizeFromFormat(format: MediaFormat): Pair<Int, Int> {
            val hasCrop = format.containsKey("crop-left") && format.containsKey("crop-right") &&
                format.containsKey("crop-top") && format.containsKey("crop-bottom")
            if (hasCrop) {
                val w = format.getInteger("crop-right") - format.getInteger("crop-left") + 1
                val h = format.getInteger("crop-bottom") - format.getInteger("crop-top") + 1
                if (w > 0 && h > 0) return Pair(w, h)
            }
            val w = if (format.containsKey(MediaFormat.KEY_WIDTH)) format.getInteger(MediaFormat.KEY_WIDTH) else 0
            val h = if (format.containsKey(MediaFormat.KEY_HEIGHT)) format.getInteger(MediaFormat.KEY_HEIGHT) else 0
            return Pair(w.coerceAtLeast(0), h.coerceAtLeast(0))
        }
    }
}

package io.botflow.mobile

import android.media.MediaCodec
import android.media.MediaFormat
import android.os.Build
import android.os.Handler
import android.os.HandlerThread
import android.os.Looper
import android.view.Surface
import io.flutter.plugin.common.MethodCall
import io.flutter.plugin.common.MethodChannel
import io.flutter.view.TextureRegistry
import java.nio.ByteBuffer

/**
 * Hardware-accelerated H.264 (video/avc) MediaCodec decoder bound directly to Flutter
 * TextureRegistry.SurfaceProducer for GPU-to-GPU zero-CPU-copy Texture(textureId) rendering.
 *
 * Channel: `botflow.native/h264_decoder`
 * Methods: `init(width, height, sps, pps)`, `decodeFrame(nalu, ptsUs, seq)`, `flush()`, `release()`
 */
class BfH264DecoderBridge(private val textureRegistry: TextureRegistry) {
    private val mainHandler = Handler(Looper.getMainLooper())
    private val decodeThread = HandlerThread("BfH264Decoder").apply { start() }
    private val decodeHandler = Handler(decodeThread.looper)

    @Volatile
    private var disposed = false

    @Volatile
    private var surfaceProducer: TextureRegistry.SurfaceProducer? = null
    private var outputSurface: Surface? = null
    private var codec: MediaCodec? = null
    private var configuredW = 0
    private var configuredH = 0

    fun handle(call: MethodCall, result: MethodChannel.Result) {
        if (disposed) {
            result.success(null)
            return
        }
        when (call.method) {
            "init" -> {
                val width = (call.argument<Number>("width")?.toInt() ?: 1280).coerceIn(64, 4096)
                val height = (call.argument<Number>("height")?.toInt() ?: 720).coerceIn(64, 4096)
                val sps = call.argument<ByteArray>("sps")
                val pps = call.argument<ByteArray>("pps")
                runCatching {
                    val producer = textureRegistry.createSurfaceProducer()
                    producer.setSize(width, height)
                    val textureId = producer.id()
                    val surface = producer.surface
                    producer.setCallback(
                        object : TextureRegistry.SurfaceProducer.Callback {
                            override fun onSurfaceAvailable() {
                                val newSurface = runCatching { producer.surface }.getOrNull() ?: return
                                decodeHandler.post {
                                    if (surfaceProducer !== producer) return@post
                                    val cur = codec ?: return@post
                                    outputSurface = newSurface
                                    runCatching { cur.setOutputSurface(newSurface) }
                                }
                            }

                            override fun onSurfaceCleanup() {
                                // Handled on next available surface or release.
                            }
                        }
                    )
                    decodeHandler.post {
                        try {
                            openCodecOnWorker(producer, surface, width, height, sps, pps)
                            mainHandler.post { result.success(textureId) }
                        } catch (e: Throwable) {
                            val msg = e.message ?: "MediaCodec init failed"
                            mainHandler.post {
                                runCatching { producer.setCallback(null) }
                                runCatching { producer.release() }
                                result.error("INIT_FAILED", msg, null)
                            }
                        }
                    }
                }.onFailure { e ->
                    result.error("SURFACE_FAILED", e.message ?: "SurfaceProducer creation failed", null)
                }
            }
            "decodeFrame" -> {
                val nalu = call.argument<ByteArray>("nalu")
                val ptsUs = call.argument<Number>("ptsUs")?.toLong() ?: (System.nanoTime() / 1000L)
                if (nalu == null || nalu.isEmpty()) {
                    result.success(false)
                    return
                }
                decodeHandler.post {
                    val ok = decodeOnWorker(nalu, ptsUs)
                    mainHandler.post { result.success(ok) }
                }
            }
            "flush" -> {
                decodeHandler.post {
                    runCatching { codec?.flush() }
                    mainHandler.post { result.success(null) }
                }
            }
            "release" -> {
                decodeHandler.post {
                    closeOnWorker()
                    mainHandler.post { result.success(null) }
                }
            }
            else -> result.notImplemented()
        }
    }

    private fun openCodecOnWorker(
        producer: TextureRegistry.SurfaceProducer,
        surface: Surface,
        width: Int,
        height: Int,
        sps: ByteArray?,
        pps: ByteArray?
    ) {
        closeOnWorker()
        val format = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, width, height)
        format.setInteger(MediaFormat.KEY_PRIORITY, 0)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            format.setInteger(MediaFormat.KEY_LOW_LATENCY, 1)
        }
        if (sps != null && sps.isNotEmpty()) {
            format.setByteBuffer("csd-0", ByteBuffer.wrap(ensureAnnexBPrefix(sps)))
        }
        if (pps != null && pps.isNotEmpty()) {
            format.setByteBuffer("csd-1", ByteBuffer.wrap(ensureAnnexBPrefix(pps)))
        }
        val dec = MediaCodec.createDecoderByType(MediaFormat.MIMETYPE_VIDEO_AVC)
        try {
            dec.configure(format, surface, null, 0)
            dec.start()
        } catch (e: Throwable) {
            runCatching { dec.release() }
            throw e
        }
        surfaceProducer = producer
        outputSurface = surface
        codec = dec
        configuredW = width
        configuredH = height
    }

    private fun ensureAnnexBPrefix(bytes: ByteArray): ByteArray {
        if (bytes.size >= 4 &&
            bytes[0].toInt() == 0 && bytes[1].toInt() == 0 &&
            bytes[2].toInt() == 0 && bytes[3].toInt() == 1
        ) {
            return bytes
        }
        if (bytes.size >= 3 &&
            bytes[0].toInt() == 0 && bytes[1].toInt() == 0 && bytes[2].toInt() == 1
        ) {
            return bytes
        }
        val out = ByteArray(4 + bytes.size)
        out[3] = 1
        System.arraycopy(bytes, 0, out, 4, bytes.size)
        return out
    }

    private fun decodeOnWorker(bytes: ByteArray, ptsUs: Long): Boolean {
        val dec = codec ?: return false
        val producer = surfaceProducer ?: return false
        return try {
            val payload = ensureAnnexBPrefix(bytes)
            val inIdx = dec.dequeueInputBuffer(10_000L)
            if (inIdx < 0) {
                drainOutputs(dec, producer)
                return false
            }
            val inBuf = dec.getInputBuffer(inIdx)
            if (inBuf == null || inBuf.capacity() < payload.size) {
                dec.queueInputBuffer(inIdx, 0, 0, ptsUs, 0)
                return false
            }
            inBuf.clear()
            inBuf.put(payload)
            dec.queueInputBuffer(inIdx, 0, payload.size, ptsUs, 0)
            drainOutputs(dec, producer)
            true
        } catch (_: Throwable) {
            runCatching { dec.flush() }
            false
        }
    }

    private fun drainOutputs(dec: MediaCodec, producer: TextureRegistry.SurfaceProducer) {
        val info = MediaCodec.BufferInfo()
        var rendered = false
        for (i in 0 until 8) {
            val outIdx = dec.dequeueOutputBuffer(info, if (i == 0) 4_000L else 0L)
            when {
                outIdx >= 0 -> {
                    val render = info.size > 0
                    dec.releaseOutputBuffer(outIdx, render)
                    if (render) {
                        rendered = true
                    }
                }
                outIdx == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED -> {
                    val fmt = dec.outputFormat
                    val w = if (fmt.containsKey(MediaFormat.KEY_WIDTH)) fmt.getInteger(MediaFormat.KEY_WIDTH) else configuredW
                    val h = if (fmt.containsKey(MediaFormat.KEY_HEIGHT)) fmt.getInteger(MediaFormat.KEY_HEIGHT) else configuredH
                    if (w > 0 && h > 0 && (w != configuredW || h != configuredH)) {
                        configuredW = w
                        configuredH = h
                        mainHandler.post {
                            if (surfaceProducer === producer) {
                                runCatching { producer.setSize(w, h) }
                            }
                        }
                    }
                }
                else -> break
            }
        }
        if (rendered) {
            mainHandler.post {
                if (surfaceProducer === producer) {
                    runCatching { producer.scheduleFrame() }
                }
            }
        }
    }

    private fun closeOnWorker() {
        val dec = codec
        codec = null
        if (dec != null) {
            runCatching { dec.stop() }
            runCatching { dec.release() }
        }
        outputSurface = null
        val producer = surfaceProducer
        surfaceProducer = null
        if (producer != null) {
            mainHandler.post {
                runCatching { producer.setCallback(null) }
                runCatching { producer.release() }
            }
        }
        configuredW = 0
        configuredH = 0
    }

    fun dispose() {
        if (disposed) return
        disposed = true
        decodeHandler.post {
            closeOnWorker()
            decodeThread.quitSafely()
        }
    }

    companion object {
        const val CHANNEL_NAME = "botflow.native/h264_decoder"
    }
}

package dev.botflow.portable.plugins

import android.media.MediaCodec
import android.media.MediaFormat
import android.os.Build
import android.view.Surface
import io.flutter.embedding.engine.plugins.FlutterPlugin
import io.flutter.plugin.common.MethodCall
import io.flutter.plugin.common.MethodChannel
import io.flutter.view.TextureRegistry
import java.nio.ByteBuffer
import java.util.concurrent.locks.ReentrantLock
import kotlin.concurrent.withLock

/**
 * Native hardware H.264 decoder channel (`botflow.native/h264_decoder`).
 *
 * Uses Android `MediaCodec("video/avc")` rendering directly onto a Flutter
 * `TextureRegistry.SurfaceTextureEntry` with low-latency flags enabled.
 * Any decode failure returns `false` so Dart automatically falls back to JPEG (0x01)
 * after 3 consecutive errors (per 06 §4.4 & `h264_decoder_channel.dart`).
 */
class H264DecoderPlugin : FlutterPlugin, MethodChannel.MethodCallHandler {

    companion object {
        const val CHANNEL_NAME = "botflow.native/h264_decoder"
        private const val METHOD_INIT = "init"
        private const val METHOD_DECODE_FRAME = "decodeFrame"
        private const val METHOD_FLUSH = "flush"
        private const val METHOD_RELEASE = "release"

        private const val MIME_AVC = MediaFormat.MIMETYPE_VIDEO_AVC
        private const val INPUT_TIMEOUT_US = 10_000L
        private const val OUTPUT_TIMEOUT_US = 0L
        private const val MAX_DRAIN_ITERATIONS = 8
    }

    private val lock = ReentrantLock()
    private var channel: MethodChannel? = null
    private var textureRegistry: TextureRegistry? = null

    private var textureEntry: TextureRegistry.SurfaceTextureEntry? = null
    private var surface: Surface? = null
    private var codec: MediaCodec? = null
    private var configuredWidth: Int = 0
    private var configuredHeight: Int = 0
    private var decoderHealthy: Boolean = false

    override fun onAttachedToEngine(binding: FlutterPlugin.FlutterPluginBinding) {
        textureRegistry = binding.textureRegistry
        channel = MethodChannel(binding.binaryMessenger, CHANNEL_NAME).also {
            it.setMethodCallHandler(this)
        }
    }

    override fun onDetachedFromEngine(binding: FlutterPlugin.FlutterPluginBinding) {
        lock.withLock { releaseLocked() }
        channel?.setMethodCallHandler(null)
        channel = null
        textureRegistry = null
    }

    override fun onMethodCall(call: MethodCall, result: MethodChannel.Result) {
        when (call.method) {
            METHOD_INIT -> handleInit(call, result)
            METHOD_DECODE_FRAME -> handleDecodeFrame(call, result)
            METHOD_FLUSH -> handleFlush(result)
            METHOD_RELEASE -> handleRelease(result)
            else -> result.notImplemented()
        }
    }

    private fun handleInit(call: MethodCall, result: MethodChannel.Result) {
        val width = (call.argument<Number>("width"))?.toInt() ?: 0
        val height = (call.argument<Number>("height"))?.toInt() ?: 0
        val sps = call.argument<ByteArray>("sps")
        val pps = call.argument<ByteArray>("pps")

        if (width <= 0 || height <= 0 || sps == null || pps == null) {
            result.success(null)
            return
        }

        val registry = textureRegistry
        if (registry == null) {
            result.success(null)
            return
        }

        lock.withLock {
            releaseLocked()
            try {
                val entry = registry.createSurfaceTexture()
                val surfTex = entry.surfaceTexture()
                surfTex.setDefaultBufferSize(width, height)
                val outSurface = Surface(surfTex)

                val format = MediaFormat.createVideoFormat(MIME_AVC, width, height).apply {
                    if (sps.isNotEmpty()) {
                        setByteBuffer("csd-0", ByteBuffer.wrap(ensureAnnexB(sps)))
                    }
                    if (pps.isNotEmpty()) {
                        setByteBuffer("csd-1", ByteBuffer.wrap(ensureAnnexB(pps)))
                    }
                    setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, maxOf(width * height, 256 * 1024))
                    setInteger(MediaFormat.KEY_PRIORITY, 0) // Realtime priority
                    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                        setInteger(MediaFormat.KEY_LOW_LATENCY, 1)
                    } else {
                        setInteger("low-latency", 1)
                    }
                }

                val dec = MediaCodec.createDecoderByType(MIME_AVC)
                dec.configure(format, outSurface, null, 0)
                dec.start()

                textureEntry = entry
                surface = outSurface
                codec = dec
                configuredWidth = width
                configuredHeight = height
                decoderHealthy = true

                result.success(mapOf("textureId" to entry.id()))
            } catch (_: Exception) {
                releaseLocked()
                // Return null so Dart triggers immediate JPEG fallback.
                result.success(null)
            }
        }
    }

    private fun handleDecodeFrame(call: MethodCall, result: MethodChannel.Result) {
        val nalu = call.argument<ByteArray>("nalu")
        val ptsUs = (call.argument<Number>("ptsUs"))?.toLong() ?: 0L
        // `seq` is forwarded from remote frame header for telemetry/ordering correlation.
        val seq = (call.argument<Number>("seq"))?.toInt() ?: 0

        if (nalu == null || nalu.isEmpty() || seq < 0) {
            result.success(false)
            return
        }

        lock.withLock {
            val dec = codec
            if (dec == null || !decoderHealthy) {
                result.success(false)
                return
            }

            try {
                val payload = ensureAnnexB(nalu)
                val inputIndex = dec.dequeueInputBuffer(INPUT_TIMEOUT_US)
                if (inputIndex < 0) {
                    // Drain any ready outputs and report backpressure failure to caller.
                    drainOutputsLocked(dec)
                    result.success(false)
                    return
                }

                val inputBuf = dec.getInputBuffer(inputIndex)
                if (inputBuf == null || inputBuf.capacity() < payload.size) {
                    dec.queueInputBuffer(inputIndex, 0, 0, ptsUs, 0)
                    result.success(false)
                    return
                }

                inputBuf.clear()
                inputBuf.put(payload)
                dec.queueInputBuffer(inputIndex, 0, payload.size, ptsUs, 0)

                drainOutputsLocked(dec)
                result.success(true)
            } catch (_: MediaCodec.CodecException) {
                decoderHealthy = false
                result.success(false)
            } catch (_: IllegalStateException) {
                decoderHealthy = false
                result.success(false)
            } catch (_: Exception) {
                result.success(false)
            }
        }
    }

    private fun drainOutputsLocked(dec: MediaCodec) {
        val info = MediaCodec.BufferInfo()
        for (i in 0 until MAX_DRAIN_ITERATIONS) {
            val outIndex = dec.dequeueOutputBuffer(info, OUTPUT_TIMEOUT_US)
            when {
                outIndex >= 0 -> {
                    val render = info.size > 0
                    dec.releaseOutputBuffer(outIndex, render)
                }
                outIndex == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED -> {
                    val outFmt = dec.outputFormat
                    val newW = outFmt.getInteger(MediaFormat.KEY_WIDTH)
                    val newH = outFmt.getInteger(MediaFormat.KEY_HEIGHT)
                    if (newW > 0 && newH > 0 && (newW != configuredWidth || newH != configuredHeight)) {
                        configuredWidth = newW
                        configuredHeight = newH
                        textureEntry?.surfaceTexture()?.setDefaultBufferSize(newW, newH)
                    }
                }
                else -> break
            }
        }
    }

    private fun handleFlush(result: MethodChannel.Result) {
        lock.withLock {
            try {
                codec?.flush()
                decoderHealthy = codec != null
            } catch (_: Exception) {
                decoderHealthy = false
            }
        }
        result.success(null)
    }

    private fun handleRelease(result: MethodChannel.Result) {
        lock.withLock { releaseLocked() }
        result.success(null)
    }

    private fun releaseLocked() {
        decoderHealthy = false
        try {
            codec?.stop()
        } catch (_: Exception) {
            // Ignore stop errors if codec is already in error/uninitialized state.
        }
        try {
            codec?.release()
        } catch (_: Exception) {
            // Ignore release errors.
        }
        codec = null

        try {
            surface?.release()
        } catch (_: Exception) {
            // Ignore surface release errors.
        }
        surface = null

        try {
            textureEntry?.release()
        } catch (_: Exception) {
            // Ignore texture release errors.
        }
        textureEntry = null
        configuredWidth = 0
        configuredHeight = 0
    }

    private fun ensureAnnexB(data: ByteArray): ByteArray {
        val has4ByteStartCode = data.size >= 4 &&
            data[0] == 0.toByte() &&
            data[1] == 0.toByte() &&
            data[2] == 0.toByte() &&
            data[3] == 1.toByte()
        val has3ByteStartCode = data.size >= 3 &&
            data[0] == 0.toByte() &&
            data[1] == 0.toByte() &&
            data[2] == 1.toByte()

        if (has4ByteStartCode || has3ByteStartCode) {
            return data
        }
        val prefixed = ByteArray(data.size + 4)
        prefixed[0] = 0
        prefixed[1] = 0
        prefixed[2] = 0
        prefixed[3] = 1
        System.arraycopy(data, 0, prefixed, 4, data.size)
        return prefixed
    }
}

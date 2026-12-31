package io.botflow.mobile.shell

import io.botflow.mobile.shell.bridges.AfarAsyncVideoDecoder
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger

/**
 * JVM unit tests for [AfarAsyncVideoDecoder.stopDecoder] bounded CountDownLatch synchronization
 * (QA R2 P2 / BR-W3-02): verifies direct same-thread release, off-thread barrier completion,
 * <=150ms bounded timeout on stalled thread, and safe no-op on null/dead handler.
 */
class AfarAsyncVideoDecoderTest {

    @Test
    fun directReleaseOnDecoderThreadRunsImmediatelyWithoutPosting() {
        val posted = AtomicInteger(0)
        val released = AtomicInteger(0)

        val ok = AfarAsyncVideoDecoder.stopDecoderSync(
            isOnTargetThread = true,
            postTask = {
                posted.incrementAndGet()
                true
            },
            releaseAction = { released.incrementAndGet() },
        )

        assertTrue("Direct same-thread stop must return true", ok)
        assertEquals("Same-thread stop must not post back to handler", 0, posted.get())
        assertEquals("Same-thread stop must invoke releaseAction exactly once", 1, released.get())
    }

    @Test
    fun offThreadStopWaitsUntilDecoderReleaseCompletesBeforeReturning() {
        val worker = Executors.newSingleThreadExecutor()
        val released = AtomicBoolean(false)
        try {
            val ok = AfarAsyncVideoDecoder.stopDecoderSync(
                isOnTargetThread = false,
                postTask = { task ->
                    worker.execute {
                        Thread.sleep(20L)
                        task.run()
                    }
                    true
                },
                releaseAction = { released.set(true) },
                timeoutMs = AfarAsyncVideoDecoder.STOP_DECODER_TIMEOUT_MS,
            )

            assertTrue("Off-thread stop must complete within 150ms bound", ok)
            assertTrue("MediaCodec release must finish before stopDecoderSync returns", released.get())
        } finally {
            worker.shutdownNow()
        }
    }

    @Test
    fun stalledDecoderThreadRespectsBounded150msTimeout() {
        assertEquals(150L, AfarAsyncVideoDecoder.STOP_DECODER_TIMEOUT_MS)
        val startNs = System.nanoTime()

        val ok = AfarAsyncVideoDecoder.stopDecoderSync(
            isOnTargetThread = false,
            postTask = { true }, // accepted but stalled / never runs
            releaseAction = {},
            timeoutMs = AfarAsyncVideoDecoder.STOP_DECODER_TIMEOUT_MS,
        )

        val elapsedMs = (System.nanoTime() - startNs) / 1_000_000L
        assertFalse("Stalled decoder thread must time out and return false", ok)
        assertTrue("Bounded wait must be >= 120ms, was ${elapsedMs}ms", elapsedMs >= 120L)
        assertTrue("Bounded wait must not hang indefinitely, was ${elapsedMs}ms", elapsedMs < 1_000L)
    }

    @Test
    fun deadOrNullHandlerReturnsImmediatelyWithoutBlocking() {
        val startNs = System.nanoTime()
        val released = AtomicBoolean(false)

        val ok = AfarAsyncVideoDecoder.stopDecoderSync(
            isOnTargetThread = false,
            postTask = { false }, // dead HandlerThread rejects post
            releaseAction = { released.set(true) },
            timeoutMs = AfarAsyncVideoDecoder.STOP_DECODER_TIMEOUT_MS,
        )

        val elapsedMs = (System.nanoTime() - startNs) / 1_000_000L
        assertFalse("Dead handler post=false must return false", ok)
        assertFalse(released.get())
        assertTrue("Dead handler must return immediately (<50ms), was ${elapsedMs}ms", elapsedMs < 50L)

        // Real decoder instance with null handler (unconfigured) and after release() is safe
        val decoder = AfarAsyncVideoDecoder(onOutputSizeChanged = { _, _ -> }, onRequestIdr = {})
        decoder.stopDecoder()
        decoder.release()
        decoder.stopDecoder()
    }

    @Test
    fun bf1140BindsCodecBeforeStartPreservesPostConfigIdrAndFallsBackFromLowLatency() {
        // 1. Active codec reference MUST be bound strictly BEFORE MediaCodec.start()
        val sequence = mutableListOf<String>()
        AfarAsyncVideoDecoder.startCodecAfterBinding(
            bindActive = { sequence.add("bind_codec") },
            startCodec = { sequence.add("start_codec") },
        )
        assertEquals(listOf("bind_codec", "start_codec"), sequence)

        // 2. Post-configure IDR keyframe queued before HandlerThread configure runs MUST NOT be wiped
        val pending = java.util.ArrayDeque<AfarAsyncVideoDecoder.QueuedFrame>()
        val idrBytes = byteArrayOf(0, 0, 0, 1, 0x26, 0x01, 0x11, 0x22)
        val csdBytes = byteArrayOf(0, 0, 0, 1, 0x40, 0x01, 0x0C)
        pending.addLast(
            AfarAsyncVideoDecoder.QueuedFrame(
                data = idrBytes,
                ptsUs = 12_345L,
                flags = android.media.MediaCodec.BUFFER_FLAG_KEY_FRAME,
                isKey = true,
            ),
        )
        AfarAsyncVideoDecoder.prependCodecConfigPreservingFrames(pending, csdBytes)
        assertEquals("CSD must be prepended ahead of queued IDR without dropping IDR", 2, pending.size)
        val first = pending.removeFirst()
        val second = pending.removeFirst()
        assertEquals(android.media.MediaCodec.BUFFER_FLAG_CODEC_CONFIG, first.flags)
        assertTrue(first.data.contentEquals(csdBytes))
        assertEquals(android.media.MediaCodec.BUFFER_FLAG_KEY_FRAME, second.flags)
        assertTrue(second.data.contentEquals(idrBytes))

        // 3. KEY_LOW_LATENCY fallback retries cleanly without low-latency when OEM codec throws
        val attempts = mutableListOf<Boolean>()
        val usedLowLatency = AfarAsyncVideoDecoder.configureWithLowLatencyFallback(
            tryLowLatency = true,
            configureFn = { lowLat ->
                attempts.add(lowLat)
                if (lowLat) throw IllegalArgumentException("KEY_LOW_LATENCY unsupported on OEM codec")
            },
        )
        assertFalse("Should report fallback when low-latency threw", usedLowLatency)
        assertEquals(listOf(true, false), attempts)

        val directOk = AfarAsyncVideoDecoder.configureWithLowLatencyFallback(
            tryLowLatency = true,
            configureFn = {},
        )
        assertTrue("Should report true when low-latency succeeded", directOk)

        // 4. Identical periodic onVideoConfig skips redundant teardown; any change reconfigures
        assertTrue(
            AfarAsyncVideoDecoder.shouldSkipRedundantConfigure(
                hasActiveCodec = true,
                sameSurface = true,
                sameDims = true,
                sameMime = true,
                existingCsd = csdBytes,
                incomingCsd = csdBytes.copyOf(),
            ),
        )
        assertFalse(
            AfarAsyncVideoDecoder.shouldSkipRedundantConfigure(
                hasActiveCodec = true,
                sameSurface = false, // Stage-1 -> Stage-2 surface switch MUST reconfigure
                sameDims = true,
                sameMime = true,
                existingCsd = csdBytes,
                incomingCsd = csdBytes.copyOf(),
            ),
        )
        assertFalse(
            AfarAsyncVideoDecoder.shouldSkipRedundantConfigure(
                hasActiveCodec = false,
                sameSurface = true,
                sameDims = true,
                sameMime = true,
                existingCsd = csdBytes,
                incomingCsd = csdBytes.copyOf(),
            ),
        )
    }
}

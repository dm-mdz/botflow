package io.botflow.mobile.shell

import android.speech.SpeechRecognizer
import io.botflow.mobile.shell.bridges.AndroidSpeechBridge
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class AndroidSpeechBridgeTest {
    @Test
    fun probeReportsSupportedWhenOnDeviceOrServiceAvailable() {
        val onDevice = AndroidSpeechBridge.evaluateProbe(
            onDeviceAvailable = true,
            recognitionAvailable = true,
            serviceCount = 1,
        )
        assertTrue(onDevice.supported)
        assertEquals("android_speech_recognizer", onDevice.engine)
        assertTrue(onDevice.supportsStreamingPartial)
        assertTrue(onDevice.supportsOffline)
        assertNull(onDevice.reason)

        val serviceOnly = AndroidSpeechBridge.evaluateProbe(
            onDeviceAvailable = false,
            recognitionAvailable = true,
            serviceCount = 1,
        )
        assertTrue(serviceOnly.supported)
        assertFalse(serviceOnly.supportsOffline)
    }

    @Test
    fun probeFallsBackCleanlyWhenNoRecognitionServicePresent() {
        val missing = AndroidSpeechBridge.evaluateProbe(
            onDeviceAvailable = false,
            recognitionAvailable = false,
            serviceCount = 0,
        )
        assertFalse(missing.supported)
        assertEquals("none", missing.engine)
        assertFalse(missing.supportsStreamingPartial)
        assertEquals("NO_RECOGNITION_SERVICE", missing.reason)

        val hidden = AndroidSpeechBridge.evaluateProbe(
            onDeviceAvailable = false,
            recognitionAvailable = true,
            serviceCount = 0,
        )
        assertFalse(hidden.supported)
        assertEquals("NO_RECOGNITION_SERVICE", hidden.reason)
    }

    @Test
    fun errorMappingTriggersFallbackExceptPermissionDenied() {
        val noMatch = AndroidSpeechBridge.mapErrorCode(SpeechRecognizer.ERROR_NO_MATCH)
        assertEquals("EMPTY", noMatch.errorCode)
        assertTrue(noMatch.fallbackSuggested)

        val busy = AndroidSpeechBridge.mapErrorCode(SpeechRecognizer.ERROR_RECOGNIZER_BUSY)
        assertEquals("BUSY", busy.errorCode)
        assertTrue(busy.fallbackSuggested)

        val net = AndroidSpeechBridge.mapErrorCode(SpeechRecognizer.ERROR_NETWORK)
        assertEquals("NETWORK", net.errorCode)
        assertTrue(net.fallbackSuggested)

        val perm = AndroidSpeechBridge.mapErrorCode(SpeechRecognizer.ERROR_INSUFFICIENT_PERMISSIONS)
        assertEquals("PERMISSION_DENIED", perm.errorCode)
        assertFalse(perm.fallbackSuggested)
    }

    @Test
    fun rmsNormalizationAndEventSerializationMatchNativeAsrContract() {
        assertEquals(0.0, AndroidSpeechBridge.normalizeRmsDb(-5.0f), 1e-6)
        assertEquals(1.0, AndroidSpeechBridge.normalizeRmsDb(20.0f), 1e-6)
        assertEquals(0.0, AndroidSpeechBridge.normalizeRmsDb(Float.NaN), 1e-6)
        assertTrue(AndroidSpeechBridge.normalizeRmsDb(4.0f) in 0.4..0.6)

        val partial = AndroidSpeechBridge.buildEventPayload(
            sessionId = "s1",
            kind = "partial",
            seq = 2,
            utteranceId = "u1",
            text = "你好世界",
        )
        assertEquals("s1", partial.getString("sessionId"))
        assertEquals("partial", partial.getString("kind"))
        assertEquals(2, partial.getInt("seq"))
        assertEquals("u1", partial.getString("utteranceId"))
        assertEquals("你好世界", partial.getString("text"))

        val err = AndroidSpeechBridge.buildEventPayload(
            sessionId = "s1",
            kind = "error",
            seq = 3,
            errorCode = "BUSY",
            errorMessage = "android_asr_err_8",
            fallbackSuggested = true,
        )
        assertEquals("BUSY", err.getString("errorCode"))
        assertTrue(err.getBoolean("fallbackSuggested"))
    }

    @Test
    fun bf1102OriginOsCircuitBreakerDisablesBrokenStubRecognizerAndSuggestsFallback() {
        // Broken OriginOS / no-GMS recognizer errors must trip the session circuit breaker.
        assertTrue(AndroidSpeechBridge.shouldDisableEngineForError(SpeechRecognizer.ERROR_CLIENT, readyForSpeechSeen = false))
        assertTrue(AndroidSpeechBridge.shouldDisableEngineForError(SpeechRecognizer.ERROR_SERVER, readyForSpeechSeen = false))
        assertTrue(AndroidSpeechBridge.shouldDisableEngineForError(SpeechRecognizer.ERROR_SERVER_DISCONNECTED, readyForSpeechSeen = false))
        assertTrue(AndroidSpeechBridge.shouldDisableEngineForError(SpeechRecognizer.ERROR_CANNOT_CHECK_SUPPORT, readyForSpeechSeen = false))
        assertTrue(AndroidSpeechBridge.shouldDisableEngineForError(SpeechRecognizer.ERROR_LANGUAGE_NOT_SUPPORTED, readyForSpeechSeen = false))
        assertTrue(AndroidSpeechBridge.shouldDisableEngineForError(SpeechRecognizer.ERROR_LANGUAGE_UNAVAILABLE, readyForSpeechSeen = false))
        // Pre-ready NO_MATCH / SPEECH_TIMEOUT means recognizer never even opened audio -> stub/broken engine.
        assertTrue(AndroidSpeechBridge.shouldDisableEngineForError(SpeechRecognizer.ERROR_NO_MATCH, readyForSpeechSeen = false))
        assertTrue(AndroidSpeechBridge.shouldDisableEngineForError(SpeechRecognizer.ERROR_SPEECH_TIMEOUT, readyForSpeechSeen = false))
        // Post-ready silence or permission denial must NOT permanently disable a healthy recognizer.
        assertFalse(AndroidSpeechBridge.shouldDisableEngineForError(SpeechRecognizer.ERROR_NO_MATCH, readyForSpeechSeen = true))
        assertFalse(AndroidSpeechBridge.shouldDisableEngineForError(SpeechRecognizer.ERROR_SPEECH_TIMEOUT, readyForSpeechSeen = true))
        assertFalse(AndroidSpeechBridge.shouldDisableEngineForError(SpeechRecognizer.ERROR_INSUFFICIENT_PERMISSIONS, readyForSpeechSeen = false))

        // Once runtimeDisabledReason is latched, probe must immediately return unsupported even if OS flags lied.
        val latched = AndroidSpeechBridge.evaluateProbe(
            onDeviceAvailable = true,
            recognitionAvailable = true,
            serviceCount = 2,
            runtimeDisabledReason = "ENGINE_FAILED_5",
        )
        assertFalse(latched.supported)
        assertEquals("none", latched.engine)
        assertFalse(latched.supportsOffline)
        assertEquals("ENGINE_FAILED_5", latched.reason)

        // Pre-ready NO_MATCH maps to UNAVAILABLE (not EMPTY) with fallbackSuggested=true so UI silently switches to PCM.
        val preReadyNoMatch = AndroidSpeechBridge.mapErrorCode(
            SpeechRecognizer.ERROR_NO_MATCH,
            readyForSpeechSeen = false,
        )
        assertEquals("UNAVAILABLE", preReadyNoMatch.errorCode)
        assertTrue(preReadyNoMatch.fallbackSuggested)

        val postReadyNoMatch = AndroidSpeechBridge.mapErrorCode(
            SpeechRecognizer.ERROR_NO_MATCH,
            readyForSpeechSeen = true,
        )
        assertEquals("EMPTY", postReadyNoMatch.errorCode)
        assertTrue(postReadyNoMatch.fallbackSuggested)

        val disabledEvt = AndroidSpeechBridge.buildEventPayload(
            sessionId = "s2",
            kind = "error",
            seq = 1,
            errorCode = "UNAVAILABLE",
            errorMessage = "android_asr_err_5",
            fallbackSuggested = true,
            engineDisabled = true,
        )
        assertTrue(disabledEvt.getBoolean("engineDisabled"))
        assertTrue(disabledEvt.getBoolean("fallbackSuggested"))
    }

    @Test
    fun bf1102R2GenerationGuardedVoiceAsrReleaseQueuedPermissionAndSafeStartRecording() {
        // R1230-034031 P1-3: Session #1 teardown must NEVER release session #2's VOICE_ASR lock
        assertTrue(AndroidSpeechBridge.shouldReleaseForSessionGen(sessionGen = 1L, currentGen = 1L))
        assertTrue(AndroidSpeechBridge.shouldReleaseForSessionGen(sessionGen = 42L, currentGen = 42L))
        assertFalse(AndroidSpeechBridge.shouldReleaseForSessionGen(sessionGen = 1L, currentGen = 2L))
        assertFalse(AndroidSpeechBridge.shouldReleaseForSessionGen(sessionGen = 0L, currentGen = 0L))
        assertFalse(AndroidSpeechBridge.shouldReleaseForSessionGen(sessionGen = -1L, currentGen = -1L))

        fun resolveAppFile(rel: String): java.io.File {
            val direct = java.io.File(rel)
            if (direct.isFile) return direct
            val nested = java.io.File("app/$rel")
            if (nested.isFile) return nested
            throw AssertionError("Missing Android shell file: $rel")
        }

        // R1230-034031 P1-2: MainActivity queues overlapping RECORD_AUDIO requests, wraps launch() in runCatching,
        // cancels speechBridge in onStopVoiceAsr, and guards VOICE_ASR release with voiceAsrLockGen.
        val mainSrc = resolveAppFile("src/main/kotlin/io/botflow/mobile/shell/MainActivity.kt").readText()
        assertTrue(mainSrc.contains("private val pendingAudioPermQueue = ArrayDeque<PendingAudioPermRequest>()"))
        assertTrue(mainSrc.contains("runCatching { micPermLauncher.launch(Manifest.permission.RECORD_AUDIO) }"))
        assertTrue(mainSrc.contains("speechBridge.cancel()"))
        assertTrue(mainSrc.contains("voiceAsrLockGen.incrementAndGet()"))

        // R1230-034031 P1-3: AndroidMicBridge wraps startRecording() in runCatching and stops FGS + invokes onError on read < 0.
        val micSrc = resolveAppFile("src/main/kotlin/io/botflow/mobile/shell/bridges/AndroidMicBridge.kt").readText()
        assertTrue(micSrc.contains("runCatching { record.startRecording() }"))
        assertTrue(micSrc.contains("BfMicForegroundService.stop(appContext)"))
        assertTrue(micSrc.contains("onError?.invoke(\"AudioRecord read failed (code=\$read)\")"))
    }
}

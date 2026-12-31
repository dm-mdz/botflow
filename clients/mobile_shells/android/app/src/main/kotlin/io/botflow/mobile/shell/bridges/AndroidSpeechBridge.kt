package io.botflow.mobile.shell.bridges

import android.content.Context
import android.content.Intent
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.speech.RecognitionListener
import android.speech.RecognitionService
import android.speech.RecognizerIntent
import android.speech.SpeechRecognizer
import org.json.JSONObject
import java.util.concurrent.atomic.AtomicLong

/**
 * Android / vivo OriginOS runtime-probed native streaming ASR bridge (`T4-ISS-14`, `BF-1102`):
 * - Probes `SpeechRecognizer` availability + `RecognitionService` (`<queries>` in manifest).
 * - Maintains a session-scoped circuit breaker (`runtimeDisabledReason`) so broken no-GMS /
 *   OriginOS stub recognizers fail fast ONCE and silently fall back to `botflow-core` `mic.start`
 *   PCM/Whisper ASR with ZERO repeated flashing/dialogs on subsequent taps.
 * - Releases `MobileAudioArbitrator` ownership via `onFinished` ONLY when an active ASR session
 *   ends, preventing late `asr.cancel` calls from clobbering a newly started `mic.start` session.
 */
class AndroidSpeechBridge(private val appContext: Context) {
    companion object {
        const val ERROR_SERVER_DISCONNECTED = 11
        const val ERROR_LANGUAGE_NOT_SUPPORTED = 12
        const val ERROR_LANGUAGE_UNAVAILABLE = 13
        const val ERROR_CANNOT_CHECK_SUPPORT = 14
        const val ERROR_TOO_MANY_REQUESTS = 15

        data class ProbeDecision(
            val supported: Boolean,
            val engine: String,
            val supportsStreamingPartial: Boolean,
            val supportsOffline: Boolean,
            val reason: String?,
        )
        data class ErrorMapping(val errorCode: String, val fallbackSuggested: Boolean)

        fun shouldReleaseForSessionGen(sessionGen: Long, currentGen: Long): Boolean =
            sessionGen > 0L && sessionGen == currentGen

        fun evaluateProbe(
            onDeviceAvailable: Boolean,
            recognitionAvailable: Boolean,
            serviceCount: Int,
            runtimeDisabledReason: String? = null,
        ): ProbeDecision {
            val disabled = runtimeDisabledReason?.trim().orEmpty()
            if (disabled.isNotEmpty()) {
                return ProbeDecision(false, "none", false, false, disabled)
            }
            val usable = onDeviceAvailable || (recognitionAvailable && serviceCount > 0)
            if (!usable) {
                return ProbeDecision(
                    false,
                    "none",
                    false,
                    false,
                    if (serviceCount <= 0) "NO_RECOGNITION_SERVICE" else "UNAVAILABLE",
                )
            }
            return ProbeDecision(true, "android_speech_recognizer", true, onDeviceAvailable, null)
        }

        /**
         * Distinguishes broken OEM/no-GMS recognizer engine failures (latch session circuit breaker)
         * from normal user silence after `onReadyForSpeech` or permission denial.
         */
        fun shouldDisableEngineForError(androidError: Int, readyForSpeechSeen: Boolean): Boolean =
            when (androidError) {
                SpeechRecognizer.ERROR_INSUFFICIENT_PERMISSIONS -> false
                SpeechRecognizer.ERROR_NO_MATCH,
                SpeechRecognizer.ERROR_SPEECH_TIMEOUT,
                SpeechRecognizer.ERROR_RECOGNIZER_BUSY,
                -> !readyForSpeechSeen
                else -> true
            }

        fun mapErrorCode(androidError: Int, readyForSpeechSeen: Boolean = true): ErrorMapping =
            when (androidError) {
                SpeechRecognizer.ERROR_INSUFFICIENT_PERMISSIONS -> ErrorMapping("PERMISSION_DENIED", false)
                SpeechRecognizer.ERROR_NO_MATCH,
                SpeechRecognizer.ERROR_SPEECH_TIMEOUT,
                -> if (readyForSpeechSeen) ErrorMapping("EMPTY", true) else ErrorMapping("UNAVAILABLE", true)
                SpeechRecognizer.ERROR_RECOGNIZER_BUSY -> ErrorMapping("BUSY", true)
                SpeechRecognizer.ERROR_NETWORK,
                SpeechRecognizer.ERROR_NETWORK_TIMEOUT,
                -> ErrorMapping("NETWORK", true)
                else -> ErrorMapping("UNAVAILABLE", true)
            }

        fun normalizeRmsDb(rmsDb: Float): Double =
            if (!rmsDb.isFinite()) 0.0 else ((rmsDb + 2.0f) / 12.0f).coerceIn(0.0f, 1.0f).toDouble()

        fun buildEventPayload(
            sessionId: String,
            kind: String,
            seq: Int,
            utteranceId: String? = null,
            text: String? = null,
            level: Double? = null,
            speechActive: Boolean? = null,
            errorCode: String? = null,
            errorMessage: String? = null,
            fallbackSuggested: Boolean? = null,
            engineDisabled: Boolean? = null,
        ): JSONObject = JSONObject().apply {
            put("sessionId", sessionId); put("kind", kind); put("seq", seq)
            if (utteranceId != null) put("utteranceId", utteranceId)
            if (text != null) put("text", text)
            if (level != null) put("level", level)
            if (speechActive != null) put("speechActive", speechActive)
            if (errorCode != null) put("errorCode", errorCode)
            if (errorMessage != null) put("errorMessage", errorMessage)
            if (fallbackSuggested != null) put("fallbackSuggested", fallbackSuggested)
            if (engineDisabled != null) put("engineDisabled", engineDisabled)
        }
    }

    private val mainHandler = Handler(Looper.getMainLooper())
    private val sessionGen = AtomicLong(0L)
    private var activeSessionGen = 0L
    private var recognizer: SpeechRecognizer? = null
    private var activeSessionId = ""
    private var seqCounter = 0
    private var utteranceCounter = 1
    private var ended = false
    private var readyForSpeechSeen = false
    private var eventCb: ((JSONObject) -> Unit)? = null
    private var finishedCb: (() -> Unit)? = null

    @Volatile
    private var runtimeDisabledReason: String? = null

    fun probe(): JSONObject {
        val disabled = runtimeDisabledReason
        if (!disabled.isNullOrBlank()) {
            val d = evaluateProbe(false, false, 0, disabled)
            return JSONObject().put("ok", true).put("supported", d.supported).put("engine", d.engine)
                .put("platform", "android").put("supportsStreamingPartial", d.supportsStreamingPartial)
                .put("supportsOffline", d.supportsOffline).put("reason", d.reason)
        }
        val onDevice = Build.VERSION.SDK_INT >= Build.VERSION_CODES.S &&
            runCatching { SpeechRecognizer.isOnDeviceRecognitionAvailable(appContext) }.getOrDefault(false)
        val recogAvail = runCatching { SpeechRecognizer.isRecognitionAvailable(appContext) }.getOrDefault(false)
        val svcCount = runCatching {
            appContext.packageManager.queryIntentServices(Intent(RecognitionService.SERVICE_INTERFACE), 0).size
        }.getOrDefault(0)
        val d = evaluateProbe(onDevice, recogAvail, svcCount, null)
        return JSONObject().put("ok", true).put("supported", d.supported).put("engine", d.engine)
            .put("platform", "android").put("supportsStreamingPartial", d.supportsStreamingPartial)
            .put("supportsOffline", d.supportsOffline).apply { if (d.reason != null) put("reason", d.reason) }
    }

    fun start(
        params: JSONObject,
        onEvent: (JSONObject) -> Unit,
        onFinished: () -> Unit = {},
        onResult: (JSONObject) -> Unit,
    ) {
        val myGen = sessionGen.incrementAndGet()
        mainHandler.post {
            // Re-entrant supersede guard: never let prior session teardown release the newer session's VOICE_ASR lock.
            cancelInternal(emitEnd = false, invokeFinished = false)
            if (!shouldReleaseForSessionGen(myGen, sessionGen.get())) {
                onResult(
                    JSONObject().put("ok", false).put("code", "BUSY")
                        .put("fallbackSuggested", false)
                        .put("error", "ASR_SUPERSEDED"),
                )
                return@post
            }
            val probeJson = probe()
            if (!probeJson.optBoolean("supported", false)) {
                if (shouldReleaseForSessionGen(myGen, sessionGen.get())) {
                    runCatching { onFinished() }
                }
                onResult(
                    JSONObject().put("ok", false).put("code", "UNAVAILABLE")
                        .put("fallbackSuggested", true)
                        .put("error", probeJson.optString("reason", "NO_RECOGNITION_SERVICE")),
                )
                return@post
            }
            val sid = params.optString("sessionId", "").trim().ifEmpty { "android_${System.currentTimeMillis()}" }
            val locale = params.optString("locale", params.optString("language", "zh-CN")).trim().ifEmpty { "zh-CN" }
            val preferOnDevice = Build.VERSION.SDK_INT >= Build.VERSION_CODES.S && probeJson.optBoolean("supportsOffline", false)
            var usedOnDevice = false
            var sr: SpeechRecognizer? = null
            if (preferOnDevice && Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                sr = runCatching { SpeechRecognizer.createOnDeviceSpeechRecognizer(appContext) }.getOrNull()
                if (sr != null) usedOnDevice = true
            }
            if (sr == null) {
                sr = runCatching { SpeechRecognizer.createSpeechRecognizer(appContext) }.getOrNull()
            }
            if (sr == null) {
                runtimeDisabledReason = "SPEECH_RECOGNIZER_INIT_FAILED"
                if (shouldReleaseForSessionGen(myGen, sessionGen.get())) {
                    runCatching { onFinished() }
                }
                onResult(
                    JSONObject().put("ok", false).put("code", "UNAVAILABLE")
                        .put("fallbackSuggested", true)
                        .put("error", "SPEECH_RECOGNIZER_INIT_FAILED"),
                )
                return@post
            }
            activeSessionGen = myGen
            activeSessionId = sid
            seqCounter = 0
            utteranceCounter = 1
            ended = false
            readyForSpeechSeen = false
            eventCb = onEvent
            finishedCb = onFinished
            recognizer = sr
            sr.setRecognitionListener(object : RecognitionListener {
                override fun onReadyForSpeech(p: Bundle?) {
                    if (myGen != activeSessionGen) return
                    readyForSpeechSeen = true
                }
                override fun onBeginningOfSpeech() {
                    if (myGen != activeSessionGen) return
                    readyForSpeechSeen = true
                }
                override fun onBufferReceived(buf: ByteArray?) {}
                override fun onEndOfSpeech() {}
                override fun onEvent(eventType: Int, p: Bundle?) {}
                override fun onRmsChanged(rmsdB: Float) {
                    if (myGen != activeSessionGen) return
                    val lv = normalizeRmsDb(rmsdB)
                    emit(buildEventPayload(sid, "level", ++seqCounter, level = lv, speechActive = lv >= 0.08))
                }
                override fun onPartialResults(partialResults: Bundle?) {
                    if (myGen != activeSessionGen) return
                    val text = partialResults?.getStringArrayList(SpeechRecognizer.RESULTS_RECOGNITION)?.firstOrNull().orEmpty()
                    if (text.isNotEmpty()) {
                        readyForSpeechSeen = true
                        emit(buildEventPayload(sid, "partial", ++seqCounter, utteranceId = "u$utteranceCounter", text = text))
                    }
                }
                override fun onResults(results: Bundle?) {
                    if (myGen != activeSessionGen) return
                    val text = results?.getStringArrayList(SpeechRecognizer.RESULTS_RECOGNITION)?.firstOrNull().orEmpty()
                    if (text.isNotEmpty()) {
                        emit(buildEventPayload(sid, "final", ++seqCounter, utteranceId = "u$utteranceCounter", text = text))
                        utteranceCounter += 1
                    }
                    emitEndOnce(sid)
                    teardown(expectedGen = myGen, invokeFinished = true)
                }
                override fun onError(error: Int) {
                    if (myGen != activeSessionGen) return
                    val disableEngine = shouldDisableEngineForError(error, readyForSpeechSeen)
                    if (disableEngine) {
                        runtimeDisabledReason = "ANDROID_ASR_ERR_$error"
                    }
                    val m = mapErrorCode(error, readyForSpeechSeen)
                    emit(
                        buildEventPayload(
                            sid,
                            "error",
                            ++seqCounter,
                            errorCode = m.errorCode,
                            errorMessage = "android_asr_err_$error",
                            fallbackSuggested = m.fallbackSuggested,
                            engineDisabled = disableEngine,
                        ),
                    )
                    emitEndOnce(sid)
                    teardown(expectedGen = myGen, invokeFinished = true)
                }
            })
            val intent = Intent(RecognizerIntent.ACTION_RECOGNIZE_SPEECH).apply {
                putExtra(RecognizerIntent.EXTRA_LANGUAGE_MODEL, RecognizerIntent.LANGUAGE_MODEL_FREE_FORM)
                putExtra(RecognizerIntent.EXTRA_LANGUAGE, locale)
                putExtra(RecognizerIntent.EXTRA_PARTIAL_RESULTS, true)
                if (params.optBoolean("preferOffline", true) && usedOnDevice) {
                    putExtra(RecognizerIntent.EXTRA_PREFER_OFFLINE, true)
                }
            }
            runCatching { sr.startListening(intent) }.onSuccess {
                onResult(JSONObject().put("ok", true).put("sessionId", sid).put("engine", "android_speech_recognizer"))
            }.onFailure { err ->
                runtimeDisabledReason = "START_LISTENING_FAILED"
                teardown(expectedGen = myGen, invokeFinished = true)
                onResult(
                    JSONObject().put("ok", false).put("code", "UNAVAILABLE")
                        .put("fallbackSuggested", true)
                        .put("error", err.message ?: "start_listening_failed"),
                )
            }
        }
    }

    fun stop(sessionId: String? = null, onDone: (() -> Unit)? = null) {
        mainHandler.post {
            if (!sessionId.isNullOrEmpty() && activeSessionId.isNotEmpty() && sessionId != activeSessionId) {
                onDone?.invoke()
                return@post
            }
            val hadActive = recognizer != null || activeSessionId.isNotEmpty()
            val curGen = activeSessionGen
            runCatching { recognizer?.stopListening() }
            emitEndOnce(activeSessionId)
            teardown(expectedGen = curGen, invokeFinished = hadActive)
            onDone?.invoke()
        }
    }

    fun cancel(sessionId: String? = null, onDone: (() -> Unit)? = null) {
        mainHandler.post {
            if (!sessionId.isNullOrEmpty() && activeSessionId.isNotEmpty() && sessionId != activeSessionId) {
                onDone?.invoke()
                return@post
            }
            cancelInternal(emitEnd = true, invokeFinished = true)
            onDone?.invoke()
        }
    }

    private fun cancelInternal(emitEnd: Boolean, invokeFinished: Boolean) {
        val sid = activeSessionId
        val curGen = activeSessionGen
        val hadActive = recognizer != null || sid.isNotEmpty()
        runCatching { recognizer?.cancel() }
        if (emitEnd) emitEndOnce(sid)
        teardown(expectedGen = curGen, invokeFinished = invokeFinished && hadActive)
    }

    private fun emit(ev: JSONObject) { runCatching { eventCb?.invoke(ev) } }
    private fun emitEndOnce(sid: String) {
        if (!ended && sid.isNotEmpty()) {
            ended = true
            emit(buildEventPayload(sid, "end", ++seqCounter))
        }
    }
    private fun teardown(expectedGen: Long, invokeFinished: Boolean) {
        val fin = if (invokeFinished && shouldReleaseForSessionGen(expectedGen, sessionGen.get())) finishedCb else null
        runCatching { recognizer?.destroy() }
        recognizer = null
        activeSessionGen = 0L
        activeSessionId = ""
        readyForSpeechSeen = false
        eventCb = null
        finishedCb = null
        runCatching { fin?.invoke() }
    }
}

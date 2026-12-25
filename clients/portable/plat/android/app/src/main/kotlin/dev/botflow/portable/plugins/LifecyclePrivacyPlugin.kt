package dev.botflow.portable.plugins

import android.app.Activity
import android.os.Handler
import android.os.Looper
import androidx.lifecycle.DefaultLifecycleObserver
import androidx.lifecycle.LifecycleOwner
import androidx.lifecycle.ProcessLifecycleOwner
import io.flutter.embedding.engine.plugins.FlutterPlugin
import io.flutter.embedding.engine.plugins.activity.ActivityAware
import io.flutter.embedding.engine.plugins.activity.ActivityPluginBinding
import io.flutter.plugin.common.EventChannel
import io.flutter.plugin.common.MethodCall
import io.flutter.plugin.common.MethodChannel
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.atomic.AtomicInteger

/**
 * Native lifecycle channel (`botflow.native/lifecycle_privacy`, `BF-667`: privacy blur removed).
 *
 * Aligns with `clients/portable/lib/plat/lifecycle_privacy_channel.dart`:
 *   - EventChannel `botflow.native/lifecycle_privacy/events` emits:
 *       `inactive` | `paused` | `resumed`
 *   - MethodChannel `botflow.native/lifecycle_privacy` methods:
 *       - `requestBgGrace({ maxMs: int, reason: string })` -> `{ requestId, taskId }`
 *       - `endBgGrace({ taskId: int, requestId: int })`
 */
class LifecyclePrivacyPlugin :
    FlutterPlugin,
    MethodChannel.MethodCallHandler,
    EventChannel.StreamHandler,
    ActivityAware,
    DefaultLifecycleObserver {

    companion object {
        const val CHANNEL_NAME = "botflow.native/lifecycle_privacy"
        const val EVENTS_CHANNEL_NAME = "botflow.native/lifecycle_privacy/events"

        private const val METHOD_REQUEST_BG_GRACE = "requestBgGrace"
        private const val METHOD_END_BG_GRACE = "endBgGrace"

        private const val EVENT_INACTIVE = "inactive"
        private const val EVENT_PAUSED = "paused"
        private const val EVENT_RESUMED = "resumed"

        private const val DEFAULT_GRACE_MS = 200
        private const val MIN_GRACE_MS = 50
        private const val MAX_GRACE_MS = 1_000
    }

    private val mainHandler = Handler(Looper.getMainLooper())
    private val graceIdGen = AtomicInteger(1)
    private val activeGraceTimers = ConcurrentHashMap<Int, Runnable>()

    private var methodChannel: MethodChannel? = null
    private var eventChannel: EventChannel? = null
    private var eventSink: EventChannel.EventSink? = null

    private var activity: Activity? = null
    private var lastEmittedState: String? = null
    private var processObserverRegistered: Boolean = false

    override fun onAttachedToEngine(binding: FlutterPlugin.FlutterPluginBinding) {
        methodChannel = MethodChannel(binding.binaryMessenger, CHANNEL_NAME).also {
            it.setMethodCallHandler(this)
        }
        eventChannel = EventChannel(binding.binaryMessenger, EVENTS_CHANNEL_NAME).also {
            it.setStreamHandler(this)
        }
        mainHandler.post {
            if (!processObserverRegistered) {
                ProcessLifecycleOwner.get().lifecycle.addObserver(this)
                processObserverRegistered = true
            }
        }
    }

    override fun onDetachedFromEngine(binding: FlutterPlugin.FlutterPluginBinding) {
        mainHandler.post {
            if (processObserverRegistered) {
                ProcessLifecycleOwner.get().lifecycle.removeObserver(this)
                processObserverRegistered = false
            }
            clearAllGraceTimers()
        }
        methodChannel?.setMethodCallHandler(null)
        eventChannel?.setStreamHandler(null)
        methodChannel = null
        eventChannel = null
        eventSink = null
    }

    override fun onAttachedToActivity(binding: ActivityPluginBinding) {
        activity = binding.activity
    }

    override fun onDetachedFromActivityForConfigChanges() {
        activity = null
    }

    override fun onReattachedToActivityForConfigChanges(binding: ActivityPluginBinding) {
        onAttachedToActivity(binding)
    }

    override fun onDetachedFromActivity() {
        activity = null
    }

    // --- EventChannel.StreamHandler ---

    override fun onListen(arguments: Any?, events: EventChannel.EventSink?) {
        eventSink = events
    }

    override fun onCancel(arguments: Any?) {
        eventSink = null
    }

    // --- ProcessLifecycleOwner DefaultLifecycleObserver ---

    override fun onResume(owner: LifecycleOwner) {
        emitLifecycleState(EVENT_RESUMED)
    }

    override fun onPause(owner: LifecycleOwner) {
        // App lost focus (biometric prompt / split-screen drag / recents preview):
        // enable privacy blur without dropping sockets or firing MEDIA_KILL.
        emitLifecycleState(EVENT_INACTIVE)
    }

    override fun onStop(owner: LifecycleOwner) {
        // App moved to background: Dart runs <100ms MEDIA_KILL inside short grace window.
        emitLifecycleState(EVENT_PAUSED)
    }

    /**
     * Hook callable from MainActivity.onWindowFocusChanged to catch transient overlays
     * (system biometric prompt, notification shade) immediately.
     */
    fun onActivityWindowFocusChanged(hasFocus: Boolean) {
        if (!hasFocus && lastEmittedState == EVENT_RESUMED) {
            emitLifecycleState(EVENT_INACTIVE)
        } else if (hasFocus && lastEmittedState == EVENT_INACTIVE) {
            emitLifecycleState(EVENT_RESUMED)
        }
    }

    private fun emitLifecycleState(state: String) {
        mainHandler.post {
            if (lastEmittedState == state) {
                return@post
            }
            lastEmittedState = state
            eventSink?.success(state)
        }
    }

    // --- MethodChannel.MethodCallHandler ---

    override fun onMethodCall(call: MethodCall, result: MethodChannel.Result) {
        when (call.method) {
            METHOD_REQUEST_BG_GRACE -> {
                val requestedMs = (call.argument<Number>("maxMs"))?.toInt() ?: DEFAULT_GRACE_MS
                val boundedMs = requestedMs.coerceIn(MIN_GRACE_MS, MAX_GRACE_MS)
                val taskId = startBgGraceWindow(boundedMs)
                result.success(mapOf("requestId" to taskId, "taskId" to taskId))
            }
            METHOD_END_BG_GRACE -> {
                val taskId = (call.argument<Number>("taskId")
                    ?: call.argument<Number>("requestId"))?.toInt()
                if (taskId != null) {
                    endBgGraceWindow(taskId)
                }
                result.success(null)
            }
            else -> result.notImplemented()
        }
    }

    private fun startBgGraceWindow(durationMs: Int): Int {
        val taskId = graceIdGen.getAndIncrement()
        val expiryTask = Runnable {
            activeGraceTimers.remove(taskId)
        }
        activeGraceTimers[taskId] = expiryTask
        mainHandler.postDelayed(expiryTask, durationMs.toLong())
        return taskId
    }

    private fun endBgGraceWindow(taskId: Int) {
        val pending = activeGraceTimers.remove(taskId)
        if (pending != null) {
            mainHandler.removeCallbacks(pending)
        }
    }

    private fun clearAllGraceTimers() {
        for ((_, runnable) in activeGraceTimers) {
            mainHandler.removeCallbacks(runnable)
        }
        activeGraceTimers.clear()
    }
}

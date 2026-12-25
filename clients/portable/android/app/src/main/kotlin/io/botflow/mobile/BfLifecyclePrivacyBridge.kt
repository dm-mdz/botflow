package io.botflow.mobile

import android.app.Activity
import io.flutter.plugin.common.EventChannel
import io.flutter.plugin.common.MethodCall
import io.flutter.plugin.common.MethodChannel
import java.util.concurrent.atomic.AtomicInteger

/**
 * Lifecycle bridge for `botflow.native/lifecycle_privacy`
 * and `botflow.native/lifecycle_privacy/events` (`BF-667`: privacy blur removed).
 */
class BfLifecyclePrivacyBridge(private val activity: Activity) : EventChannel.StreamHandler {
    private val nextTaskId = AtomicInteger(1)
    @Volatile
    private var eventSink: EventChannel.EventSink? = null

    fun handle(call: MethodCall, result: MethodChannel.Result) {
        when (call.method) {
            "requestBgGrace" -> {
                result.success(nextTaskId.getAndIncrement())
            }
            "endBgGrace" -> {
                result.success(null)
            }
            "moveTaskToBack" -> {
                activity.runOnUiThread {
                    val moved = runCatching { activity.moveTaskToBack(true) }.getOrDefault(false)
                    result.success(moved)
                }
            }
            else -> result.notImplemented()
        }
    }

    fun emitLifecycle(state: String) {
        val sink = eventSink ?: return
        activity.runOnUiThread {
            runCatching { sink.success(state) }
        }
    }

    override fun onListen(arguments: Any?, events: EventChannel.EventSink?) {
        eventSink = events
    }

    override fun onCancel(arguments: Any?) {
        eventSink = null
    }

    companion object {
        const val CHANNEL_NAME = "botflow.native/lifecycle_privacy"
        const val EVENTS_CHANNEL_NAME = "botflow.native/lifecycle_privacy/events"
    }
}

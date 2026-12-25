package io.botflow.mobile

import android.Manifest
import android.app.Activity
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.os.Build
import android.os.Handler
import android.os.Looper
import androidx.core.app.ActivityCompat
import androidx.core.app.NotificationCompat
import androidx.core.app.NotificationManagerCompat
import androidx.core.content.ContextCompat
import io.flutter.plugin.common.MethodCall
import io.flutter.plugin.common.MethodChannel

/**
 * Native Android dual-channel notification bridge (`BF-652`, `R1220-104556`):
 * - Zero third-party notification SDKs (uses built-in AndroidX `NotificationCompat` + API 29+ `NotificationManager`).
 * - Dual channels: `botflow_approvals` (`IMPORTANCE_HIGH`) & `botflow_messages` (`IMPORTANCE_DEFAULT`).
 * - Single-flight `POST_NOTIFICATIONS` permission requests on API 33+ (fail-closed, 0 `SecurityException`).
 * - Per-tag `PendingIntent` `requestCode = tag.hashCode()` isolation, `setAutoCancel(true)`,
 *   `VISIBILITY_PRIVATE`, monochrome `R.drawable.ic_stat_botflow`, and `activeNotifications`
 *   prefix-scoped cleanup (`todo:` / `decision:` only — never cancels `msg:*`).
 */
class BfNotificationBridge(
    private val activity: Activity,
    private val channel: MethodChannel,
) {
    private val mainHandler = Handler(Looper.getMainLooper())
    private val notificationManager: NotificationManager =
        activity.getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
    private val pendingPermissionResults = mutableListOf<MethodChannel.Result>()
    private var pendingLaunchRoute: HashMap<String, Any>? = null

    init {
        ensureChannels()
    }

    fun handle(call: MethodCall, result: MethodChannel.Result) {
        when (call.method) {
            "hasPermission" -> result.success(hasNotificationPermission())
            "ensurePermission" -> handleEnsurePermission(result)
            "showNotification" -> handleShowNotification(call, result)
            "cancelNotification" -> {
                val tag = call.argument<String>("tag")?.trim().orEmpty()
                if (tag.isNotEmpty()) {
                    runCatching {
                        NotificationManagerCompat.from(activity).cancel(tag, tag.hashCode())
                    }
                }
                result.success(null)
            }
            "syncActiveApprovalTags" -> {
                val rawTags = call.argument<List<*>>("active_tags").orEmpty()
                val activeTags = rawTags.mapNotNull { it?.toString()?.trim() }
                    .filter { it.isNotEmpty() }
                    .toSet()
                syncActiveApprovalTags(activeTags)
                result.success(null)
            }
            "consumePendingLaunchRoute" -> {
                val route = pendingLaunchRoute
                pendingLaunchRoute = null
                result.success(route)
            }
            else -> result.notImplemented()
        }
    }

    fun handleIntent(intent: Intent?, notifyDart: Boolean) {
        if (intent == null) {
            return
        }
        val routeKind = intent.getStringExtra(EXTRA_ROUTE_KIND)?.trim().orEmpty()
        if (routeKind.isEmpty()) {
            return
        }
        val convId = intent.getIntExtra(EXTRA_CONV_ID, 0)
        val projId = intent.getIntExtra(EXTRA_PROJ_ID, 0)
        val tag = intent.getStringExtra(EXTRA_TAG)?.trim().orEmpty()
        intent.removeExtra(EXTRA_ROUTE_KIND)
        intent.removeExtra(EXTRA_CONV_ID)
        intent.removeExtra(EXTRA_PROJ_ID)
        intent.removeExtra(EXTRA_TAG)

        val payload = hashMapOf<String, Any>(
            "route_kind" to routeKind,
            "conv_id" to convId,
            "proj_id" to projId,
            "tag" to tag,
        )
        if (notifyDart) {
            mainHandler.post {
                runCatching {
                    channel.invokeMethod("onNotificationTap", payload)
                }
            }
        } else {
            pendingLaunchRoute = payload
        }
    }

    fun onRequestPermissionsResult(
        requestCode: Int,
        grantResults: IntArray,
    ): Boolean {
        if (requestCode != REQ_POST_NOTIFICATIONS) {
            return false
        }
        val granted = grantResults.isNotEmpty() &&
            grantResults[0] == PackageManager.PERMISSION_GRANTED
        val waiters = pendingPermissionResults.toList()
        pendingPermissionResults.clear()
        for (cb in waiters) {
            runCatching { cb.success(granted) }
        }
        return true
    }

    fun dispose() {
        val waiters = pendingPermissionResults.toList()
        pendingPermissionResults.clear()
        for (cb in waiters) {
            runCatching { cb.success(false) }
        }
        pendingLaunchRoute = null
    }

    private fun hasNotificationPermission(): Boolean {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.TIRAMISU) {
            return true
        }
        return ContextCompat.checkSelfPermission(
            activity,
            Manifest.permission.POST_NOTIFICATIONS,
        ) == PackageManager.PERMISSION_GRANTED
    }

    private fun handleEnsurePermission(result: MethodChannel.Result) {
        if (hasNotificationPermission()) {
            result.success(true)
            return
        }
        val shouldDispatch = pendingPermissionResults.isEmpty()
        pendingPermissionResults.add(result)
        if (shouldDispatch && Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            ActivityCompat.requestPermissions(
                activity,
                arrayOf(Manifest.permission.POST_NOTIFICATIONS),
                REQ_POST_NOTIFICATIONS,
            )
        }
    }

    private fun ensureChannels() {
        val approvalChannel = NotificationChannel(
            CHANNEL_APPROVALS,
            "审批与重要提醒",
            NotificationManager.IMPORTANCE_HIGH,
        ).apply {
            description = "跨设备工具审批、安全确认与决策提醒"
            enableVibration(true)
        }
        val messageChannel = NotificationChannel(
            CHANNEL_MESSAGES,
            "Bot 消息通知",
            NotificationManager.IMPORTANCE_DEFAULT,
        ).apply {
            description = "后台或非当前会话的 Bot 回复提醒"
        }
        notificationManager.createNotificationChannel(approvalChannel)
        notificationManager.createNotificationChannel(messageChannel)
    }

    private fun handleShowNotification(call: MethodCall, result: MethodChannel.Result) {
        if (!hasNotificationPermission()) {
            result.success(false)
            return
        }
        val tag = call.argument<String>("tag")?.trim().orEmpty()
        if (tag.isEmpty()) {
            result.success(false)
            return
        }
        val rawChannel = call.argument<String>("channel")?.trim().orEmpty()
        val channelId = if (rawChannel == CHANNEL_APPROVALS) {
            CHANNEL_APPROVALS
        } else {
            CHANNEL_MESSAGES
        }
        val title = call.argument<String>("title")?.trim().orEmpty().ifEmpty { "BotFlow" }
        val body = call.argument<String>("body")?.trim().orEmpty()
        val routeKind = call.argument<String>("route_kind")?.trim().orEmpty()
        val convId = (call.argument<Number>("conv_id")?.toInt()) ?: 0
        val projId = (call.argument<Number>("proj_id")?.toInt()) ?: 0
        val highRisk = call.argument<Boolean>("high_risk") == true

        ensureChannels()

        val launchIntent = Intent(activity, MainActivity::class.java).apply {
            action = Intent.ACTION_MAIN
            addCategory(Intent.CATEGORY_LAUNCHER)
            addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP or Intent.FLAG_ACTIVITY_CLEAR_TOP)
            putExtra(EXTRA_ROUTE_KIND, routeKind)
            putExtra(EXTRA_CONV_ID, convId)
            putExtra(EXTRA_PROJ_ID, projId)
            putExtra(EXTRA_TAG, tag)
        }
        val pendingIntent = PendingIntent.getActivity(
            activity,
            tag.hashCode(),
            launchIntent,
            PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE,
        )

        val builder = NotificationCompat.Builder(activity, channelId)
            .setSmallIcon(R.drawable.ic_stat_botflow)
            .setContentTitle(title)
            .setContentText(body)
            .setStyle(NotificationCompat.BigTextStyle().bigText(body))
            .setAutoCancel(true)
            .setVisibility(NotificationCompat.VISIBILITY_PRIVATE)
            .setContentIntent(pendingIntent)
            .setPriority(
                if (channelId == CHANNEL_APPROVALS || highRisk) {
                    NotificationCompat.PRIORITY_HIGH
                } else {
                    NotificationCompat.PRIORITY_DEFAULT
                },
            )
            .setCategory(
                if (channelId == CHANNEL_APPROVALS) {
                    NotificationCompat.CATEGORY_REMINDER
                } else {
                    NotificationCompat.CATEGORY_MESSAGE
                },
            )

        val posted = runCatching {
            NotificationManagerCompat.from(activity).notify(tag, tag.hashCode(), builder.build())
            true
        }.getOrDefault(false)
        result.success(posted)
    }

    private fun syncActiveApprovalTags(activeTags: Set<String>) {
        runCatching {
            val active = notificationManager.activeNotifications ?: return
            for (sbn in active) {
                val tag = sbn.tag ?: continue
                if (!tag.startsWith("todo:") && !tag.startsWith("decision:")) {
                    continue
                }
                if (!activeTags.contains(tag)) {
                    notificationManager.cancel(tag, sbn.id)
                }
            }
        }
    }

    companion object {
        const val CHANNEL_NAME = "botflow.native/notifications"
        const val CHANNEL_APPROVALS = "botflow_approvals"
        const val CHANNEL_MESSAGES = "botflow_messages"
        private const val REQ_POST_NOTIFICATIONS = 41692
        private const val EXTRA_ROUTE_KIND = "bf_notif_route_kind"
        private const val EXTRA_CONV_ID = "bf_notif_conv_id"
        private const val EXTRA_PROJ_ID = "bf_notif_proj_id"
        private const val EXTRA_TAG = "bf_notif_tag"
    }
}

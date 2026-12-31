package io.botflow.mobile.shell.bridges

import android.app.Activity
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.net.ConnectivityManager
import android.net.NetworkCapabilities
import android.net.Uri
import android.os.Build
import android.os.VibrationEffect
import android.os.Vibrator
import android.os.VibratorManager
import android.provider.OpenableColumns
import android.util.Base64
import androidx.core.app.NotificationCompat
import androidx.core.app.NotificationManagerCompat
import androidx.core.content.FileProvider
import io.botflow.mobile.shell.BotFlowBridgeContract
import io.botflow.mobile.shell.MainActivity
import org.json.JSONObject
import java.io.ByteArrayOutputStream
import java.io.File
import java.net.URL
import java.util.concurrent.Executors

/**
 * Android system utilities bridge (100% parity with iOS `TabletFileShareBridge` + `host_bridge_types.ts`):
 * - `host.clipboard_write`
 * - `host.open_external` (strict http/https)
 * - `host.download_file`: supports canonical `{url, fileName, mimeType?, headers?, timeoutMs?}`
 *   (strictly bound to paired primary core host, <=50 MiB, SPKI-pinned) AND optional `base64` fallback
 * - `host.haptic` / `host.haptic_impact` (all 9 canonical `HapticStyle` values)
 */
class AndroidSystemBridge(
    private val activity: Activity,
    private val networkBridge: AndroidNetworkBridge,
) {
    companion object {
        const val APPROVAL_CHANNEL_ID = "bf_approvals"
        const val EXTRA_NOTIF_ID = "bf_extra_notif_id"
        const val EXTRA_APPROVAL_ID = "bf_extra_approval_id"
        const val EXTRA_TODO_ID = "bf_extra_todo_id"
        const val EXTRA_APPROVAL_ROUTE = "bf_extra_approval_route"
        const val EXTRA_ROUTE_HINT = "bf_extra_route_hint"
        private const val MAX_UPLOAD_BYTES = 512L * 1024L * 1024L
    }

    private val ioExecutor = Executors.newSingleThreadExecutor()

    fun writeClipboard(text: String): Boolean {
        return runCatching {
            val cm = activity.getSystemService(Context.CLIPBOARD_SERVICE) as? ClipboardManager
                ?: return false
            cm.setPrimaryClip(ClipData.newPlainText("BotFlow", text))
            true
        }.getOrDefault(false)
    }

    fun openExternal(rawUrl: String): String? {
        if (!BotFlowBridgeContract.isSafeHttpUrl(rawUrl)) {
            return "Only http/https external links are permitted"
        }
        return runCatching {
            val intent = Intent(Intent.ACTION_VIEW, Uri.parse(rawUrl.trim()))
            activity.startActivity(intent)
            null
        }.getOrElse { it.message ?: "Failed to open external URL" }
    }

    fun triggerHaptic(style: String): Boolean {
        return runCatching {
            val vibrator = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                val vm = activity.getSystemService(Context.VIBRATOR_MANAGER_SERVICE) as? VibratorManager
                vm?.defaultVibrator
            } else {
                @Suppress("DEPRECATION")
                activity.getSystemService(Context.VIBRATOR_SERVICE) as? Vibrator
            } ?: return false
            if (!vibrator.hasVibrator()) return false
            val canonical = BotFlowBridgeContract.normalizeHapticStyle(style)
            val effect = when (canonical) {
                "light", "soft", "selection" -> VibrationEffect.createPredefined(VibrationEffect.EFFECT_TICK)
                "heavy", "rigid" -> VibrationEffect.createPredefined(VibrationEffect.EFFECT_HEAVY_CLICK)
                "success" -> VibrationEffect.createPredefined(VibrationEffect.EFFECT_DOUBLE_CLICK)
                "warning" -> VibrationEffect.createWaveform(longArrayOf(0L, 18L, 45L, 28L), intArrayOf(0, 140, 0, 180), -1)
                "error" -> VibrationEffect.createWaveform(longArrayOf(0L, 24L, 40L, 24L, 40L, 36L), intArrayOf(0, 210, 0, 210, 0, 255), -1)
                else -> VibrationEffect.createPredefined(VibrationEffect.EFFECT_CLICK)
            }
            vibrator.vibrate(effect)
            true
        }.getOrDefault(false)
    }

    fun currentNetworkType(): String {
        return runCatching {
            val cm = activity.getSystemService(Context.CONNECTIVITY_SERVICE) as? ConnectivityManager
                ?: return "none"
            val net = cm.activeNetwork ?: return "none"
            val caps = cm.getNetworkCapabilities(net) ?: return "none"
            when {
                caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) -> "wifi"
                caps.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET) -> "ethernet"
                caps.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR) -> "cellular"
                else -> "none"
            }
        }.getOrDefault("none")
    }

    fun sharePayload(params: JSONObject, callback: (JSONObject) -> Unit) {
        val rawUrl = params.optString("fileUrl", "").ifBlank { params.optString("url", "") }.trim()
        val hasFileName = params.optString("fileName", "").ifBlank { params.optString("file_name", "") }.isNotBlank()
        if ((rawUrl.isNotEmpty() && hasFileName) || params.optString("base64", "").isNotBlank()) {
            downloadAndShareFile(params) { ok, payload, err ->
                if (ok && payload != null) {
                    callback(payload)
                } else {
                    callback(
                        JSONObject()
                            .put("ok", false)
                            .put("error", err ?: "unsupported_on_host")
                            .put("fallback", "clipboard_copy"),
                    )
                }
            }
            return
        }
        val title = params.optString("title", "").trim()
        val text = params.optString("text", "").trim()
        val shareUrl = params.optString("shareUrl", "").ifBlank { rawUrl }.trim()
        val body = listOf(title, text, shareUrl).filter { it.isNotEmpty() }.joinToString("\n")
        if (body.isEmpty()) {
            callback(JSONObject().put("ok", false).put("error", "invalid_share_payload"))
            return
        }
        activity.runOnUiThread {
            val sendIntent = Intent(Intent.ACTION_SEND).apply {
                type = "text/plain"
                if (title.isNotEmpty()) putExtra(Intent.EXTRA_SUBJECT, title)
                putExtra(Intent.EXTRA_TEXT, body)
            }
            if (sendIntent.resolveActivity(activity.packageManager) == null) {
                callback(
                    JSONObject()
                        .put("ok", false)
                        .put("error", "unsupported_on_host")
                        .put("fallback", "clipboard_copy"),
                )
                return@runOnUiThread
            }
            runCatching {
                activity.startActivity(Intent.createChooser(sendIntent, title.ifBlank { "Share" }))
                callback(JSONObject().put("ok", true).put("kind", "bot_info"))
            }.onFailure { err ->
                callback(
                    JSONObject()
                        .put("ok", false)
                        .put("error", err.message ?: "unsupported_on_host")
                        .put("fallback", "clipboard_copy"),
                )
            }
        }
    }

    fun uploadPickedUri(uri: Uri, params: JSONObject, callback: (JSONObject) -> Unit) {
        ioExecutor.execute {
            val rawName = resolveDisplayName(uri)
            val resolvedMime = resolveMimeType(uri, rawName)
            val displayName = ensureExtension(rawName, resolvedMime)
            if (BotFlowBridgeContract.resolveMediaDeliveryTarget(params) == BotFlowBridgeContract.DELIVERY_TARGET_INLINE_BASE64) {
                readPickedUriInlineBase64(uri, displayName, resolvedMime, BotFlowBridgeContract.resolveMaxInlineBytes(params), callback)
                return@execute
            }
            val pairedBase = networkBridge.pairedApiBaseUrl()?.trimEnd('/').orEmpty()
            if (pairedBase.isEmpty()) {
                callback(JSONObject().put("ok", false).put("error", "not_paired").put("fallback", "web_file_picker"))
                return@execute
            }
            val uploadUrl = "$pairedBase/file/upload"
            try {
                val input = activity.contentResolver.openInputStream(uri)
                if (input == null) {
                    callback(JSONObject().put("ok", false).put("error", "permission_denied").put("fallback", "web_file_picker"))
                    return@execute
                }
                val conn = networkBridge.openDownloadConnection(URL(uploadUrl), 120_000)
                conn.requestMethod = "POST"
                conn.doOutput = true
                conn.setChunkedStreamingMode(8192)
                conn.setRequestProperty("Content-Type", resolvedMime)
                conn.setRequestProperty("X-File-Name", displayName)
                val token = networkBridge.authToken()
                if (token.isNotEmpty()) {
                    conn.setRequestProperty("Authorization", "Bearer $token")
                }
                var total = 0L
                input.use { stream ->
                    conn.outputStream.use { out ->
                        val buf = ByteArray(8192)
                        while (true) {
                            val n = stream.read(buf)
                            if (n <= 0) break
                            total += n
                            if (total > MAX_UPLOAD_BYTES) {
                                conn.disconnect()
                                callback(JSONObject().put("ok", false).put("error", "file_size_out_of_bounds"))
                                return@execute
                            }
                            out.write(buf, 0, n)
                        }
                    }
                }
                val status = conn.responseCode
                val respText = runCatching {
                    val s = if (status in 200..299) conn.inputStream else conn.errorStream
                    s?.bufferedReader()?.use { it.readText() }.orEmpty()
                }.getOrDefault("")
                conn.disconnect()
                if (status !in 200..299) {
                    callback(JSONObject().put("ok", false).put("error", "upload_http_$status"))
                    return@execute
                }
                val parsed = runCatching { JSONObject(respText) }.getOrNull()
                val uploadedPath = parsed?.optString("path", "").orEmpty()
                    .ifBlank { parsed?.optJSONObject("result")?.optString("path", "").orEmpty() }
                if (uploadedPath.isEmpty()) {
                    callback(JSONObject().put("ok", false).put("error", "upload_missing_path"))
                    return@execute
                }
                callback(
                    JSONObject()
                        .put("ok", true)
                        .put("path", uploadedPath)
                        .put("name", displayName)
                        .put("fileName", displayName)
                        .put("mime", resolvedMime)
                        .put("mimeType", resolvedMime)
                        .put("sizeBytes", total)
                        .put("source", "native_picker")
                        .put("nativePickerUsed", true),
                )
            } catch (err: Exception) {
                callback(JSONObject().put("ok", false).put("error", err.message ?: "upload_failed"))
            }
        }
    }

    private fun readPickedUriInlineBase64(uri: Uri, displayName: String, resolvedMime: String, maxInlineBytes: Long, callback: (JSONObject) -> Unit) {
        try {
            val queriedSize = runCatching {
                activity.contentResolver.query(uri, arrayOf(OpenableColumns.SIZE), null, null, null)?.use { c -> if (c.moveToFirst() && !c.isNull(0)) c.getLong(0) else -1L }
            }.getOrNull() ?: -1L
            if (queriedSize > maxInlineBytes) return callback(JSONObject().put("ok", false).put("code", BotFlowBridgeContract.ERR_ATTACH_REMOTE_LIMIT_16M).put("error", BotFlowBridgeContract.ERR_ATTACH_REMOTE_LIMIT_16M).put("maxInlineBytes", maxInlineBytes).put("sizeBytes", queriedSize))
            val input = activity.contentResolver.openInputStream(uri)
                ?: return callback(JSONObject().put("ok", false).put("error", "permission_denied").put("fallback", "web_file_picker"))
            val out = ByteArrayOutputStream(); var total = 0L
            input.use { stream ->
                val buf = ByteArray(8192)
                while (true) {
                    val n = stream.read(buf); if (n <= 0) break; total += n
                    if (total > maxInlineBytes) return callback(JSONObject().put("ok", false).put("code", BotFlowBridgeContract.ERR_ATTACH_REMOTE_LIMIT_16M).put("error", BotFlowBridgeContract.ERR_ATTACH_REMOTE_LIMIT_16M).put("maxInlineBytes", maxInlineBytes))
                    out.write(buf, 0, n)
                }
            }
            if (total <= 0L) return callback(JSONObject().put("ok", false).put("error", "file_size_out_of_bounds"))
            val b64 = Base64.encodeToString(out.toByteArray(), Base64.NO_WRAP)
            callback(JSONObject().put("ok", true).put("deliveryMode", BotFlowBridgeContract.DELIVERY_TARGET_INLINE_BASE64).put("deliveryTarget", BotFlowBridgeContract.DELIVERY_TARGET_INLINE_BASE64).put("dataBase64", b64).put("name", displayName).put("fileName", displayName).put("mime", resolvedMime).put("mimeType", resolvedMime).put("sizeBytes", total).put("source", "native_picker").put("nativePickerUsed", true))
        } catch (err: Exception) { callback(JSONObject().put("ok", false).put("error", err.message ?: "inline_read_failed")) }
    }

    private fun resolveMimeType(uri: Uri, displayName: String): String {
        val resolverMime = runCatching { activity.contentResolver.getType(uri) }.getOrNull()?.trim().orEmpty()
        if (resolverMime.isNotEmpty() && resolverMime != "application/octet-stream") {
            return resolverMime
        }
        val ext = displayName.substringAfterLast('.', "").lowercase()
        return when (ext) {
            "jpg", "jpeg" -> "image/jpeg"
            "png" -> "image/png"
            "webp" -> "image/webp"
            "gif" -> "image/gif"
            "heic" -> "image/heic"
            "mp4" -> "video/mp4"
            "pdf" -> "application/pdf"
            "txt" -> "text/plain"
            "md" -> "text/markdown"
            "json" -> "application/json"
            "zip" -> "application/zip"
            else -> resolverMime.ifEmpty { "application/octet-stream" }
        }
    }

    private fun ensureExtension(name: String, mime: String): String {
        if (name.contains('.') && name.substringAfterLast('.').isNotEmpty()) return name
        val ext = when (mime.substringBefore(';').trim().lowercase()) {
            "image/jpeg", "image/jpg" -> "jpg"
            "image/png" -> "png"
            "image/webp" -> "webp"
            "image/gif" -> "gif"
            "image/heic" -> "heic"
            "video/mp4" -> "mp4"
            "application/pdf" -> "pdf"
            "text/plain" -> "txt"
            "text/markdown" -> "md"
            "application/json" -> "json"
            "application/zip" -> "zip"
            else -> ""
        }
        return if (ext.isNotEmpty()) "$name.$ext" else name
    }

    fun postLocalNotification(params: JSONObject, callback: (JSONObject) -> Unit) {
        val nmCompat = NotificationManagerCompat.from(activity)
        if (!nmCompat.areNotificationsEnabled()) {
            callback(
                JSONObject()
                    .put("ok", false)
                    .put("error", "permission_denied")
                    .put("fallback", "in_app_bell"),
            )
            return
        }
        runCatching {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
                val nm = activity.getSystemService(Context.NOTIFICATION_SERVICE) as? NotificationManager
                nm?.createNotificationChannel(
                    NotificationChannel(APPROVAL_CHANNEL_ID, "BotFlow Approvals", NotificationManager.IMPORTANCE_HIGH),
                )
            }
            val title = params.optString("title", "BotFlow Approval").ifBlank { "BotFlow Approval" }
            val body = params.optString("body", "")
            val meta = BotFlowBridgeContract.resolveLocalNotificationMeta(params)
            val tapIntent = Intent(activity, MainActivity::class.java).apply {
                flags = Intent.FLAG_ACTIVITY_SINGLE_TOP or Intent.FLAG_ACTIVITY_CLEAR_TOP
                putExtra(EXTRA_NOTIF_ID, meta.id)
                putExtra(EXTRA_APPROVAL_ID, meta.approvalId)
                putExtra(EXTRA_TODO_ID, meta.todoId)
                putExtra(EXTRA_APPROVAL_ROUTE, meta.route)
                putExtra(EXTRA_ROUTE_HINT, meta.routeHint)
            }
            val pi = PendingIntent.getActivity(
                activity,
                meta.id.hashCode(),
                tapIntent,
                PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE,
            )
            val notif = NotificationCompat.Builder(activity, APPROVAL_CHANNEL_ID)
                .setSmallIcon(android.R.drawable.ic_dialog_info)
                .setContentTitle(title)
                .setContentText(body)
                .setAutoCancel(true)
                .setContentIntent(pi)
                .build()
            nmCompat.notify(meta.id.hashCode(), notif)
            callback(
                JSONObject()
                    .put("ok", true)
                    .put("id", meta.id)
                    .put("approvalId", meta.approvalId)
                    .put("todoId", meta.todoId)
                    .put("route", meta.route)
                    .put("routeHint", meta.routeHint),
            )
        }.onFailure { err ->
            callback(
                JSONObject()
                    .put("ok", false)
                    .put("error", "unsupported_on_host")
                    .put("fallback", "in_app_bell")
                    .put("message", err.message ?: "Notification failed"),
            )
        }
    }

    private fun resolveDisplayName(uri: Uri): String {
        var name = ""
        runCatching {
            activity.contentResolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)?.use { c ->
                if (c.moveToFirst()) name = c.getString(0).orEmpty()
            }
        }
        return name.replace(Regex("[^A-Za-z0-9._-]"), "_").ifBlank { "botflow_upload.bin" }
    }

    fun downloadAndShareFile(params: JSONObject, callback: (Boolean, JSONObject?, String?) -> Unit) {
        ioExecutor.execute {
            val rawName = params.optString("fileName", "")
                .ifBlank { params.optString("file_name", "") }
                .ifBlank { params.optString("name", "botflow-export.bin") }
                .replace(Regex("[^A-Za-z0-9._-]"), "_")
                .ifBlank { "botflow-export.bin" }
            val mimeType = params.optString("mimeType", "")
                .ifBlank { params.optString("mime_type", "application/octet-stream") }
                .ifBlank { "*/*" }
            val rawUrl = params.optString("url", "").trim()
            val b64 = params.optString("base64", "").trim()

            try {
                val bytes: ByteArray = if (rawUrl.isNotEmpty()) {
                    if (!BotFlowBridgeContract.isSafeHttpUrl(rawUrl)) {
                        callback(false, null, "Invalid file download URL")
                        return@execute
                    }
                    val pairedBase = networkBridge.pairedApiBaseUrl()
                    if (!BotFlowBridgeContract.isSameCoreHost(rawUrl, pairedBase)) {
                        callback(false, null, "File downloads are restricted to the paired primary host")
                        return@execute
                    }
                    val timeoutMs = BotFlowBridgeContract.clampedTimeoutMs(params, 60000)
                    val conn = networkBridge.openDownloadConnection(URL(rawUrl), timeoutMs)
                    conn.requestMethod = "GET"
                    val headers = params.optJSONObject("headers")
                    if (headers != null) {
                        val keys = headers.keys()
                        while (keys.hasNext()) {
                            val k = keys.next()
                            if (!k.equals("host", ignoreCase = true)) {
                                conn.setRequestProperty(k, headers.optString(k, ""))
                            }
                        }
                    }
                    val status = conn.responseCode
                    if (status != 200) {
                        conn.disconnect()
                        callback(false, null, "File download failed (HTTP $status)")
                        return@execute
                    }
                    val out = ByteArrayOutputStream()
                    var total = 0L
                    conn.inputStream.use { input ->
                        val buf = ByteArray(8192)
                        while (true) {
                            val n = input.read(buf)
                            if (n <= 0) break
                            total += n
                            if (total > BotFlowBridgeContract.MAX_DOWNLOAD_BYTES) {
                                conn.disconnect()
                                callback(false, null, "Downloaded file exceeds 50 MiB limit")
                                return@execute
                            }
                            out.write(buf, 0, n)
                        }
                    }
                    conn.disconnect()
                    if (total <= 0L) {
                        callback(false, null, "Downloaded file is empty")
                        return@execute
                    }
                    out.toByteArray()
                } else if (b64.isNotEmpty()) {
                    Base64.decode(b64, Base64.DEFAULT)
                } else {
                    callback(false, null, "Missing url or base64 file payload")
                    return@execute
                }

                val cacheDir = File(activity.cacheDir, "bf_shared").apply { mkdirs() }
                val outFile = File(cacheDir, rawName)
                outFile.writeBytes(bytes)
                val uri = FileProvider.getUriForFile(
                    activity,
                    "${activity.packageName}.fileprovider",
                    outFile,
                )
                activity.runOnUiThread {
                    val shareIntent = Intent(Intent.ACTION_SEND).apply {
                        type = mimeType
                        putExtra(Intent.EXTRA_STREAM, uri)
                        addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
                    }
                    activity.startActivity(Intent.createChooser(shareIntent, rawName))
                }
                callback(true, JSONObject().put("ok", true), null)
            } catch (err: Exception) {
                callback(false, null, err.message ?: "File share failed")
            }
        }
    }
}

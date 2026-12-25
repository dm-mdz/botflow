package io.botflow.mobile

import android.app.Activity
import android.content.ClipData
import android.content.ContentValues
import android.content.Intent
import android.graphics.Color
import android.net.Uri
import android.os.Bundle
import android.os.Environment
import android.provider.MediaStore
import androidx.core.content.FileProvider
import androidx.core.view.WindowCompat
import io.flutter.embedding.android.FlutterActivity
import io.flutter.embedding.engine.FlutterEngine
import io.flutter.plugin.common.EventChannel
import io.flutter.plugin.common.MethodCall
import io.flutter.plugin.common.MethodChannel
import java.io.ByteArrayOutputStream
import java.io.File
import java.net.HttpURLConnection
import java.net.URL
import java.util.Locale
import java.util.concurrent.Executors

/**
 * BotFlow Phase 3 Android Portable Host Activity (`role_tier = 1`).
 * Registers all 6 native MethodChannel/EventChannel bridges matching `clients/portable/lib/plat/`.
 */
class MainActivity : FlutterActivity() {
    private var h264Bridge: BfH264DecoderBridge? = null
    private var secureStorageBridge: BfSecureStorageBridge? = null
    private var lifecycleBridge: BfLifecyclePrivacyBridge? = null
    private var networkTypeBridge: BfNetworkTypeBridge? = null
    private var audioRecordBridge: BfAudioRecordBridge? = null
    private var notificationBridge: BfNotificationBridge? = null
    private var pendingQrResult: MethodChannel.Result? = null
    private val fileShareExecutor = Executors.newSingleThreadExecutor()

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        WindowCompat.setDecorFitsSystemWindows(window, false)
        applySystemBarContrastPolicy()
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) {
            window.isNavigationBarContrastEnforced = false
            window.isStatusBarContrastEnforced = false
        }
    }

    @Suppress("DEPRECATION")
    private fun applySystemBarContrastPolicy() {
        window.isNavigationBarContrastEnforced = false
        window.isStatusBarContrastEnforced = false
        window.statusBarColor = Color.TRANSPARENT
        window.navigationBarColor = Color.TRANSPARENT
    }

    override fun configureFlutterEngine(flutterEngine: FlutterEngine) {
        super.configureFlutterEngine(flutterEngine)
        val messenger = flutterEngine.dartExecutor.binaryMessenger

        MethodChannel(messenger, EXTERNAL_URL_CHANNEL).setMethodCallHandler { call, result ->
            when (call.method) {
                "openUrl" -> {
                    val rawUrl = call.argument<String>("url")?.trim().orEmpty()
                    val uri = runCatching { Uri.parse(rawUrl) }.getOrNull()
                    val scheme = uri?.scheme?.lowercase().orEmpty()
                    val host = uri?.host?.trim().orEmpty()
                    if (uri == null || (scheme != "http" && scheme != "https") || host.isEmpty()) {
                        result.success(false)
                        return@setMethodCallHandler
                    }
                    val opened = runCatching {
                        val intent = Intent(Intent.ACTION_VIEW, uri).apply {
                            addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                        }
                        applicationContext.startActivity(intent)
                        true
                    }.getOrDefault(false)
                    result.success(opened)
                }
                else -> result.notImplemented()
            }
        }

        secureStorageBridge = BfSecureStorageBridge(applicationContext)
        MethodChannel(messenger, BfSecureStorageBridge.CHANNEL_NAME).setMethodCallHandler { call, result ->
            secureStorageBridge?.handle(call, result) ?: result.notImplemented()
        }

        h264Bridge = BfH264DecoderBridge(flutterEngine.renderer)
        MethodChannel(messenger, BfH264DecoderBridge.CHANNEL_NAME).setMethodCallHandler { call, result ->
            h264Bridge?.handle(call, result) ?: result.notImplemented()
        }

        lifecycleBridge = BfLifecyclePrivacyBridge(this)
        MethodChannel(messenger, BfLifecyclePrivacyBridge.CHANNEL_NAME).setMethodCallHandler { call, result ->
            lifecycleBridge?.handle(call, result) ?: result.notImplemented()
        }
        EventChannel(messenger, BfLifecyclePrivacyBridge.EVENTS_CHANNEL_NAME)
            .setStreamHandler(lifecycleBridge)

        networkTypeBridge = BfNetworkTypeBridge(applicationContext)
        MethodChannel(messenger, BfNetworkTypeBridge.CHANNEL_NAME).setMethodCallHandler { call, result ->
            networkTypeBridge?.handle(call, result) ?: result.notImplemented()
        }

        audioRecordBridge = BfAudioRecordBridge(this)
        MethodChannel(messenger, BfAudioRecordBridge.CHANNEL_NAME).setMethodCallHandler { call, result ->
            audioRecordBridge?.handle(call, result) ?: result.notImplemented()
        }
        EventChannel(messenger, BfAudioRecordBridge.EVENTS_CHANNEL_NAME)
            .setStreamHandler(audioRecordBridge)

        val notifChannel = MethodChannel(messenger, BfNotificationBridge.CHANNEL_NAME)
        notificationBridge = BfNotificationBridge(this, notifChannel).also { bridge ->
            notifChannel.setMethodCallHandler { call, result ->
                bridge.handle(call, result)
            }
            bridge.handleIntent(intent, notifyDart = false)
        }

        MethodChannel(messenger, QR_SCANNER_CHANNEL).setMethodCallHandler { call, result ->
            when (call.method) {
                "scanQrCode" -> {
                    if (pendingQrResult != null) {
                        result.error("ERR_SCANNER_BUSY", "二维码扫描器正在运行中", null)
                        return@setMethodCallHandler
                    }
                    pendingQrResult = result
                    @Suppress("DEPRECATION")
                    startActivityForResult(Intent(this, BfQrScannerActivity::class.java), REQ_QR_SCAN)
                }
                else -> result.notImplemented()
            }
        }

        MethodChannel(messenger, FILE_SHARE_CHANNEL).setMethodCallHandler { call, result ->
            when (call.method) {
                "shareFile", "saveOrShareFile", "saveAndShare", "saveFile", "shareBytes", "saveToGallery" ->
                    handleFileShare(call, result)
                else -> result.notImplemented()
            }
        }
    }

    private fun handleFileShare(call: MethodCall, result: MethodChannel.Result) {
        val rawBytes = call.argument<ByteArray>("bytes") ?: call.argument<ByteArray>("data")
        val rawPath = (call.argument<String>("filePath")
            ?: call.argument<String>("file_path")
            ?: call.argument<String>("path"))?.trim().orEmpty()
        val rawUrl = call.argument<String>("url")?.trim().orEmpty()
        val authToken = (call.argument<String>("authToken")
            ?: call.argument<String>("auth_token"))?.trim().orEmpty()
        val rawName = (call.argument<String>("fileName")
            ?: call.argument<String>("file_name")
            ?: call.argument<String>("name")).orEmpty()
        val rawMime = (call.argument<String>("mimeType")
            ?: call.argument<String>("mime_type")
            ?: call.argument<String>("mime"))?.trim().orEmpty()
        val saveToGalleryArg = call.argument<Boolean>("saveToGallery")
            ?: call.argument<Boolean>("save_to_gallery")
            ?: call.argument<Boolean>("saveToPhotos")
            ?: call.argument<Boolean>("save_to_photos")
        val shareOnly = (call.argument<Boolean>("shareOnly")
            ?: call.argument<Boolean>("share_only")) == true

        fileShareExecutor.execute {
            var downloadedMime = ""
            val payloadBytes = when {
                rawBytes != null -> rawBytes
                rawPath.isNotEmpty() -> runCatching { File(rawPath).readBytes() }.getOrNull()
                rawUrl.isNotEmpty() -> {
                    val dl = downloadShareUrl(rawUrl, authToken)
                    if (dl.error != null) {
                        runOnUiThread {
                            result.success(mapOf("ok" to false, "error" to dl.error))
                        }
                        return@execute
                    }
                    downloadedMime = dl.mimeType
                    dl.bytes
                }
                else -> null
            }
            if (payloadBytes == null || payloadBytes.isEmpty()) {
                runOnUiThread {
                    result.success(mapOf("ok" to false, "error" to "文件内容为空，无法保存"))
                }
                return@execute
            }
            if (payloadBytes.size > MAX_SHARE_FILE_BYTES) {
                runOnUiThread {
                    result.success(mapOf("ok" to false, "error" to "文件超过 50 MiB 上限"))
                }
                return@execute
            }

            val preferredName = rawName.ifBlank {
                when {
                    rawPath.isNotEmpty() -> File(rawPath).name
                    rawUrl.isNotEmpty() -> Uri.parse(rawUrl).lastPathSegment.orEmpty().ifBlank { "botflow_file" }
                    else -> "botflow_file"
                }
            }
            val effectiveRawMime = rawMime.ifBlank { downloadedMime }
            val safeName = sanitizeShareFileName(preferredName, effectiveRawMime)
            val resolvedMime = resolveShareMimeType(effectiveRawMime, safeName)
            val wantsMediaStore = resolvedMime.startsWith("image/") &&
                !shareOnly &&
                (saveToGalleryArg != false)

            if (wantsMediaStore) {
                val savedUri = saveImageToMediaStore(payloadBytes, safeName, resolvedMime)
                if (savedUri != null) {
                    runOnUiThread {
                        result.success(
                            mapOf(
                                "ok" to true,
                                "mode" to "media_store",
                                "uri" to savedUri.toString(),
                                "fileName" to safeName,
                                "sizeBytes" to payloadBytes.size,
                            )
                        )
                    }
                    return@execute
                }
            }

            val staged = runCatching {
                stageSharedFile(payloadBytes, safeName)
            }.getOrElse { err ->
                runOnUiThread {
                    result.success(mapOf("ok" to false, "error" to "暂存分享文件失败：${err.message}"))
                }
                return@execute
            }

            val contentUri = runCatching {
                FileProvider.getUriForFile(
                    applicationContext,
                    "${applicationContext.packageName}.fileprovider",
                    staged,
                )
            }.getOrElse { err ->
                runOnUiThread {
                    result.success(mapOf("ok" to false, "error" to "生成分享链接失败：${err.message}"))
                }
                return@execute
            }

            val sendIntent = Intent(Intent.ACTION_SEND).apply {
                type = resolvedMime
                putExtra(Intent.EXTRA_STREAM, contentUri)
                putExtra(Intent.EXTRA_SUBJECT, safeName)
                putExtra(Intent.EXTRA_TITLE, safeName)
                clipData = ClipData.newRawUri(safeName, contentUri)
                addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
            }
            val chooser = Intent.createChooser(sendIntent, safeName).apply {
                clipData = ClipData.newRawUri(safeName, contentUri)
                addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
            }

            runOnUiThread {
                if (isFinishing || isDestroyed) {
                    result.success(mapOf("ok" to false, "error" to "页面已关闭，无法打开系统分享"))
                    return@runOnUiThread
                }
                val launched = runCatching {
                    startActivity(chooser)
                    true
                }.getOrElse { err ->
                    result.success(mapOf("ok" to false, "error" to "无法拉起系统分享：${err.message}"))
                    false
                }
                if (launched) {
                    result.success(
                        mapOf(
                            "ok" to true,
                            "mode" to "file_provider",
                            "uri" to contentUri.toString(),
                            "fileName" to safeName,
                            "sizeBytes" to payloadBytes.size,
                        )
                    )
                }
            }
        }
    }

    private data class ShareDownloadOutcome(
        val bytes: ByteArray? = null,
        val mimeType: String = "",
        val error: String? = null,
    )

    private fun downloadShareUrl(rawUrl: String, authToken: String): ShareDownloadOutcome {
        val uri = runCatching { Uri.parse(rawUrl) }.getOrNull()
        val scheme = uri?.scheme?.lowercase(Locale.ROOT).orEmpty()
        val host = uri?.host?.trim().orEmpty()
        if (uri == null || (scheme != "http" && scheme != "https") || host.isEmpty()) {
            return ShareDownloadOutcome(error = "无效的文件下载地址")
        }
        var conn: HttpURLConnection? = null
        return try {
            conn = (URL(rawUrl).openConnection() as HttpURLConnection).apply {
                requestMethod = "GET"
                connectTimeout = 15_000
                readTimeout = 60_000
                useCaches = false
                if (authToken.isNotEmpty()) {
                    setRequestProperty("Authorization", "Bearer $authToken")
                }
            }
            val status = conn.responseCode
            if (status != HttpURLConnection.HTTP_OK) {
                return ShareDownloadOutcome(error = "文件下载失败（HTTP $status）")
            }
            val contentType = conn.contentType.orEmpty()
            val out = ByteArrayOutputStream()
            val buf = ByteArray(16 * 1024)
            var total = 0
            conn.inputStream.use { input ->
                while (true) {
                    val n = input.read(buf)
                    if (n <= 0) break
                    total += n
                    if (total > MAX_SHARE_FILE_BYTES) {
                        return ShareDownloadOutcome(error = "文件超过 50 MiB 上限")
                    }
                    out.write(buf, 0, n)
                }
            }
            if (total == 0) {
                ShareDownloadOutcome(error = "下载文件内容为空")
            } else {
                ShareDownloadOutcome(bytes = out.toByteArray(), mimeType = contentType)
            }
        } catch (err: Throwable) {
            ShareDownloadOutcome(error = "文件下载失败：${err.message}")
        } finally {
            conn?.disconnect()
        }
    }

    private fun saveImageToMediaStore(bytes: ByteArray, fileName: String, mimeType: String): Uri? {
        val resolver = applicationContext.contentResolver
        val values = ContentValues().apply {
            put(MediaStore.Images.Media.DISPLAY_NAME, fileName)
            put(MediaStore.Images.Media.MIME_TYPE, mimeType)
            put(MediaStore.Images.Media.RELATIVE_PATH, "${Environment.DIRECTORY_PICTURES}/BotFlow")
            put(MediaStore.Images.Media.IS_PENDING, 1)
        }
        val uri = runCatching {
            resolver.insert(MediaStore.Images.Media.EXTERNAL_CONTENT_URI, values)
        }.getOrNull() ?: return null
        return try {
            val out = resolver.openOutputStream(uri)
                ?: throw IllegalStateException("MediaStore output stream unavailable")
            out.use { stream ->
                stream.write(bytes)
                stream.flush()
            }
            val publish = ContentValues().apply {
                put(MediaStore.Images.Media.IS_PENDING, 0)
            }
            resolver.update(uri, publish, null, null)
            uri
        } catch (_: Throwable) {
            runCatching { resolver.delete(uri, null, null) }
            null
        }
    }

    private fun stageSharedFile(bytes: ByteArray, safeName: String): File {
        val sharedDir = File(cacheDir, SHARED_CACHE_DIR)
        if (!sharedDir.exists() && !sharedDir.mkdirs()) {
            throw IllegalStateException("unable to create bf_shared cache dir")
        }
        val rootCanonical = sharedDir.canonicalPath
        val target = File(sharedDir, safeName)
        if (!target.canonicalPath.startsWith(rootCanonical + File.separator)) {
            throw SecurityException("invalid staged filename")
        }
        val tmp = File(sharedDir, ".tmp_${System.nanoTime()}_$safeName")
        try {
            tmp.writeBytes(bytes)
            if (target.exists()) {
                target.delete()
            }
            if (!tmp.renameTo(target)) {
                target.writeBytes(bytes)
                tmp.delete()
            }
        } finally {
            if (tmp.exists()) {
                tmp.delete()
            }
        }
        pruneStagedFiles(sharedDir, target)
        return target
    }

    private fun pruneStagedFiles(sharedDir: File, keepFile: File) {
        val entries = sharedDir.listFiles()?.filter { it.isFile && it != keepFile } ?: return
        val nowMs = System.currentTimeMillis()
        val kept = mutableListOf<File>()
        for (entry in entries) {
            if (nowMs - entry.lastModified() > MAX_STAGED_AGE_MS || entry.name.startsWith(".tmp_")) {
                entry.delete()
            } else {
                kept.add(entry)
            }
        }
        if (kept.size >= MAX_STAGED_FILES) {
            kept.sortBy { it.lastModified() }
            val excess = kept.size - (MAX_STAGED_FILES - 1)
            for (i in 0 until excess) {
                kept[i].delete()
            }
        }
    }

    private fun sanitizeShareFileName(raw: String, mimeType: String): String {
        val lastSeg = raw.replace('\\', '/').substringAfterLast('/')
        val sb = StringBuilder(lastSeg.length)
        for (ch in lastSeg) {
            if (ch.code < 0x20 || ch.code == 0x7F) continue
            if (ch in charArrayOf('/', '\\', ':', '*', '?', '"', '<', '>', '|')) {
                sb.append('_')
            } else {
                sb.append(ch)
            }
        }
        var cleaned = sb.toString().trim().trimStart('.')
        if (cleaned.isEmpty()) {
            cleaned = "botflow_file"
        }
        if (!cleaned.contains('.')) {
            val ext = inferredExtensionForMime(mimeType)
            if (ext != null) {
                cleaned = "$cleaned.$ext"
            }
        }
        if (cleaned.length > 180) {
            val dot = cleaned.lastIndexOf('.')
            cleaned = if (dot > 0 && dot < cleaned.length - 1) {
                val ext = cleaned.substring(dot + 1)
                val maxStem = (180 - ext.length - 1).coerceAtLeast(1)
                "${cleaned.substring(0, dot).take(maxStem)}.$ext"
            } else {
                cleaned.take(180)
            }
        }
        return cleaned
    }

    private fun resolveShareMimeType(rawMime: String, fileName: String): String {
        val base = rawMime.substringBefore(';').trim().lowercase(Locale.ROOT)
        if (base.contains('/') && base != "*/*") {
            return base
        }
        return when (fileName.substringAfterLast('.', "").lowercase(Locale.ROOT)) {
            "png" -> "image/png"
            "jpg", "jpeg" -> "image/jpeg"
            "webp" -> "image/webp"
            "gif" -> "image/gif"
            "pdf" -> "application/pdf"
            "mp4" -> "video/mp4"
            "mp3" -> "audio/mpeg"
            "wav" -> "audio/wav"
            "txt", "md", "log" -> "text/plain"
            "html", "htm" -> "text/html"
            "json" -> "application/json"
            "zip" -> "application/zip"
            else -> "application/octet-stream"
        }
    }

    private fun inferredExtensionForMime(mimeType: String): String? {
        return when (mimeType.substringBefore(';').trim().lowercase(Locale.ROOT)) {
            "image/png" -> "png"
            "image/jpeg", "image/jpg" -> "jpg"
            "image/webp" -> "webp"
            "image/gif" -> "gif"
            "application/pdf" -> "pdf"
            "video/mp4" -> "mp4"
            "audio/mpeg" -> "mp3"
            "audio/wav", "audio/x-wav" -> "wav"
            "text/plain" -> "txt"
            "text/markdown" -> "md"
            "text/html" -> "html"
            "application/json" -> "json"
            "application/zip" -> "zip"
            else -> null
        }
    }

    @Suppress("DEPRECATION")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        if (requestCode == REQ_QR_SCAN) {
            val cb = pendingQrResult
            pendingQrResult = null
            when (resultCode) {
                Activity.RESULT_OK -> cb?.success(data?.getStringExtra(BfQrScannerActivity.EXTRA_QR_VALUE))
                BfQrScannerActivity.RESULT_PERM_DENIED ->
                    cb?.error("ERR_PERM_DENIED", "未授予相机权限，请在系统设置中开启 BotFlow 相机访问", null)
                else -> cb?.success(null)
            }
            return
        }
        super.onActivityResult(requestCode, resultCode, data)
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        setIntent(intent)
        notificationBridge?.handleIntent(intent, notifyDart = true)
    }

    override fun onRequestPermissionsResult(
        requestCode: Int,
        permissions: Array<out String>,
        grantResults: IntArray,
    ) {
        if (audioRecordBridge?.onRequestPermissionsResult(requestCode, grantResults) == true) {
            return
        }
        if (notificationBridge?.onRequestPermissionsResult(requestCode, grantResults) == true) {
            return
        }
        super.onRequestPermissionsResult(requestCode, permissions, grantResults)
    }

    override fun onResume() {
        super.onResume()
        lifecycleBridge?.emitLifecycle("resumed")
    }

    override fun onPause() {
        audioRecordBridge?.stopCapture(flushTail = false)
        lifecycleBridge?.emitLifecycle("inactive")
        super.onPause()
    }

    override fun onStop() {
        audioRecordBridge?.stopCapture(flushTail = false)
        lifecycleBridge?.emitLifecycle("paused")
        super.onStop()
    }

    override fun onDestroy() {
        pendingQrResult?.success(null)
        pendingQrResult = null
        h264Bridge?.dispose()
        h264Bridge = null
        audioRecordBridge?.dispose()
        audioRecordBridge = null
        notificationBridge?.dispose()
        notificationBridge = null
        secureStorageBridge?.shutdown()
        secureStorageBridge = null
        fileShareExecutor.shutdown()
        super.onDestroy()
    }

    companion object {
        private const val EXTERNAL_URL_CHANNEL = "botflow/external_url"
        private const val QR_SCANNER_CHANNEL = "botflow.native/qr_scanner"
        private const val FILE_SHARE_CHANNEL = "botflow.native/file_share"
        private const val SHARED_CACHE_DIR = "bf_shared"
        private const val MAX_SHARE_FILE_BYTES = 50 * 1024 * 1024
        private const val MAX_STAGED_FILES = 16
        private const val MAX_STAGED_AGE_MS = 24L * 60L * 60L * 1000L
        private const val REQ_QR_SCAN = 41688
    }
}

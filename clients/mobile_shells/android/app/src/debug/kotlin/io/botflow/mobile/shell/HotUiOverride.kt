package io.botflow.mobile.shell

import android.content.Context
import android.webkit.WebResourceResponse
import java.io.ByteArrayInputStream
import java.io.File
import java.io.FileInputStream
import java.util.Locale

internal data class HotUiPayload(
    val mimeType: String,
    val encoding: String?,
    val headers: Map<String, String>,
    val bytes: ByteArray?,
    val file: File?,
)

/**
 * Debug-only Android WebView UI hot-load override (physically isolated in `src/debug`).
 *
 * Serves updated UI assets from `context.getExternalFilesDir("hot_ui")` ONLY when
 * `<hot_ui>/index.html` exists, enforcing canonical path confinement and mobile CSP parity.
 * Release builds compile `src/release/.../HotUiOverride.kt` (no-op returning `null`).
 */
object HotUiOverride {
    private const val HOT_UI_DIR_NAME = "hot_ui"
    private const val DESKTOP_UI_PREFIX = "desktop_ui/"

    fun tryHandle(
        context: Context,
        assetPath: String,
        allowInline: Boolean,
    ): WebResourceResponse? {
        val hotDir = context.getExternalFilesDir(HOT_UI_DIR_NAME) ?: return null
        return tryHandleInDir(hotDir, assetPath, allowInline)
    }

    fun resolveHotFile(hotDir: File, assetPath: String): File? {
        if (!hotDir.isDirectory) return null
        val canonicalRoot = runCatching { hotDir.canonicalFile }.getOrNull() ?: return null
        val indexFile = File(canonicalRoot, "index.html")
        val canonicalIndex = runCatching { indexFile.canonicalFile }.getOrNull() ?: return null
        val rootPrefix = canonicalRoot.path + File.separator
        if (!canonicalIndex.isFile || !canonicalIndex.path.startsWith(rootPrefix)) {
            return null
        }

        if (assetPath.isEmpty()) return null
        if (assetPath.any { it.code < 0x20 || it.code == 0x7F || it == '\\' }) return null

        val noQuery = assetPath.substringBefore('?').substringBefore('#')
        if (noQuery.isEmpty() || noQuery.startsWith("/")) return null
        val rel = if (noQuery.startsWith(DESKTOP_UI_PREFIX, ignoreCase = true)) {
            noQuery.substring(DESKTOP_UI_PREFIX.length)
        } else {
            noQuery
        }
        if (rel.isEmpty() || rel.startsWith("/") || rel.contains("..")) return null

        val segments = rel.split('/')
        if (segments.any { it.isEmpty() || it == "." || it == ".." }) return null

        val candidate = File(canonicalRoot, rel)
        val canonicalTarget = runCatching { candidate.canonicalFile }.getOrNull() ?: return null
        if (!canonicalTarget.path.startsWith(rootPrefix) || !canonicalTarget.isFile) {
            return null
        }
        return canonicalTarget
    }

    internal fun loadHotPayload(
        hotDir: File,
        assetPath: String,
        allowInline: Boolean,
    ): HotUiPayload? {
        val file = resolveHotFile(hotDir, assetPath) ?: return null
        val lower = file.name.lowercase(Locale.US)
        if (lower.endsWith(".html") || lower.endsWith(".htm")) {
            val rawHtml = runCatching { file.readText(Charsets.UTF_8) }.getOrNull() ?: return null
            val rewritten = BotFlowBridgeContract.rewriteHtmlForMobileCsp(rawHtml, allowInline)
            val headers = mapOf(
                "Content-Security-Policy" to BotFlowBridgeContract.mobileCspHeader(allowInline),
                "Cache-Control" to "no-store",
            )
            return HotUiPayload(
                mimeType = "text/html",
                encoding = "utf-8",
                headers = headers,
                bytes = rewritten.toByteArray(Charsets.UTF_8),
                file = null,
            )
        }
        val mime = inferMimeType(lower)
        val encoding = if (isTextMime(mime)) "utf-8" else null
        return HotUiPayload(
            mimeType = mime,
            encoding = encoding,
            headers = mapOf("Cache-Control" to "no-store"),
            bytes = null,
            file = file,
        )
    }

    fun tryHandleInDir(
        hotDir: File,
        assetPath: String,
        allowInline: Boolean,
    ): WebResourceResponse? {
        val payload = loadHotPayload(hotDir, assetPath, allowInline) ?: return null
        val stream = when {
            payload.bytes != null -> ByteArrayInputStream(payload.bytes)
            payload.file != null -> runCatching { FileInputStream(payload.file) }.getOrNull() ?: return null
            else -> return null
        }
        return WebResourceResponse(
            payload.mimeType,
            payload.encoding,
            200,
            "OK",
            payload.headers,
            stream,
        )
    }

    internal fun inferMimeType(fileNameLower: String): String {
        val ext = fileNameLower.substringAfterLast('.', "")
        return when (ext) {
            "html", "htm" -> "text/html"
            "js", "mjs", "cjs" -> "application/javascript"
            "css" -> "text/css"
            "json", "map" -> "application/json"
            "svg" -> "image/svg+xml"
            "png" -> "image/png"
            "webp" -> "image/webp"
            "jpg", "jpeg" -> "image/jpeg"
            "gif" -> "image/gif"
            "ico" -> "image/x-icon"
            "woff2" -> "font/woff2"
            "woff" -> "font/woff"
            "ttf" -> "font/ttf"
            "otf" -> "font/otf"
            "wasm" -> "application/wasm"
            "txt" -> "text/plain"
            else -> "application/octet-stream"
        }
    }

    private fun isTextMime(mime: String): Boolean {
        return mime.startsWith("text/") ||
            mime == "application/javascript" ||
            mime == "application/json" ||
            mime == "image/svg+xml"
    }
}
